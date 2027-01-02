#define __APPLE_USE_RFC_3542 1

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/process/credentials.h"
#include "runner/runtime.h"
#include "runner/sandbox/sandbox.h"
#include "runner/shim.h"
#include "runner/system/ports.h"
#include "shared/allocation.h"
#include "shared/copy.h"
#include "shared/ipc.h"
#include "shared/ports.h"
#include "shared/socket_address.h"
#include "shared/volume.h"
#include "shared/wait.h"
#ifdef DARWIN_WORKER
#include "worker/process.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <unistd.h>

// XNU looks at the descriptor before it looks at an address.
static int address_fail(int fd, int error) {
    int type;
    return getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &(socklen_t){sizeof(type)}) == 0 ? shim_fail(error) : -1;
}

static bool copyin_address(int fd, const struct sockaddr *program, socklen_t length, darwin_address_buffer *address) {
    int error = 0;
    *address = (darwin_address_buffer){};
    if (length > sizeof(address->bytes)) {
        error = ENAMETOOLONG;
    } else if (length < offsetof(struct sockaddr, sa_data) ||
               (program == nullptr && length <= sizeof(address->storage))) {
        error = EINVAL;
    } else if (!copyin(program, address, length)) {
        error = EFAULT;
    }
    return error == 0 || address_fail(fd, error) == 0;
}

// The path that the address names, or nullptr when it has none.
static const char *address_path(const struct sockaddr *address, socklen_t length, char path[SOCK_MAXADDRLEN]) {
    static const size_t offset = offsetof(struct sockaddr_un, sun_path);
    if (length < offset || address->sa_family != AF_UNIX) {
        return nullptr;
    }
    size_t size = length - offset;
    memcpy(path, (const uint8_t *)address + offset, size);
    path[size] = '\0';
    return path[0] == '\0' ? nullptr : path;
}

static int address_in(const struct sockaddr *address, socklen_t length, darwin_socket_address *out) {
    *out = (darwin_socket_address){.length = length};
    char path[SOCK_MAXADDRLEN];
    if (address_path(address, length, path) == nullptr) {
        memcpy(&out->buffer, address, length);
        return 0;
    }
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!darwin_node_resolve_at(AT_FDCWD, path, true, &node)) {
        return errno;
    }
    if (!node.exists) {
        return ENOENT;
    }
    if (!S_ISSOCK(node.host.st_mode)) {
        return ENOTSOCK;
    }
    if (darwin_node_ops(&node)->endpoint(&node, host) != 0) {
        return ECONNREFUSED;
    }
    return darwin_socket_address_set(darwin_runtime.registry->socket_dir, host, out);
}

static bool permitted(const char *operation, int fd, const struct sockaddr *end, socklen_t length) {
    if (darwin_sandbox_profile() == nullptr) {
        return true;
    }
    bool binds = strcmp(operation, "network-bind") == 0;
    char path[SOCK_MAXADDRLEN];
    DARWIN_NODE(node);
    bool named = address_path(end, length, path) != nullptr;
    if (named && !darwin_node_resolve_at(AT_FDCWD, path, true, &node)) {
        return false;
    }
    return darwin_sandbox_permits_network(operation, fd, binds ? end : nullptr, binds ? nullptr : end,
                                          named ? node.guest : nullptr);
}

static bool copy_address_out(const darwin_address_buffer *host, socklen_t host_length, struct sockaddr *address,
                             socklen_t *length) {
    socklen_t capacity;
    return copyin(length, &capacity, sizeof(capacity)) && copyout(host, address, MIN(host_length, capacity)) &&
           copyout(&host_length, length, sizeof(host_length));
}

static void address_to_guest(int fd, darwin_address_buffer *address, socklen_t *length, bool local) {
    static const size_t offset = offsetof(struct sockaddr_un, sun_path);
    if (*length > offset && address->storage.ss_family == AF_UNIX) {
        struct sockaddr_un *un = (struct sockaddr_un *)&address->storage;
        char *name = (char *)address->bytes + offset;
        const size_t capacity = sizeof(*address) - offset;
        char guest[DARWIN_PATH_MAX];
        const char *path = name;
        const char *directory = darwin_runtime.registry->socket_dir;
        char target[PATH_MAX];
        name[capacity - 1] = '\0';
        if (*directory != '\0' && path_within(path, directory, strlen(directory))) {
            ssize_t n = readlink(path, target, sizeof(target) - 1);
            if (n > 0) {
                target[n] = '\0';
                path = target;
            }
        }
        if (darwin_host_path_to_guest(path, guest)) {
            const char *shown = guest;
            char cwd[DARWIN_PATH_MAX];
            if (strlen(guest) >= sizeof(un->sun_path) && darwin_getcwd(cwd) == 0 &&
                path_within(guest, cwd, strlen(cwd)) && guest[strlen(cwd)] == '/') {
                shown += strlen(cwd) + 1;
            }
            strlcpy(name, shown, capacity);
            *length = (socklen_t)(offset + strlen(name) + 1);
            un->sun_len = (uint8_t)*length;
        }
    }
    darwin_port_to_guest(&darwin_runtime, (struct sockaddr *)&address->storage, *length, local,
                         darwin_port_socket_proto(fd));
}

// MARK: - Connections

static int report_listener(int fd, int result) {
    ipc_listener listener;
    if (result == 0 && darwin_port_describe(&darwin_runtime, fd, &listener)) {
        darwin_ports_update();
    }
    return result;
}

static int shim_bind(int fd, const struct sockaddr *program, socklen_t length) {
    if (program == nullptr) {
        return address_fail(fd, EDESTADDRREQ);
    }
    darwin_address_buffer host;
    const struct sockaddr *address = (const struct sockaddr *)&host;
    if (!copyin_address(fd, program, length, &host) || !permitted("network-bind", fd, address, length)) {
        return -1;
    }
    char path[SOCK_MAXADDRLEN];
    if (address_path(address, length, path) == nullptr) {
        bool native_udp = darwin_udp_flags(fd) & DARWIN_UDP_JOINED;
        int result = darwin_port_bind(&darwin_runtime, fd, (struct sockaddr *)&host, length, &native_udp);
        if (result == 0 && native_udp) {
            darwin_udp_mark(fd, DARWIN_UDP_NATIVE);
            return 0;
        }
        return report_listener(fd, result);
    }
    DARWIN_NODE(node);
    if (!darwin_node_lookup_create(AT_FDCWD, path, S_IFSOCK, &node)) {
        return errno == EEXIST ? shim_fail(EADDRINUSE) : -1;
    }
    darwin_attr attr = darwin_node_new_attr(&node, S_IFSOCK | ACCESSPERMS);
    int result = darwin_node_ops(&node)->make_socket(&node, &attr, ^int(const char *host) {
        darwin_socket_address target;
        int error = darwin_socket_address_set(darwin_runtime.registry->socket_dir, host, &target);
        if (error != 0) {
            return shim_fail(error);
        }
        if (!darwin_socket_address_enter(&target)) {
            return -1;
        }
        int bound = bind(fd, (struct sockaddr *)&target.storage, target.length);
        darwin_socket_address_leave(&target);
        return bound;
    });
    return result != 0 && errno == EEXIST ? shim_fail(EADDRINUSE) : result;
}
DARWIN_CALL(bind)

static bool redirect(int fd, struct sockaddr_storage *target, socklen_t *length) {
    if (!(darwin_udp_flags(fd) & DARWIN_UDP_NATIVE) && darwin_port_udp_to_relay(&darwin_runtime, fd, target, length)) {
        return true;
    }
    darwin_port_to_device(&darwin_runtime, fd, (struct sockaddr *)target, *length);
    return false;
}

static bool private_udp_port(int fd, uint16_t *port) {
    return !(darwin_udp_flags(fd) & DARWIN_UDP_NATIVE) && darwin_port_udp_is_private(&darwin_runtime, fd, port);
}

static int shim_connect(int fd, const struct sockaddr *program, socklen_t length) {
    darwin_address_buffer named;
    const struct sockaddr *address = (const struct sockaddr *)&named;
    if (!copyin_address(fd, program, length, &named)) {
        return -1;
    }
    darwin_socket_address target;
    int error = address_in(address, length, &target);
    if (error != 0) {
        return address_fail(fd, error);
    }
    if (!permitted("network-outbound", fd, address, length) || !darwin_socket_address_enter(&target)) {
        return -1;
    }
    struct sockaddr *host = (struct sockaddr *)&target.storage;
    redirect(fd, &target.storage, &target.length);
    int result = wait_connect(fd, host, target.length);
    if (darwin_ports_tracked(fd)) {
        darwin_ports_update();
    }
    darwin_socket_address_leave(&target);
    return result;
}
DARWIN_CALL_CANCELABLE(connect)

static int shim_connectx(int fd, const sa_endpoints_t *endpoints, sae_associd_t association, unsigned flags,
                         const struct iovec *vectors, unsigned count, size_t *size, sae_connid_t *connection) {
    sa_endpoints_t copy;
    if (endpoints == nullptr || !copyin(endpoints, &copy, sizeof(copy))) {
        return address_fail(fd, endpoints == nullptr ? EINVAL : EFAULT);
    }
    darwin_address_buffer target;
    if (copy.sae_dstaddr != nullptr) {
        if (!copyin_address(fd, copy.sae_dstaddr, copy.sae_dstaddrlen, &target) ||
            !permitted("network-outbound", fd, (const struct sockaddr *)&target, copy.sae_dstaddrlen)) {
            return -1;
        }
        socklen_t target_len = copy.sae_dstaddrlen;
        redirect(fd, &target.storage, &target_len);
        copy.sae_dstaddr = (struct sockaddr *)&target;
        copy.sae_dstaddrlen = target_len;
    }
    return wait_connectx(fd, &copy, association, flags, vectors, count, size, connection);
}
DARWIN_CALL(connectx)

static int shim_listen(int fd, int backlog) {
    if (!darwin_sandbox_permits_network("network-inbound", fd, nullptr, nullptr, nullptr)) {
        return -1;
    }
    return report_listener(fd, darwin_port_listen(&darwin_runtime, fd, backlog));
}
DARWIN_CALL(listen)

static int name_query(int fd, struct sockaddr *address, socklen_t *length, bool peer) {
    darwin_address_buffer host = {};
    socklen_t size = sizeof(host.bytes);
    int result =
        peer ? getpeername(fd, (struct sockaddr *)&host, &size) : getsockname(fd, (struct sockaddr *)&host, &size);
    if (result == 0) {
        if (peer) {
            uint16_t device_port = 0;
            if (private_udp_port(fd, &device_port) &&
                darwin_port_udp_from_relay(&darwin_runtime, device_port, &host.storage, &size, nullptr, nullptr)) {
                return copy_address_out(&host, size, address, length) ? 0 : -1;
            }
        } else {
            struct sockaddr_storage remote = {};
            socklen_t remote_len = sizeof(remote);
            if ((darwin_udp_flags(fd) & DARWIN_UDP_NATIVE) ||
                (getpeername(fd, (struct sockaddr *)&remote, &remote_len) == 0 &&
                 !darwin_port_is_local((struct sockaddr *)&remote))) {
                return copy_address_out(&host, size, address, length) ? 0 : -1;
            }
        }
        address_to_guest(fd, &host, &size, !peer);
        return copy_address_out(&host, size, address, length) ? 0 : -1;
    }
    return result;
}

static int shim_getsockname(int fd, struct sockaddr *address, socklen_t *length) {
    return name_query(fd, address, length, false);
}
DARWIN_CALL(getsockname)

static int shim_getpeername(int fd, struct sockaddr *address, socklen_t *length) {
    return name_query(fd, address, length, true);
}
DARWIN_CALL(getpeername)

// See accept_nocancel in bsd/kern/uipc_syscalls.c of xnu-12377.1.9. It ignores that the address cannot be stored, and
// leaves the new descriptor open when its length cannot.
static int shim_accept(int fd, struct sockaddr *address, socklen_t *length) {
    socklen_t capacity;
    if (address != nullptr && !copyin(length, &capacity, sizeof(capacity))) {
        return -1;
    }
    darwin_address_buffer host = {};
    socklen_t size;
    int result = darwin_port_accept(&darwin_runtime, fd, &host.storage, &size);
    if (result < 0 || address == nullptr) {
        return result;
    }
    address_to_guest(result, &host, &size, false);
    capacity = MIN(capacity, size);
    copy_bytes(&host, address, capacity);
    return copyout(&capacity, length, sizeof(capacity)) ? result : -1;
}
DARWIN_CALL_CANCELABLE(accept)

static int peer_process(int fd, pid_t *pid) {
    socklen_t size = sizeof(*pid);
    int result = getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, pid, &size);
#ifdef DARWIN_WORKER
    if (result == 0) {
        darwin_client_process_of_worker(worker_process.broker, *pid, pid);
    }
#endif
    return result;
}

static int peer_cred(int fd, darwin_cred *cred) {
    pid_t pid;
    if (peer_process(fd, &pid) != 0) {
        return -1;
    }
    if (darwin_peer_slot(pid, cred) != nullptr) {
        return 0;
    }
    struct xucred peer;
    socklen_t size = sizeof(peer);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &peer, &size) != 0) {
        return -1;
    }
    uid_t uid = peer.cr_uid == getuid() ? DARWIN_DATA_OWNER : peer.cr_uid;
    uint32_t ngroups = peer.cr_ngroups > 0 ? (uint32_t)peer.cr_ngroups : 1;
    if (ngroups > DARWIN_NGROUPS) {
        ngroups = DARWIN_NGROUPS;
    }
    *cred = (darwin_cred){.uid = uid, .ruid = uid, .svuid = uid, .auid = uid, .ngroups = ngroups};
    for (uint32_t i = 0; i < ngroups; ++i) {
        gid_t gid = i < (uint32_t)peer.cr_ngroups ? peer.cr_groups[i] : DARWIN_DATA_GROUP;
        cred->groups[i] = gid == getgid() ? DARWIN_DATA_GROUP : gid;
    }
    cred->rgid = cred->svgid = cred->groups[0];
    return 0;
}

static int option_out(const void *data, socklen_t size, void *value, socklen_t *length) {
    socklen_t capacity;
    if (!copyin(length, &capacity, sizeof(capacity))) {
        return -1;
    }
    capacity = MIN(capacity, size);
    return copyout(data, value, capacity) && copyout(&capacity, length, sizeof(capacity)) ? 0 : -1;
}

static int shim_getsockopt(int fd, int level, int name, void *value, socklen_t *length) {
    if (level == SOL_LOCAL && name == LOCAL_PEERPID && value != nullptr) {
        pid_t pid;
        return peer_process(fd, &pid) == 0 ? option_out(&pid, sizeof(pid), value, length) : -1;
    }
    if (level != SOL_LOCAL || name != LOCAL_PEERCRED || value == nullptr) {
        return getsockopt(fd, level, name, value, length);
    }
    struct sockaddr address;
    socklen_t size = sizeof(address);
    if (getsockname(fd, &address, &size) != 0) {
        return -1;
    }
    if (address.sa_family != AF_UNIX) {
        return getsockopt(fd, level, name, value, length);
    }
    darwin_cred cred;
    if (peer_cred(fd, &cred) != 0) {
        return -1;
    }
    struct xucred peer = {.cr_version = XUCRED_VERSION, .cr_uid = cred.uid, .cr_ngroups = (short)cred.ngroups};
    memcpy(peer.cr_groups, cred.groups, cred.ngroups * sizeof(gid_t));
    return option_out(&peer, sizeof(peer), value, length);
}
DARWIN_CALL(getsockopt)

static int shim_setsockopt(int fd, int level, int name, const void *value, socklen_t length) {
    int result = setsockopt(fd, level, name, value, length);
    if (result == 0 &&
        ((level == IPPROTO_IP && (name == IP_ADD_MEMBERSHIP || name == MCAST_JOIN_GROUP)) ||
         (level == IPPROTO_IPV6 && (name == IPV6_JOIN_GROUP || name == MCAST_JOIN_GROUP))) &&
        darwin_port_socket_proto(fd) == DARWIN_PORT_UDP) {
        darwin_udp_mark(fd, DARWIN_UDP_JOINED);
    }
    return result;
}
DARWIN_CALL(setsockopt)

static bool discard_udp(int fd, uint16_t port, const struct sockaddr_storage *source, int flags) {
    if (((darwin_udp_flags(fd) & (DARWIN_UDP_JOINED | DARWIN_UDP_SENT_MULTICAST)) &&
         darwin_runtime.registry->ports.guest[port] != DARWIN_MDNS_PORT) ||
        darwin_port_is_local((const struct sockaddr *)source)) {
        return false;
    }
    if (flags & MSG_PEEK) {
        char discard;
        (void)recvfrom(fd, &discard, 1, MSG_DONTWAIT, nullptr, nullptr);
    }
    return true;
}

static void rewrite_udp_cmsg(struct msghdr *message, const struct sockaddr_storage *local, socklen_t local_len) {
    if (local_len == 0) {
        return;
    }
    for (struct cmsghdr *c = CMSG_FIRSTHDR(message); c != nullptr; c = CMSG_NXTHDR(message, c)) {
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO &&
            ipc_control_size(message, c) >= CMSG_LEN(sizeof(struct in_pktinfo)) && local->ss_family == AF_INET) {
            struct in_pktinfo *info = (struct in_pktinfo *)CMSG_DATA(c);
            const struct in_addr *addr = &((const struct sockaddr_in *)local)->sin_addr;
            info->ipi_addr = *addr;
            info->ipi_spec_dst = *addr;
        } else if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_RECVDSTADDR &&
                   ipc_control_size(message, c) >= CMSG_LEN(sizeof(struct in_addr)) && local->ss_family == AF_INET) {
            memcpy(CMSG_DATA(c), &((const struct sockaddr_in *)local)->sin_addr, sizeof(struct in_addr));
        } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO &&
                   ipc_control_size(message, c) >= CMSG_LEN(sizeof(struct in6_pktinfo)) &&
                   local->ss_family == AF_INET6) {
            struct in6_pktinfo *info = (struct in6_pktinfo *)CMSG_DATA(c);
            info->ipi6_addr = ((const struct sockaddr_in6 *)local)->sin6_addr;
        }
    }
}

// Gives the program what its buffer takes, as XNU does (xnu-12377.1.9, bsd/kern/uipc_syscalls.c, copyout_control).
static bool copy_control_out(const struct msghdr *received, struct msghdr *message) {
    message->msg_flags = received->msg_flags;
    if (message->msg_control == nullptr) {
        return true;
    }
    size_t size = MIN(message->msg_controllen, received->msg_controllen);
    bool cut = size < received->msg_controllen;
    for (const struct cmsghdr *c = CMSG_FIRSTHDR(received); cut && c != nullptr; c = CMSG_NXTHDR(received, c)) {
        cut = (const uint8_t *)c - (const uint8_t *)received->msg_control != (ptrdiff_t)size;
    }
    if (cut) {
        message->msg_flags |= MSG_CTRUNC;
    }
    message->msg_controllen = (socklen_t)size;
    return copyout(received->msg_control, message->msg_control, size);
}

// See copyout_sa in bsd/kern/uipc_syscalls.c of xnu-12377.1.9.
static void copy_name_out(const darwin_address_buffer *address, socklen_t length, struct msghdr *message) {
    if (message->msg_namelen != 0 &&
        !copy_bytes(address, message->msg_name, MIN(message->msg_namelen, length)).number) {
        message->msg_namelen = length;
    }
}

static ssize_t receive_into(int fd, struct msghdr *message, int flags, void *control, socklen_t capacity) {
    uint16_t device_port = 0;
    bool private_udp = private_udp_port(fd, &device_port);
    for (;;) {
        darwin_address_buffer host = {};
        struct msghdr copy = *message;
        copy.msg_control = control;
        copy.msg_controllen = capacity;
        if (message->msg_name != nullptr || private_udp) {
            copy.msg_name = &host;
            copy.msg_namelen = sizeof(host.bytes);
        }
        ssize_t count = wait_recvmsg(fd, &copy, flags);
        if (count < 0) {
            return count;
        }
        if (private_udp && copy.msg_namelen > 0 && discard_udp(fd, device_port, &host.storage, flags)) {
            continue;
        }
        struct sockaddr_storage real_local = {};
        socklen_t real_local_len = 0;
        bool relayed = private_udp && copy.msg_namelen > 0 &&
                       darwin_port_udp_from_relay(&darwin_runtime, device_port, &host.storage, &copy.msg_namelen,
                                                  &real_local, &real_local_len);
        if (relayed) {
            rewrite_udp_cmsg(&copy, &real_local, real_local_len);
        }
        bool has_rights = false;
        // The kernel only shows zeros for descriptors in a message that stays.
        if (!(flags & MSG_PEEK)) {
            for (struct cmsghdr *c = CMSG_FIRSTHDR(&copy); c != nullptr; c = CMSG_NXTHDR(&copy, c)) {
                size_t n = ipc_control_fds(&copy, c);
                has_rights |= n > 0;
                int *fds = (int *)CMSG_DATA(c);
                for (size_t i = 0; i < n; ++i) {
                    int received = darwin_vfd_receive(fds[i]);
                    fds[i] = received == -ENOENT ? darwin_fd_imported(fds[i]) : received;
                }
            }
        }
        if (has_rights) {
            darwin_ports_start();
        }
        if (message->msg_name != nullptr) {
            if (!relayed) {
                address_to_guest(fd, &host, &copy.msg_namelen, false);
            }
            copy_name_out(&host, copy.msg_namelen, message);
        }
        return copy_control_out(&copy, message) ? count : -1;
    }
}

// The message is one of the runtime, and what it points to belongs to the program.
static ssize_t receive(int fd, struct msghdr *message, int flags) {
    // XNU opens the descriptors that the buffer of the program does not take as well.
    _Alignas(struct cmsghdr) uint8_t control[CMSG_SPACE(IPC_MESSAGE_FDS * sizeof(int))];
    if (message->msg_control == nullptr || message->msg_controllen <= sizeof(control)) {
        return receive_into(fd, message, flags, control, sizeof(control));
    }
    void *larger = runtime_malloc(message->msg_controllen);
    if (larger == nullptr) {
        return shim_fail(ENOMEM);
    }
    ssize_t count = receive_into(fd, message, flags, larger, message->msg_controllen);
    int saved = errno;
    runtime_free(larger);
    errno = saved;
    return count;
}

static ssize_t shim_recvmsg(int fd, struct msghdr *program, int flags) {
    struct msghdr message;
    if (!copyin(program, &message, sizeof(message))) {
        return -1;
    }
    ssize_t count = receive(fd, &message, flags);
    return count < 0 || copyout(&message, program, sizeof(message)) ? count : -1;
}
DARWIN_CALL_CANCELABLE(recvmsg)

// From bsd/sys/socket_private.h in xnu.
struct msghdr_x {
    void *msg_name;
    socklen_t msg_namelen;
    struct iovec *msg_iov;
    int msg_iovlen;
    void *msg_control;
    socklen_t msg_controllen;
    int msg_flags;
    size_t msg_datalen;
};

enum : int { MSG_NBIO = 0x20000 };

// XNU takes this many messages at once (SO_MAX_MSG_X_DEFAULT).
enum : unsigned { RECEIVE_MAX = 256 };

static ssize_t shim_recvmsg_x(int fd, struct msghdr_x *messages, unsigned count, int flags) {
    if (count == 0 || count > IOV_MAX || (flags & ~(MSG_DONTWAIT | MSG_NBIO)) != 0) {
        return address_fail(fd, EINVAL);
    }
    count = MIN(count, RECEIVE_MAX);
    unsigned received = 0;
    for (; received < count; ++received) {
        // XNU has taken the message from the socket when it finds that there is no place for it.
        struct iovec nothing = {};
        struct msghdr_x item;
        bool placed = copyin(&messages[received], &item, sizeof(item));
        struct msghdr message = {.msg_iov = &nothing, .msg_iovlen = 1};
        if (placed) {
            message = (struct msghdr){
                .msg_name = item.msg_name,
                .msg_namelen = item.msg_namelen,
                .msg_iov = item.msg_iov,
                .msg_iovlen = item.msg_iovlen,
                .msg_control = item.msg_control,
                .msg_controllen = item.msg_controllen,
            };
        }
        ssize_t length = receive(fd, &message, received == 0 ? flags : flags | MSG_DONTWAIT);
        if (length < 0 && received > 0 && (errno == EWOULDBLOCK || errno == EINTR)) {
            break;
        }
        if (length < 0) {
            return -1;
        }
        if (!placed) {
            return shim_fail(EFAULT);
        }
        item.msg_namelen = message.msg_namelen;
        item.msg_controllen = message.msg_controllen;
        item.msg_flags = message.msg_flags;
        item.msg_datalen = (size_t)length;
        if (!copyout(&item, &messages[received], sizeof(item))) {
            return -1;
        }
    }
    return received;
}
DARWIN_CALL(recvmsg_x)

// The first header of what a program sends, or the next one. XNU ends at one whose length cannot be right
// (xnu-12377.1.9, bsd/kern/uipc_socket2.c, is_cmsg_valid).
static struct cmsghdr *sent_control(const struct msghdr *message, struct cmsghdr *header) {
    struct cmsghdr *next = header == nullptr ? CMSG_FIRSTHDR(message) : CMSG_NXTHDR(message, header);
    return next != nullptr && next->cmsg_len >= sizeof(*next) && ipc_control_size(message, next) == next->cmsg_len
               ? next
               : nullptr;
}

static void patch_outbound_udp_cmsg(struct msghdr *message, const struct sockaddr_storage *relay) {
    for (struct cmsghdr *c = nullptr; (c = sent_control(message, c)) != nullptr;) {
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO &&
            ipc_control_size(message, c) >= CMSG_LEN(sizeof(struct in_pktinfo))) {
            struct in_pktinfo *info = (struct in_pktinfo *)CMSG_DATA(c);
            if (relay->ss_family == AF_INET) {
                info->ipi_ifindex = 0;
                info->ipi_spec_dst = ((const struct sockaddr_in *)relay)->sin_addr;
                info->ipi_addr = info->ipi_spec_dst;
            } else if (relay->ss_family == AF_INET6 &&
                       IN6_IS_ADDR_V4MAPPED(&((const struct sockaddr_in6 *)relay)->sin6_addr)) {
                info->ipi_ifindex = 0;
                memcpy(&info->ipi_spec_dst, &((const struct sockaddr_in6 *)relay)->sin6_addr.s6_addr[12], 4);
                info->ipi_addr = info->ipi_spec_dst;
            }
        } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO &&
                   ipc_control_size(message, c) >= CMSG_LEN(sizeof(struct in6_pktinfo)) &&
                   relay->ss_family == AF_INET6) {
            struct in6_pktinfo *info = (struct in6_pktinfo *)CMSG_DATA(c);
            const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)relay;
            info->ipi6_addr = in6->sin6_addr;
            info->ipi6_ifindex = IN6_IS_ADDR_LINKLOCAL(&in6->sin6_addr) ? in6->sin6_scope_id : 0;
        }
    }
}

// The most control data that XNU takes, of which it makes twice as much and lets that have MCLBYTES
// (xnu-12377.1.9, bsd/kern/uipc_syscalls.c, sockargs).
enum : size_t { CONTROL_MAX = (2048 - sizeof(struct cmsghdr)) / 2 + sizeof(struct cmsghdr) };

// What stands for descriptors that only this process knows while they are in a message.
typedef struct {
    int sent[CONTROL_MAX / sizeof(int)];
    size_t count;
} sent_rights;

static void sent_rights_finish(const sent_rights *rights, bool delivered) {
    int saved = errno;
    for (size_t i = 0; i < rights->count; ++i) {
        darwin_vfd_sent(rights->sent[i], delivered);
    }
    errno = saved;
}

// Changes the control data in place.
static bool send_rights(struct msghdr *message, sent_rights *rights) {
    for (struct cmsghdr *c = nullptr; (c = sent_control(message, c)) != nullptr;) {
        size_t count = ipc_control_fds(message, c);
        int *fds = (int *)CMSG_DATA(c);
        for (size_t i = 0; i < count; ++i) {
            if (!darwin_vfd_is_virtual(fds[i])) {
                continue;
            }
            int sent = darwin_vfd_send(fds[i]);
            if (sent < 0) {
                return false;
            }
            rights->sent[rights->count++] = sent;
            fds[i] = sent;
        }
    }
    return true;
}

static void multicast_sent(int fd, const darwin_socket_address *target) {
    if (darwin_port_multicast((const struct sockaddr *)&target->storage, target->length) &&
        darwin_port_socket_proto(fd) == DARWIN_PORT_UDP) {
        darwin_udp_mark(fd, DARWIN_UDP_SENT_MULTICAST);
    }
}

// Whether a signal came before the call waits. One that does not have to wait still goes through then, as otherwise
// signals that keep coming would start it over forever.
static bool sends_before_signal(void) {
    const darwin_gate *gate = darwin_gate_current();
    return gate->signaled && !gate->kicked;
}

static ssize_t send_message(int fd, const struct msghdr *message, int flags) {
    if (flags & MSG_DONTWAIT) {
        return sendmsg(fd, message, flags);
    }
    if (sends_before_signal()) {
        ssize_t count = sendmsg(fd, message, flags | MSG_DONTWAIT);
        if (count >= 0 || errno != EWOULDBLOCK) {
            return count;
        }
    }
    return wait_sendmsg(fd, message, flags);
}

static ssize_t send_bytes(int fd, const void *buffer, size_t size, int flags, const struct sockaddr *address,
                          socklen_t length) {
    if (flags & MSG_DONTWAIT) {
        return sendto(fd, buffer, size, flags, address, length);
    }
    if (sends_before_signal()) {
        ssize_t count = sendto(fd, buffer, size, flags | MSG_DONTWAIT, address, length);
        if (count >= 0 || errno != EWOULDBLOCK) {
            return count;
        }
    }
    return wait_sendto(fd, buffer, size, flags, address, length);
}

static ssize_t shim_sendmsg(int fd, const struct msghdr *program, int flags) {
    struct msghdr message;
    if (!copyin(program, &message, sizeof(message))) {
        return -1;
    }
    darwin_socket_address target = {};
    bool named = message.msg_name != nullptr;
    bool redirected = false;
    if (named) {
        darwin_address_buffer buffer;
        const struct sockaddr *address = (const struct sockaddr *)&buffer;
        if (!copyin_address(fd, message.msg_name, message.msg_namelen, &buffer)) {
            return -1;
        }
        int error = address_in(address, message.msg_namelen, &target);
        if (error != 0) {
            return address_fail(fd, error);
        }
        if (!permitted("network-outbound", fd, address, message.msg_namelen)) {
            return -1;
        }
        redirected = redirect(fd, &target.storage, &target.length);
        message.msg_name = &target.storage;
        message.msg_namelen = target.length;
        if (!darwin_socket_address_enter(&target)) {
            return -1;
        }
    }
    _Alignas(struct cmsghdr) uint8_t control[CONTROL_MAX];
    sent_rights rights;
    rights.count = 0;
    bool ready = true;
    if (message.msg_control != nullptr) {
        if (message.msg_controllen < sizeof(struct cmsghdr) || message.msg_controllen > sizeof(control)) {
            address_fail(fd, EINVAL);
            ready = false;
        } else if (!copyin(message.msg_control, control, message.msg_controllen)) {
            address_fail(fd, EFAULT);
            ready = false;
        } else {
            message.msg_control = control;
            if (redirected) {
                patch_outbound_udp_cmsg(&message, &target.storage);
            }
            ready = send_rights(&message, &rights);
        }
    }
    ssize_t count = ready ? send_message(fd, &message, flags) : -1;
    int saved = errno;
    if (named) {
        if (count >= 0) {
            multicast_sent(fd, &target);
        }
        darwin_socket_address_leave(&target);
    }
    errno = saved;
    sent_rights_finish(&rights, count >= 0);
    return count;
}
DARWIN_CALL_CANCELABLE(sendmsg)

static ssize_t shim_sendto(int fd, const void *buffer, size_t size, int flags, const struct sockaddr *program,
                           socklen_t length) {
    if (program == nullptr) {
        return send_bytes(fd, buffer, size, flags, nullptr, length);
    }
    darwin_address_buffer named;
    const struct sockaddr *address = (const struct sockaddr *)&named;
    if (!copyin_address(fd, program, length, &named)) {
        return -1;
    }
    darwin_socket_address target;
    int error = address_in(address, length, &target);
    if (error != 0) {
        return address_fail(fd, error);
    }
    if (!permitted("network-outbound", fd, address, length)) {
        return -1;
    }
    redirect(fd, &target.storage, &target.length);
    if (!darwin_socket_address_enter(&target)) {
        return -1;
    }
    ssize_t count = send_bytes(fd, buffer, size, flags, (const struct sockaddr *)&target.storage, target.length);
    if (count >= 0) {
        multicast_sent(fd, &target);
    }
    darwin_socket_address_leave(&target);
    return count;
}
DARWIN_CALL_CANCELABLE(sendto)

static ssize_t shim_recvfrom(int fd, void *buffer, size_t size, int flags, struct sockaddr *address,
                             socklen_t *length) {
    socklen_t capacity = 0;
    if (length != nullptr && !copyin(length, &capacity, sizeof(capacity))) {
        return -1;
    }
    struct iovec vector = {buffer, size};
    struct msghdr message = {
        .msg_name = address,
        .msg_namelen = capacity,
        .msg_iov = &vector,
        .msg_iovlen = 1,
    };
    ssize_t count = receive(fd, &message, flags);
    return count < 0 || address == nullptr || length == nullptr ||
                   copyout(&message.msg_namelen, length, sizeof(*length))
               ? count
               : -1;
}
DARWIN_CALL_CANCELABLE(recvfrom)

static ssize_t shim_recv(int fd, void *buffer, size_t size, int flags) {
    return shim_recvfrom(fd, buffer, size, flags, nullptr, nullptr);
}
DARWIN_CALL_CANCELABLE(recv)
