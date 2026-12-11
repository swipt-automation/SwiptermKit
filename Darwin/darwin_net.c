#include "darwin_internal.h"
#include "darwin_libc.h"

#include <dns_sd.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <os/lock.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

int pthread_fchdir_np(int fd);

// MARK: - Descriptors

static int socket_install(darwin_process *process, int host, int flags) {
    fcntl(host, F_SETFD, FD_CLOEXEC);
    fcntl(host, F_SETFL, fcntl(host, F_GETFL) | O_NONBLOCK);
    darwin_file *file = darwin_file_create(host, O_RDWR | (flags & O_NONBLOCK), nullptr);
    return darwin_fd_install(process, file, 0, false);
}

// Borrows a file backed by a host descriptor, or returns nullptr with errno set.
static darwin_file *socket_borrow(int fd) {
    darwin_file *file = darwin_fd_borrow(darwin_process_current(), fd);
    if (file != nullptr && file->fd < 0) {
        darwin_file_put(file);
        errno = ENOTSOCK;
        return nullptr;
    }
    return file;
}

static bool nonblocking(const darwin_file *file, int flags) {
    return (file->flags & O_NONBLOCK) != 0 || (flags & MSG_DONTWAIT) != 0;
}

int shim_socket(int domain, int type, int protocol) {
    int host = socket(domain, type, protocol);
    if (host < 0) {
        return -1;
    }
    return socket_install(darwin_process_current(), host, 0);
}
DARWIN_SHIM(socket)

int shim_socketpair(int domain, int type, int protocol, int fds[2]) {
    int host[2];
    if (socketpair(domain, type, protocol, host) != 0) {
        return -1;
    }
    darwin_process *process = darwin_process_current();
    int first = socket_install(process, host[0], 0);
    if (first < 0) {
        close(host[1]);
        return -1;
    }
    int second = socket_install(process, host[1], 0);
    if (second < 0) {
        darwin_fd_close_in(process, first);
        return -1;
    }
    fds[0] = first;
    fds[1] = second;
    return 0;
}
DARWIN_SHIM(socketpair)

// MARK: - Addresses

typedef struct {
    struct sockaddr_storage storage;
    socklen_t length;
    // A relative AF_UNIX path, resolved against the thread's working directory, because the host path does not fit
    // sun_path.
    bool relative;
} host_address;

// Translates a guest address for the host, resolving AF_UNIX paths inside the container. Returns 0 or an errno value;
// on success the caller passes `out` to address_end.
static int address_in(const struct sockaddr *address, socklen_t length, darwin_access access, host_address *out) {
    out->relative = false;
    if (length > sizeof(out->storage)) {
        return EINVAL;
    }
    memcpy(&out->storage, address, length);
    out->length = length;
    if (length < offsetof(struct sockaddr_un, sun_path) || address->sa_family != AF_UNIX) {
        return 0;
    }
    struct sockaddr_un *un = (struct sockaddr_un *)&out->storage;
    size_t path_length = length - offsetof(struct sockaddr_un, sun_path);
    char guest[sizeof(un->sun_path) + 1];
    memcpy(guest, un->sun_path, path_length > sizeof(un->sun_path) ? sizeof(un->sun_path) : path_length);
    guest[path_length > sizeof(un->sun_path) ? sizeof(un->sun_path) : path_length] = '\0';
    if (guest[0] == '\0') {
        return 0;
    }
    darwin_process *process = darwin_process_current();
    darwin_node node;
    darwin_at at;
    char host[PATH_MAX];
    if (!darwin_node_resolve_at(process, AT_FDCWD, guest, true, &node) ||
        !darwin_node_at(process, &node, access, &at) || darwin_node_host_path(&node, host) != 0) {
        return errno;
    }
    const char *name = host;
    if (strlen(host) >= sizeof(un->sun_path)) {
        char *slash = strrchr(host, '/');
        *slash = '\0';
        name = slash + 1;
        if (strlen(name) >= sizeof(un->sun_path)) {
            return ENAMETOOLONG;
        }
        int directory = open(host[0] == '\0' ? "/" : host, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory < 0) {
            return errno;
        }
        pthread_fchdir_np(directory);
        close(directory);
        out->relative = true;
    }
    memset(un->sun_path, 0, sizeof(un->sun_path));
    strcpy(un->sun_path, name);
    out->length = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(name) + 1);
    un->sun_len = (uint8_t)out->length;
    return 0;
}

static void address_end(host_address *target) {
    if (target->relative) {
        pthread_fchdir_np(-1);
        target->relative = false;
    }
}

// Copies a host address to the guest, showing AF_UNIX paths inside the container root as guest paths.
static void address_out(const struct sockaddr_storage *host, socklen_t host_length, struct sockaddr *address,
                        socklen_t *length) {
    if (address == nullptr || length == nullptr) {
        return;
    }
    struct sockaddr_storage copy = *host;
    socklen_t copy_length = host_length;
    if (host_length > offsetof(struct sockaddr_un, sun_path) && host->ss_family == AF_UNIX) {
        struct sockaddr_un *un = (struct sockaddr_un *)&copy;
        char guest[DARWIN_PATH_MAX];
        if (darwin_guest_path_from_host(darwin_process_current()->container, un->sun_path, guest) &&
            strlen(guest) < sizeof(un->sun_path)) {
            strcpy(un->sun_path, guest);
            copy_length = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(un->sun_path) + 1);
            un->sun_len = (uint8_t)copy_length;
        }
    }
    memcpy(address, &copy, copy_length < *length ? copy_length : *length);
    *length = copy_length;
}

// MARK: - Connections

int shim_bind(int fd, const struct sockaddr *address, socklen_t length) {
    darwin_file *file = socket_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    host_address target;
    int error = address_in(address, length, DARWIN_ACCESS_CREATE, &target);
    int result = -1;
    if (error == 0) {
        result = bind(file->fd, (const struct sockaddr *)&target.storage, target.length);
        error = result == 0 ? 0 : errno;
        address_end(&target);
    }
    darwin_file_put(file);
    errno = error;
    return result;
}
DARWIN_SHIM(bind)

// MARK: - Device pairing

// Every RPPairing frame starts with a magic, and lockdownd answers with a big-endian length followed by an XML property
// list, which CoreFoundation opens with a fixed prolog. remotepairingd listens on a port from 49152 upward, and
// lockdownd on 62078.
static const char remote_pairing_signature[] = "RPPairing";
static const char lockdown_reply_signature[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist";

enum : size_t {
    PAIRING_LENGTH_SIZE = 4,
    PAIRING_MIN_PORT = 49152,
};

typedef struct {
    size_t offset;
    const char *signature;
    size_t signature_length;
    uint8_t head[PAIRING_LENGTH_SIZE + sizeof(lockdown_reply_signature) - 1];
    size_t length;
    bool excluded;
} pairing_stream;

struct darwin_pairing {
    os_unfair_lock lock;
    pairing_stream forward;
    pairing_stream reverse;
};

static bool pairing_matches(pairing_stream *stream, const struct iovec *vectors, int count, size_t size) {
    if (stream->excluded) {
        return false;
    }
    for (int index = 0; index < count && size > 0 && stream->length < sizeof(stream->head); ++index) {
        size_t take = vectors[index].iov_len;
        take = take < size ? take : size;
        take = take < sizeof(stream->head) - stream->length ? take : sizeof(stream->head) - stream->length;
        memcpy(stream->head + stream->length, vectors[index].iov_base, take);
        stream->length += take;
        size -= take;
    }
    if (stream->length <= stream->offset) {
        return false;
    }
    size_t length = stream->length - stream->offset;
    length = length < stream->signature_length ? length : stream->signature_length;
    stream->excluded = memcmp(stream->head + stream->offset, stream->signature, length) != 0;
    return !stream->excluded && length == stream->signature_length;
}

bool darwin_pairing_blocks(darwin_file *file, bool received, const struct iovec *vectors, int count, size_t size) {
    darwin_pairing *pairing = file->pairing;
    os_unfair_lock_lock(&pairing->lock);
    bool blocked = pairing_matches(received ? &pairing->reverse : &pairing->forward, vectors, count, size);
    os_unfair_lock_unlock(&pairing->lock);
    if (blocked) {
        shutdown(file->fd, SHUT_RDWR);
        errno = ECONNRESET;
    }
    return blocked;
}

static void pairing_attach(darwin_file *file, const struct sockaddr_storage *target) {
    if (!darwin_process_current()->container->blocks_device_pairing || file->pairing != nullptr) {
        return;
    }
    in_port_t port;
    if (target->ss_family == AF_INET) {
        port = ntohs(((const struct sockaddr_in *)target)->sin_port);
    } else if (target->ss_family == AF_INET6) {
        port = ntohs(((const struct sockaddr_in6 *)target)->sin6_port);
    } else {
        return;
    }
    int type = 0;
    socklen_t type_length = sizeof(type);
    if (port < PAIRING_MIN_PORT || getsockopt(file->fd, SOL_SOCKET, SO_TYPE, &type, &type_length) != 0 ||
        type != SOCK_STREAM) {
        return;
    }
    darwin_pairing *pairing = calloc(1, sizeof(*pairing));
    pairing->lock = OS_UNFAIR_LOCK_INIT;
    pairing->forward = (pairing_stream){
        .signature = remote_pairing_signature,
        .signature_length = sizeof(remote_pairing_signature) - 1,
    };
    pairing->reverse = (pairing_stream){
        .offset = PAIRING_LENGTH_SIZE,
        .signature = lockdown_reply_signature,
        .signature_length = sizeof(lockdown_reply_signature) - 1,
    };
    file->pairing = pairing;
}

// MARK: - Connections

int shim_connect(int fd, const struct sockaddr *address, socklen_t length) {
    darwin_file *file = socket_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    host_address target;
    int error = address_in(address, length, DARWIN_ACCESS_READ, &target);
    int result = -1;
    if (error == 0) {
        pairing_attach(file, &target.storage);
        result = connect(file->fd, (const struct sockaddr *)&target.storage, target.length);
        error = result == 0 ? 0 : errno;
        address_end(&target);
    }
    if (result != 0 && error == EINPROGRESS && !nonblocking(file, 0)) {
        if (darwin_file_wait(file, POLLOUT, -1, false) != 0) {
            error = errno;
        } else {
            socklen_t size = sizeof(error);
            getsockopt(file->fd, SOL_SOCKET, SO_ERROR, &error, &size);
            result = error == 0 ? 0 : -1;
        }
    }
    darwin_file_put(file);
    darwin_call_restarts(0);
    errno = error;
    return result;
}
DARWIN_SHIM(connect)

int shim_listen(int fd, int backlog) {
    darwin_file *file = socket_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    int result = listen(file->fd, backlog);
    darwin_file_put(file);
    return result;
}
DARWIN_SHIM(listen)

static int accept_once(int fd, struct sockaddr *address, socklen_t *length) {
    darwin_file *file = socket_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    struct sockaddr_storage peer;
    socklen_t peer_length = sizeof(peer);
    uint64_t start = darwin_monotonic_ns();
    int host;
    while ((host = accept(file->fd, (struct sockaddr *)&peer, &peer_length)) < 0) {
        if (errno != EAGAIN || nonblocking(file, 0) || darwin_file_wait_io(file, POLLIN, start) != 0) {
            darwin_file_put(file);
            return -1;
        }
        peer_length = sizeof(peer);
    }
    int flags = file->flags;
    darwin_file_put(file);
    address_out(&peer, peer_length, address, length);
    return socket_install(darwin_process_current(), host, flags);
}

int shim_accept(int fd, struct sockaddr *address, socklen_t *length) {
    int result;
    do {
        result = accept_once(fd, address, length);
    } while (darwin_call_restarts(result < 0 ? errno : 0));
    return result;
}
DARWIN_SHIM(accept)

int shim_shutdown(int fd, int how) {
    darwin_file *file = socket_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    int result = shutdown(file->fd, how);
    darwin_file_put(file);
    return result;
}
DARWIN_SHIM(shutdown)

ssize_t shim_sendmsg(int fd, const struct msghdr *message, int flags);

int shim_connectx(int fd, const sa_endpoints_t *endpoints, sae_associd_t association, unsigned int flags,
                  const struct iovec *vectors, unsigned int vector_count, size_t *sent, sae_connid_t *connection) {
    (void)association;
    (void)flags;
    if (endpoints == nullptr || endpoints->sae_dstaddr == nullptr) {
        errno = EINVAL;
        return -1;
    }
    if (endpoints->sae_srcaddr != nullptr && shim_bind(fd, endpoints->sae_srcaddr, endpoints->sae_srcaddrlen) != 0) {
        return -1;
    }
    if (shim_connect(fd, endpoints->sae_dstaddr, endpoints->sae_dstaddrlen) != 0) {
        return -1;
    }
    if (connection != nullptr) {
        *connection = 1;
    }
    if (sent != nullptr) {
        *sent = 0;
    }
    if (vector_count > 0) {
        struct msghdr message = {.msg_iov = (struct iovec *)vectors, .msg_iovlen = (int)vector_count};
        ssize_t count = shim_sendmsg(fd, &message, 0);
        if (count < 0) {
            return -1;
        }
        if (sent != nullptr) {
            *sent = (size_t)count;
        }
    }
    return 0;
}
DARWIN_SHIM(connectx)

int shim_disconnectx(int fd, sae_associd_t association, sae_connid_t connection) {
    (void)association;
    (void)connection;
    return shim_shutdown(fd, SHUT_RDWR);
}
DARWIN_SHIM(disconnectx)

int shim_ioctl(int fd, unsigned long request, ...);

int shim_sockatmark(int fd) {
    int mark = 0;
    return shim_ioctl(fd, SIOCATMARK, &mark) != 0 ? -1 : mark;
}
DARWIN_SHIM(sockatmark)

static int name_query(int fd, struct sockaddr *address, socklen_t *length, bool peer) {
    darwin_file *file = socket_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    struct sockaddr_storage host;
    socklen_t host_length = sizeof(host);
    int result = peer ? getpeername(file->fd, (struct sockaddr *)&host, &host_length)
                      : getsockname(file->fd, (struct sockaddr *)&host, &host_length);
    darwin_file_put(file);
    if (result == 0) {
        address_out(&host, host_length, address, length);
    }
    return result;
}

int shim_getsockname(int fd, struct sockaddr *address, socklen_t *length) {
    return name_query(fd, address, length, false);
}
DARWIN_SHIM(getsockname)

int shim_getpeername(int fd, struct sockaddr *address, socklen_t *length) {
    return name_query(fd, address, length, true);
}
DARWIN_SHIM(getpeername)

int shim_getpeereid(int fd, uid_t *uid, gid_t *gid) {
    darwin_file *file = socket_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    uid_t host_uid;
    gid_t host_gid;
    int result = getpeereid(file->fd, &host_uid, &host_gid);
    darwin_file_put(file);
    if (result == 0) {
        const darwin_cred *cred = darwin_cred_current();
        *uid = cred->uid;
        *gid = cred->groups[0];
    }
    return result;
}
DARWIN_SHIM(getpeereid)

// MARK: - Options

static int timeout_ms(const struct timeval *value) {
    int64_t milliseconds = (int64_t)value->tv_sec * 1000 + (value->tv_usec + 999) / 1000;
    return milliseconds > INT32_MAX ? INT32_MAX : (int)milliseconds;
}

int shim_setsockopt(int fd, int level, int name, const void *value, socklen_t length) {
    darwin_file *file = socket_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    int result = 0;
    if (level == SOL_SOCKET && name == SO_NOSIGPIPE && length >= sizeof(int)) {
        file->nosigpipe = *(const int *)value != 0;
    } else if (level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO)) {
        const struct timeval *timeout = value;
        if (length < sizeof(*timeout) || timeout->tv_sec < 0 || timeout->tv_usec < 0 ||
            timeout->tv_usec >= 1000000) {
            errno = EDOM;
            result = -1;
        } else if (name == SO_RCVTIMEO) {
            file->receive_timeout_ms = timeout_ms(timeout);
        } else {
            file->send_timeout_ms = timeout_ms(timeout);
        }
    } else {
        result = setsockopt(file->fd, level, name, value, length);
    }
    darwin_file_put(file);
    return result;
}
DARWIN_SHIM(setsockopt)

int shim_getsockopt(int fd, int level, int name, void *value, socklen_t *length) {
    darwin_file *file = socket_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    int result = 0;
    if (level == SOL_SOCKET && name == SO_NOSIGPIPE && *length >= sizeof(int)) {
        *(int *)value = file->nosigpipe ? 1 : 0;
        *length = sizeof(int);
    } else if (level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO) &&
               *length >= sizeof(struct timeval)) {
        int milliseconds = name == SO_RCVTIMEO ? file->receive_timeout_ms : file->send_timeout_ms;
        *(struct timeval *)value = (struct timeval){.tv_sec = milliseconds / 1000, .tv_usec = milliseconds % 1000 * 1000};
        *length = sizeof(struct timeval);
    } else {
        result = getsockopt(file->fd, level, name, value, length);
    }
    darwin_file_put(file);
    return result;
}
DARWIN_SHIM(getsockopt)

// MARK: - Transfers

static struct iovec *vectors_copy(const struct iovec *vectors, int count, size_t *total) {
    struct iovec *copy = darwin_call_alloc((size_t)(count > 0 ? count : 1) * sizeof(*copy));
    *total = 0;
    for (int index = 0; index < count; ++index) {
        copy[index] = vectors[index];
        *total += vectors[index].iov_len;
    }
    return copy;
}

static void vectors_advance(struct msghdr *message, size_t count) {
    while (count > 0 && message->msg_iovlen > 0) {
        struct iovec *vector = message->msg_iov;
        if (count < vector->iov_len) {
            vector->iov_base = (char *)vector->iov_base + count;
            vector->iov_len -= count;
            return;
        }
        count -= vector->iov_len;
        message->msg_iov++;
        message->msg_iovlen--;
    }
}

// Replaces guest descriptors in SCM_RIGHTS with the host descriptors behind them. Returns 0 or an errno value.
static int rights_out(void *control, socklen_t length) {
    struct msghdr message = {.msg_control = control, .msg_controllen = length};
    darwin_process *process = darwin_process_current();
    for (struct cmsghdr *header = CMSG_FIRSTHDR(&message); header != nullptr;
         header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS) {
            continue;
        }
        int *fds = (int *)CMSG_DATA(header);
        size_t count = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t index = 0; index < count; ++index) {
            darwin_file *file = darwin_fd_borrow(process, fds[index]);
            if (file == nullptr) {
                return EBADF;
            }
            int host = file->fd;
            bool transferable = host >= 0 && file->ops != &darwin_kqueue_ops;
            darwin_file_put(file);
            if (!transferable) {
                return EINVAL;
            }
            fds[index] = host;
        }
    }
    return 0;
}

// Installs the host descriptors that SCM_RIGHTS delivered and replaces them with guest descriptors.
static void rights_in(void *control, socklen_t length) {
    struct msghdr message = {.msg_control = control, .msg_controllen = length};
    darwin_process *process = darwin_process_current();
    for (struct cmsghdr *header = CMSG_FIRSTHDR(&message); header != nullptr;
         header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS) {
            continue;
        }
        int *fds = (int *)CMSG_DATA(header);
        size_t count = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t index = 0; index < count; ++index) {
            int host = fds[index];
            fcntl(host, F_SETFD, FD_CLOEXEC);
            int flags = fcntl(host, F_GETFL);
            darwin_file *file = darwin_file_create(host, flags & (O_ACCMODE | O_APPEND), nullptr);
            fds[index] = darwin_fd_install(process, file, 0, false);
        }
    }
}

static ssize_t socket_receive(darwin_file *file, struct msghdr *message, int flags) {
    struct sockaddr_storage name;
    struct msghdr host = *message;
    host.msg_name = message->msg_name == nullptr ? nullptr : &name;
    host.msg_namelen = message->msg_name == nullptr ? 0 : sizeof(name);
    void *control = message->msg_controllen == 0 ? nullptr : darwin_call_alloc(message->msg_controllen);
    host.msg_control = control;
    size_t wanted;
    struct iovec *vectors = vectors_copy(message->msg_iov, message->msg_iovlen, &wanted);
    host.msg_iov = vectors;
    bool wait_all = (flags & (MSG_WAITALL | MSG_PEEK)) == MSG_WAITALL;
    bool dont_wait = nonblocking(file, flags);
    flags &= ~(MSG_WAITALL | MSG_DONTWAIT);
    socklen_t name_length = 0;
    socklen_t control_length = 0;
    int message_flags = 0;
    bool first = true;
    size_t total = 0;
    ssize_t result = 0;
    uint64_t start = darwin_monotonic_ns();
    for (;;) {
        ssize_t count = recvmsg(file->fd, &host, flags);
        if (count >= 0) {
            if (first) {
                first = false;
                name_length = host.msg_namelen;
                control_length = host.msg_controllen;
                message_flags = host.msg_flags;
                host.msg_name = nullptr;
                host.msg_namelen = 0;
                host.msg_control = nullptr;
                host.msg_controllen = 0;
            }
            total += (size_t)count;
            if (count == 0 || !wait_all || total >= wanted) {
                break;
            }
            vectors_advance(&host, (size_t)count);
            continue;
        }
        if (errno != EAGAIN || dont_wait || darwin_file_wait_io(file, POLLIN, start) != 0) {
            result = -1;
            break;
        }
    }
    int error = errno;
    if (!first) {
        result = (ssize_t)total;
        if (control != nullptr) {
            rights_in(control, control_length);
            memcpy(message->msg_control, control, control_length);
        }
        message->msg_controllen = control_length;
        message->msg_flags = message_flags;
        address_out(&name, name_length, message->msg_name, &message->msg_namelen);
    }
    darwin_call_free(control);
    darwin_call_free(vectors);
    errno = error;
    return result;
}

static ssize_t socket_send(darwin_file *file, const struct msghdr *message, int flags) {
    struct msghdr host = *message;
    host_address target = {};
    if (message->msg_name != nullptr) {
        int error = address_in(message->msg_name, message->msg_namelen, DARWIN_ACCESS_READ, &target);
        if (error != 0) {
            errno = error;
            return -1;
        }
        host.msg_name = &target.storage;
        host.msg_namelen = target.length;
    }
    void *control = nullptr;
    if (message->msg_controllen > 0) {
        control = darwin_call_alloc(message->msg_controllen);
        memcpy(control, message->msg_control, message->msg_controllen);
        int error = rights_out(control, message->msg_controllen);
        if (error != 0) {
            address_end(&target);
            darwin_call_free(control);
            errno = error;
            return -1;
        }
        host.msg_control = control;
    }
    size_t wanted;
    struct iovec *vectors = vectors_copy(message->msg_iov, message->msg_iovlen, &wanted);
    host.msg_iov = vectors;
    int type = 0;
    socklen_t type_length = sizeof(type);
    getsockopt(file->fd, SOL_SOCKET, SO_TYPE, &type, &type_length);
    bool dont_wait = nonblocking(file, flags);
    bool quiet = (flags & MSG_NOSIGNAL) != 0;
    flags &= ~(MSG_DONTWAIT | MSG_NOSIGNAL);
    size_t total = 0;
    ssize_t result;
    uint64_t start = darwin_monotonic_ns();
    for (;;) {
        ssize_t count = sendmsg(file->fd, &host, flags);
        if (count >= 0) {
            total += (size_t)count;
            if (total >= wanted || type != SOCK_STREAM) {
                result = (ssize_t)total;
                break;
            }
            vectors_advance(&host, (size_t)count);
            host.msg_control = nullptr;
            host.msg_controllen = 0;
            continue;
        }
        if (errno == EPIPE && total == 0 && !quiet) {
            darwin_file_sigpipe(file);
            errno = EPIPE;
        }
        if (errno != EAGAIN || dont_wait || darwin_file_wait_io(file, POLLOUT, start) != 0) {
            result = total > 0 ? (ssize_t)total : -1;
            break;
        }
    }
    int error = errno;
    address_end(&target);
    darwin_call_free(control);
    darwin_call_free(vectors);
    errno = error;
    return result;
}

ssize_t shim_recvmsg(int fd, struct msghdr *message, int flags) {
    ssize_t result;
    do {
        darwin_file *file = socket_borrow(fd);
        if (file == nullptr) {
            return -1;
        }
        result = socket_receive(file, message, flags);
        if (result > 0 && (flags & MSG_PEEK) == 0 && file->pairing != nullptr &&
            darwin_pairing_blocks(file, true, message->msg_iov, message->msg_iovlen, (size_t)result)) {
            result = -1;
        }
        darwin_file_put(file);
    } while (darwin_call_restarts(result < 0 ? errno : 0));
    return result;
}
DARWIN_SHIM(recvmsg)

ssize_t shim_recvfrom(int fd, void *buffer, size_t size, int flags, struct sockaddr *address, socklen_t *length) {
    struct iovec vector = {.iov_base = buffer, .iov_len = size};
    struct msghdr message = {
        .msg_name = address,
        .msg_namelen = address == nullptr || length == nullptr ? 0 : *length,
        .msg_iov = &vector,
        .msg_iovlen = 1,
    };
    ssize_t result = shim_recvmsg(fd, &message, flags);
    if (result >= 0 && address != nullptr && length != nullptr) {
        *length = message.msg_namelen;
    }
    return result;
}
DARWIN_SHIM(recvfrom)

ssize_t shim_recv(int fd, void *buffer, size_t size, int flags) {
    return shim_recvfrom(fd, buffer, size, flags, nullptr, nullptr);
}
DARWIN_SHIM(recv)

ssize_t shim_sendmsg(int fd, const struct msghdr *message, int flags) {
    ssize_t result;
    do {
        darwin_file *file = socket_borrow(fd);
        if (file == nullptr) {
            return -1;
        }
        result = file->pairing != nullptr &&
                         darwin_pairing_blocks(file, false, message->msg_iov, message->msg_iovlen, SIZE_MAX)
                     ? -1
                     : socket_send(file, message, flags);
        darwin_file_put(file);
    } while (darwin_call_restarts(result < 0 ? errno : 0));
    return result;
}
DARWIN_SHIM(sendmsg)

ssize_t shim_sendto(int fd, const void *buffer, size_t size, int flags, const struct sockaddr *address,
                    socklen_t length) {
    struct iovec vector = {.iov_base = (void *)buffer, .iov_len = size};
    struct msghdr message = {
        .msg_name = (void *)address,
        .msg_namelen = address == nullptr ? 0 : length,
        .msg_iov = &vector,
        .msg_iovlen = 1,
    };
    return shim_sendmsg(fd, &message, flags);
}
DARWIN_SHIM(sendto)

ssize_t shim_send(int fd, const void *buffer, size_t size, int flags) {
    return shim_sendto(fd, buffer, size, flags, nullptr, 0);
}
DARWIN_SHIM(send)

int shim_sendfile(int fd, int socket, off_t offset, off_t *length, struct sf_hdtr *headers, int flags) {
    darwin_file *source = darwin_fd_borrow(darwin_process_current(), fd);
    if (source == nullptr) {
        return -1;
    }
    darwin_file *target = socket_borrow(socket);
    if (target == nullptr || source->fd < 0) {
        if (target != nullptr) {
            darwin_file_put(target);
        }
        darwin_file_put(source);
        errno = target == nullptr ? errno : ENOTSUP;
        return -1;
    }
    off_t requested = length == nullptr ? 0 : *length;
    off_t sent = 0;
    int result = 0;
    if (headers != nullptr && headers->headers != nullptr) {
        struct msghdr message = {.msg_iov = headers->headers, .msg_iovlen = headers->hdr_cnt};
        ssize_t count = socket_send(target, &message, 0);
        result = count < 0 ? -1 : 0;
        sent += count < 0 ? 0 : count;
    }
    uint64_t start = darwin_monotonic_ns();
    off_t body = 0;
    while (result == 0) {
        off_t chunk = requested == 0 ? 0 : requested - body;
        int status = sendfile(source->fd, target->fd, offset + body, &chunk, nullptr, flags);
        body += chunk;
        if (status == 0 && (requested == 0 || body >= requested || chunk == 0)) {
            break;
        }
        if (status == 0) {
            continue;
        }
        if (errno == EPIPE) {
            darwin_file_sigpipe(target);
            errno = EPIPE;
        }
        if (errno != EAGAIN || nonblocking(target, 0) || darwin_file_wait_io(target, POLLOUT, start) != 0) {
            result = -1;
        }
    }
    sent += body;
    if (result == 0 && headers != nullptr && headers->trailers != nullptr) {
        struct msghdr message = {.msg_iov = headers->trailers, .msg_iovlen = headers->trl_cnt};
        ssize_t count = socket_send(target, &message, 0);
        result = count < 0 ? -1 : 0;
        sent += count < 0 ? 0 : count;
    }
    int error = errno;
    if (length != nullptr) {
        *length = sent;
    }
    darwin_file_put(target);
    darwin_file_put(source);
    darwin_call_restarts(0);
    errno = error;
    return result;
}
DARWIN_SHIM(sendfile)

// MARK: - Name resolution

typedef struct {
    char *node;
    char *service;
    struct addrinfo hints;
    bool has_hints;
    struct addrinfo *result;
    int status;
} resolve_request;

static bool resolve_released(void *argument) {
    resolve_request *request = argument;
    request->status =
        getaddrinfo(request->node, request->service, request->has_hints ? &request->hints : nullptr, &request->result);
    return true;
}

static char *call_strdup(const char *string) {
    if (string == nullptr) {
        return nullptr;
    }
    size_t size = strlen(string) + 1;
    return memcpy(darwin_call_alloc(size), string, size);
}

int shim_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **result) {
    resolve_request request = {
        .node = call_strdup(node),
        .service = call_strdup(service),
        .has_hints = hints != nullptr,
    };
    if (hints != nullptr) {
        request.hints = (struct addrinfo){
            .ai_flags = hints->ai_flags,
            .ai_family = hints->ai_family,
            .ai_socktype = hints->ai_socktype,
            .ai_protocol = hints->ai_protocol,
        };
    }
    darwin_block(resolve_released, &request, sizeof(request));
    darwin_call_free(request.node);
    darwin_call_free(request.service);
    if (request.status != 0) {
        return request.status;
    }
    struct addrinfo *head = nullptr;
    struct addrinfo **tail = &head;
    for (struct addrinfo *entry = request.result; entry != nullptr; entry = entry->ai_next) {
        size_t canonical = entry->ai_canonname == nullptr ? 0 : strlen(entry->ai_canonname) + 1;
        struct addrinfo *copy = darwin_malloc(sizeof(*copy) + entry->ai_addrlen + canonical);
        if (copy == nullptr) {
            break;
        }
        *copy = *entry;
        copy->ai_next = nullptr;
        copy->ai_addr = (struct sockaddr *)(copy + 1);
        memcpy(copy->ai_addr, entry->ai_addr, entry->ai_addrlen);
        copy->ai_canonname = nullptr;
        if (canonical > 0) {
            copy->ai_canonname = (char *)copy->ai_addr + entry->ai_addrlen;
            memcpy(copy->ai_canonname, entry->ai_canonname, canonical);
        }
        *tail = copy;
        tail = &copy->ai_next;
    }
    freeaddrinfo(request.result);
    if (head == nullptr) {
        return EAI_MEMORY;
    }
    *result = head;
    return 0;
}
DARWIN_SHIM(getaddrinfo)

void shim_freeaddrinfo(struct addrinfo *list) {
    while (list != nullptr) {
        struct addrinfo *next = list->ai_next;
        darwin_free(list);
        list = next;
    }
}
DARWIN_SHIM(freeaddrinfo)

typedef struct {
    struct sockaddr_storage address;
    socklen_t length;
    char *host;
    socklen_t host_length;
    char *service;
    socklen_t service_length;
    int flags;
    int status;
} name_request;

static bool name_released(void *argument) {
    name_request *request = *(name_request **)argument;
    request->status = getnameinfo((const struct sockaddr *)&request->address, request->length, request->host,
                                  request->host_length, request->service, request->service_length, request->flags);
    return true;
}

int shim_getnameinfo(const struct sockaddr *address, socklen_t length, char *host, socklen_t host_length,
                     char *service, socklen_t service_length, int flags) {
    if (length > sizeof(struct sockaddr_storage)) {
        return EAI_FAIL;
    }
    name_request *request = darwin_call_alloc(sizeof(*request));
    memcpy(&request->address, address, length);
    request->length = length;
    request->host = host == nullptr || host_length == 0 ? nullptr : darwin_call_alloc(host_length);
    request->host_length = request->host == nullptr ? 0 : host_length;
    request->service = service == nullptr || service_length == 0 ? nullptr : darwin_call_alloc(service_length);
    request->service_length = request->service == nullptr ? 0 : service_length;
    request->flags = flags;
    darwin_block(name_released, &request, sizeof(request));
    int status = request->status;
    if (status == 0 && request->host != nullptr) {
        memcpy(host, request->host, host_length);
    }
    if (status == 0 && request->service != nullptr) {
        memcpy(service, request->service, service_length);
    }
    darwin_call_free(request->host);
    darwin_call_free(request->service);
    darwin_call_free(request);
    return status;
}
DARWIN_SHIM(getnameinfo)

// MARK: - DNS-SD

// Guests get no connection to mDNSResponder and resolve names with getaddrinfo instead.
DNSServiceErrorType shim_DNSServiceCreateConnection(DNSServiceRef *ref) {
    (void)ref;
    return kDNSServiceErr_ServiceNotRunning;
}
DARWIN_SHIM(DNSServiceCreateConnection)
