#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/process/credentials.h"
#include "runner/runtime.h"
#include "runner/shim.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct {
    struct sockaddr_storage storage;
    socklen_t length;
    // What a path in `storage` is relative to, unless it is empty.
    char directory[PATH_MAX];
} host_address;

extern int pthread_chdir_np(const char *path);
extern int pthread_fchdir_np(int fd);

static int shorten_path(const char *host, host_address *out) {
    struct sockaddr_un *un = (struct sockaddr_un *)&out->storage;
    const char *name = strrchr(host, '/') + 1;
    if (strlcpy(un->sun_path, name, sizeof(un->sun_path)) >= sizeof(un->sun_path)) {
        return ENAMETOOLONG;
    }
    strlcpy(out->directory, host, (size_t)(name - host) + 1);
    return 0;
}

static bool address_enter(const host_address *address) {
    return !*address->directory || pthread_chdir_np(address->directory) == 0;
}

static void address_leave(const host_address *address) {
    if (*address->directory) {
        int saved = errno;
        pthread_fchdir_np(-1);
        errno = saved;
    }
}

static int address_in(const struct sockaddr *address, socklen_t length, darwin_access access, host_address *out) {
    *out = (host_address){};
    if (length > sizeof(out->storage)) {
        return EINVAL;
    }
    if (length == 0) {
        return 0;
    }
    memcpy(&out->storage, address, length);
    out->length = length;
    if (length < offsetof(struct sockaddr_un, sun_path) || address->sa_family != AF_UNIX) {
        return 0;
    }
    struct sockaddr_un *un = (struct sockaddr_un *)&out->storage;
    char guest[sizeof(un->sun_path) + 1] = "";
    memcpy(guest, un->sun_path, MIN(length - offsetof(struct sockaddr_un, sun_path), sizeof(un->sun_path)));
    if (guest[0] == '\0') {
        return 0;
    }
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!darwin_node_lookup_host(AT_FDCWD, guest, true, access, &node, host)) {
        return errno;
    }
    memset(un->sun_path, 0, sizeof(un->sun_path));
    if (strlen(host) < sizeof(un->sun_path)) {
        strcpy(un->sun_path, host);
    } else if (!*darwin_runtime.registry->socket_dir) {
        int error = shorten_path(host, out);
        if (error != 0) {
            return error;
        }
    } else {
        // XNU follows the last symlink for AF_UNIX bind as well as connect.
        snprintf(un->sun_path, sizeof(un->sun_path), "%s/u%016llx", darwin_runtime.registry->socket_dir,
                 path_inode(host));
        if (symlink(host, un->sun_path) != 0) {
            if (errno != EEXIST) {
                return errno;
            }
            char target[PATH_MAX];
            ssize_t n = readlink(un->sun_path, target, sizeof(target));
            if (n < 0 || (size_t)n != strlen(host) || memcmp(target, host, (size_t)n)) {
                return n < 0 ? errno : EADDRINUSE;
            }
        }
    }
    out->length = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(un->sun_path) + 1);
    un->sun_len = (uint8_t)out->length;
    return 0;
}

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
        un->sun_path[sizeof(un->sun_path) - 1] = '\0';
        const char *path = un->sun_path;
        const char *directory = darwin_runtime.registry->socket_dir;
        char target[PATH_MAX];
        if (*directory != '\0' && path_within(path, directory, strlen(directory))) {
            ssize_t n = readlink(path, target, sizeof(target) - 1);
            if (n > 0) {
                target[n] = '\0';
                path = target;
            }
        }
        if (darwin_guest_path_from_host(&darwin_runtime, path, guest)) {
            const char *name = guest;
            char cwd[DARWIN_PATH_MAX];
            if (strlen(name) >= sizeof(un->sun_path) && shim_getcwd(cwd, sizeof(cwd)) &&
                path_within(guest, cwd, strlen(cwd)) && guest[strlen(cwd)] == '/') {
                name += strlen(cwd) + 1;
            }
            strlcpy(un->sun_path, name, sizeof(un->sun_path));
            copy_length = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(un->sun_path) + 1);
            un->sun_len = (uint8_t)copy_length;
        }
    }
    memcpy(address, &copy, copy_length < *length ? copy_length : *length);
    *length = copy_length;
}

// MARK: - Connections

static int connect_or_bind(int fd, const struct sockaddr *address, socklen_t length, bool binding) {
    host_address target;
    int error = address_in(address, length, binding ? DARWIN_ACCESS_CREATE : DARWIN_ACCESS_READ, &target);
    if (error != 0) {
        return shim_fail(error);
    }
    if (!address_enter(&target)) {
        return -1;
    }
    const struct sockaddr *host = (const struct sockaddr *)&target.storage;
    int result = binding ? bind(fd, host, target.length) : connect(fd, host, target.length);
    address_leave(&target);
    return result;
}

static int shim_bind(int fd, const struct sockaddr *address, socklen_t length) {
    return connect_or_bind(fd, address, length, true);
}
DARWIN_SHIM(bind)

static int shim_connect(int fd, const struct sockaddr *address, socklen_t length) {
    return connect_or_bind(fd, address, length, false);
}
DARWIN_SHIM(connect)

static int name_query(int fd, struct sockaddr *address, socklen_t *length, bool peer) {
    struct sockaddr_storage host = {};
    socklen_t size = sizeof(host);
    int result =
        peer ? getpeername(fd, (struct sockaddr *)&host, &size) : getsockname(fd, (struct sockaddr *)&host, &size);
    if (result == 0) {
        address_out(&host, size, address, length);
    }
    return result;
}

static int shim_getsockname(int fd, struct sockaddr *address, socklen_t *length) {
    return name_query(fd, address, length, false);
}
DARWIN_SHIM(getsockname)

static int shim_getpeername(int fd, struct sockaddr *address, socklen_t *length) {
    return name_query(fd, address, length, true);
}
DARWIN_SHIM(getpeername)

static int shim_accept(int fd, struct sockaddr *address, socklen_t *length) {
    if (address == nullptr) {
        return darwin_fd_created(accept(fd, nullptr, nullptr));
    }
    struct sockaddr_storage host = {};
    socklen_t size = sizeof(host);
    int result = darwin_fd_created(accept(fd, (struct sockaddr *)&host, &size));
    if (result >= 0) {
        address_out(&host, size, address, length);
    }
    return result;
}
DARWIN_SHIM(accept)

static int peer_cred(int fd, darwin_cred *cred) {
    pid_t pid;
    socklen_t size = sizeof(pid);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &size) != 0) {
        return -1;
    }
    if (darwin_peer_slot(pid, cred) != nullptr) {
        return 0;
    }
    struct xucred peer;
    size = sizeof(peer);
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

static int shim_getpeereid(int fd, uid_t *uid, gid_t *gid) {
    darwin_cred cred;
    if (peer_cred(fd, &cred) != 0) {
        return -1;
    }
    *uid = cred.uid;
    *gid = cred.groups[0];
    return 0;
}
DARWIN_SHIM(getpeereid)

static int shim_getsockopt(int fd, int level, int name, void *value, socklen_t *length) {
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
    if (*length > sizeof(peer)) {
        *length = sizeof(peer);
    }
    memcpy(value, &peer, *length);
    return 0;
}
DARWIN_SHIM(getsockopt)

static ssize_t shim_recvmsg(int fd, struct msghdr *message, int flags) {
    struct sockaddr_storage host = {};
    struct msghdr copy = *message;
    if (message->msg_name != nullptr) {
        copy.msg_name = &host;
        copy.msg_namelen = sizeof(host);
    }
    ssize_t count = recvmsg(fd, &copy, flags);
    if (count < 0) {
        return count;
    }
    address_out(&host, copy.msg_namelen, message->msg_name, &message->msg_namelen);
    message->msg_controllen = copy.msg_controllen;
    message->msg_flags = copy.msg_flags;
    return count;
}
DARWIN_SHIM(recvmsg)

static ssize_t shim_sendmsg(int fd, const struct msghdr *message, int flags) {
    if (message->msg_name == nullptr) {
        return sendmsg(fd, message, flags);
    }
    host_address target;
    int error = address_in(message->msg_name, message->msg_namelen, DARWIN_ACCESS_READ, &target);
    if (error != 0) {
        return shim_fail(error);
    }
    struct msghdr copy = *message;
    copy.msg_name = &target.storage;
    copy.msg_namelen = target.length;
    if (!address_enter(&target)) {
        return -1;
    }
    ssize_t count = sendmsg(fd, &copy, flags);
    address_leave(&target);
    return count;
}
DARWIN_SHIM(sendmsg)

static ssize_t shim_sendto(int fd, const void *buffer, size_t size, int flags, const struct sockaddr *address,
                           socklen_t length) {
    if (address == nullptr) {
        return sendto(fd, buffer, size, flags, address, length);
    }
    host_address target;
    int error = address_in(address, length, DARWIN_ACCESS_READ, &target);
    if (error != 0) {
        return shim_fail(error);
    }
    if (!address_enter(&target)) {
        return -1;
    }
    ssize_t count = sendto(fd, buffer, size, flags, (const struct sockaddr *)&target.storage, target.length);
    address_leave(&target);
    return count;
}
DARWIN_SHIM(sendto)

static ssize_t shim_recvfrom(int fd, void *buffer, size_t size, int flags, struct sockaddr *address,
                             socklen_t *length) {
    if (address == nullptr) {
        return recvfrom(fd, buffer, size, flags, nullptr, nullptr);
    }
    struct sockaddr_storage host = {};
    socklen_t host_length = sizeof(host);
    ssize_t count = recvfrom(fd, buffer, size, flags, (struct sockaddr *)&host, &host_length);
    if (count >= 0) {
        address_out(&host, host_length, address, length);
    }
    return count;
}
DARWIN_SHIM(recvfrom)
