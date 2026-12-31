#define __APPLE_USE_RFC_3542 1

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/process/credentials.h"
#include "runner/runtime.h"
#include "runner/sandbox/sandbox.h"
#include "runner/shim.h"
#include "runner/system/ports.h"
#include "shared/ipc.h"
#include "shared/ports.h"
#include "shared/socket_address.h"
#include "shared/volume.h"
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

// The path that the address names, or nullptr when it has none.
static const char *address_path(const struct sockaddr *address, socklen_t length,
                                char path[sizeof(((struct sockaddr_un *)nullptr)->sun_path) + 1]) {
    static const size_t offset = offsetof(struct sockaddr_un, sun_path);
    if (length < offset || length > sizeof(struct sockaddr_storage) || address->sa_family != AF_UNIX) {
        return nullptr;
    }
    size_t size = MIN(length - offset, sizeof(((struct sockaddr_un *)nullptr)->sun_path));
    memcpy(path, ((const struct sockaddr_un *)address)->sun_path, size);
    path[size] = '\0';
    return path[0] == '\0' ? nullptr : path;
}

static int address_in(const struct sockaddr *address, socklen_t length, darwin_socket_address *out) {
    *out = (darwin_socket_address){.length = length};
    if (length > sizeof(out->storage)) {
        return EINVAL;
    }
    char path[sizeof(((struct sockaddr_un *)nullptr)->sun_path) + 1];
    if (length == 0 || address_path(address, length, path) == nullptr) {
        memcpy(&out->storage, address, length);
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

static bool permitted(const char *operation, int fd, const struct sockaddr *address, socklen_t length) {
    if (darwin_sandbox_profile() == nullptr) {
        return true;
    }
    struct sockaddr_storage copy = {};
    memcpy(&copy, address, MIN(length, sizeof(copy)));
    const struct sockaddr *end = (const struct sockaddr *)&copy;
    bool binds = strcmp(operation, "network-bind") == 0;
    char path[sizeof(((struct sockaddr_un *)nullptr)->sun_path) + 1];
    DARWIN_NODE(node);
    bool named = address_path(end, length, path) != nullptr;
    if (named && !darwin_node_resolve_at(AT_FDCWD, path, true, &node)) {
        return false;
    }
    return darwin_sandbox_permits_network(operation, fd, binds ? end : nullptr, binds ? nullptr : end,
                                          named ? node.guest : nullptr);
}

static void address_out(int fd, const struct sockaddr_storage *host, socklen_t host_length, bool local,
                        struct sockaddr *address, socklen_t *length) {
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
        if (darwin_path_to_guest(path, guest)) {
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
    darwin_port_to_guest(&darwin_runtime, (struct sockaddr *)&copy, copy_length, local, darwin_port_socket_proto(fd));
    memcpy(address, &copy, copy_length < *length ? copy_length : *length);
    *length = copy_length;
}

// MARK: - Connections

static int report_listener(int fd, int result) {
    ipc_listener listener;
    if (result == 0 && darwin_port_describe(&darwin_runtime, fd, &listener)) {
        darwin_ports_update();
    }
    return result;
}

static void copy_address_out(const struct sockaddr_storage *host, socklen_t host_length, struct sockaddr *address,
                             socklen_t *length) {
    if (address == nullptr || length == nullptr) {
        return;
    }
    memcpy(address, host, host_length < *length ? host_length : *length);
    *length = host_length;
}

static int shim_bind(int fd, const struct sockaddr *address, socklen_t length) {
    if (!permitted("network-bind", fd, address, length)) {
        return -1;
    }
    char path[sizeof(((struct sockaddr_un *)nullptr)->sun_path) + 1];
    if (address_path(address, length, path) == nullptr) {
        struct sockaddr_storage host = {};
        if (length > sizeof(host)) {
            return shim_fail(EINVAL);
        }
        memcpy(&host, address, length);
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
DARWIN_SHIM(bind)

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

static int shim_connect(int fd, const struct sockaddr *address, socklen_t length) {
    darwin_socket_address target;
    int error = address_in(address, length, &target);
    if (error != 0) {
        return shim_fail(error);
    }
    if (!permitted("network-outbound", fd, address, length) || !darwin_socket_address_enter(&target)) {
        return -1;
    }
    struct sockaddr *host = (struct sockaddr *)&target.storage;
    redirect(fd, &target.storage, &target.length);
    int result = connect(fd, host, target.length);
    if (darwin_ports_tracked(fd)) {
        darwin_ports_update();
    }
    darwin_socket_address_leave(&target);
    return result;
}
DARWIN_SHIM(connect)

static int shim_connectx(int fd, const sa_endpoints_t *endpoints, sae_associd_t association, unsigned flags,
                         const struct iovec *vectors, unsigned count, size_t *size, sae_connid_t *connection) {
    sa_endpoints_t copy = *endpoints;
    struct sockaddr_storage target;
    if (copy.sae_dstaddr != nullptr && copy.sae_dstaddrlen <= sizeof(target)) {
        if (!permitted("network-outbound", fd, copy.sae_dstaddr, copy.sae_dstaddrlen)) {
            return -1;
        }
        memcpy(&target, copy.sae_dstaddr, copy.sae_dstaddrlen);
        socklen_t target_len = copy.sae_dstaddrlen;
        redirect(fd, &target, &target_len);
        copy.sae_dstaddr = (struct sockaddr *)&target;
        copy.sae_dstaddrlen = target_len;
    }
    return connectx(fd, &copy, association, flags, vectors, count, size, connection);
}
DARWIN_SHIM(connectx)

static int shim_listen(int fd, int backlog) {
    if (!darwin_sandbox_permits_network("network-inbound", fd, nullptr, nullptr, nullptr)) {
        return -1;
    }
    return report_listener(fd, darwin_port_listen(&darwin_runtime, fd, backlog));
}
DARWIN_SHIM(listen)

static int name_query(int fd, struct sockaddr *address, socklen_t *length, bool peer) {
    struct sockaddr_storage host = {};
    socklen_t size = sizeof(host);
    int result =
        peer ? getpeername(fd, (struct sockaddr *)&host, &size) : getsockname(fd, (struct sockaddr *)&host, &size);
    if (result == 0) {
        if (peer) {
            uint16_t device_port = 0;
            if (private_udp_port(fd, &device_port) &&
                darwin_port_udp_from_relay(&darwin_runtime, device_port, &host, &size, nullptr, nullptr)) {
                copy_address_out(&host, size, address, length);
                return 0;
            }
        } else {
            struct sockaddr_storage remote = {};
            socklen_t remote_len = sizeof(remote);
            if ((darwin_udp_flags(fd) & DARWIN_UDP_NATIVE) ||
                (getpeername(fd, (struct sockaddr *)&remote, &remote_len) == 0 &&
                 !darwin_port_is_local((struct sockaddr *)&remote))) {
                copy_address_out(&host, size, address, length);
                return 0;
            }
        }
        address_out(fd, &host, size, !peer, address, length);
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
    struct sockaddr_storage host;
    socklen_t size;
    int result = darwin_port_accept(&darwin_runtime, fd, &host, &size);
    if (result >= 0 && address != nullptr) {
        address_out(result, &host, size, false, address, length);
    }
    return result;
}
DARWIN_SHIM(accept)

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
    if (level == SOL_LOCAL && name == LOCAL_PEERPID && value != nullptr && *length >= sizeof(pid_t)) {
        *length = sizeof(pid_t);
        return peer_process(fd, value);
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
    if (*length > sizeof(peer)) {
        *length = sizeof(peer);
    }
    memcpy(value, &peer, *length);
    return 0;
}
DARWIN_SHIM(getsockopt)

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
DARWIN_SHIM(setsockopt)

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
    if (!message->msg_control || message->msg_controllen == 0 || local_len == 0) {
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
static void copy_control_out(const struct msghdr *received, struct msghdr *message) {
    message->msg_flags = received->msg_flags;
    if (message->msg_control == nullptr) {
        return;
    }
    size_t size = MIN(message->msg_controllen, received->msg_controllen);
    bool cut = size < received->msg_controllen;
    for (const struct cmsghdr *c = CMSG_FIRSTHDR(received); cut && c != nullptr; c = CMSG_NXTHDR(received, c)) {
        cut = (const uint8_t *)c - (const uint8_t *)received->msg_control != (ptrdiff_t)size;
    }
    if (cut) {
        message->msg_flags |= MSG_CTRUNC;
    }
    memcpy(message->msg_control, received->msg_control, size);
    message->msg_controllen = (socklen_t)size;
}

static ssize_t shim_recvmsg(int fd, struct msghdr *message, int flags) {
    uint16_t device_port = 0;
    bool private_udp = private_udp_port(fd, &device_port);
    // XNU opens the descriptors that the buffer of the program does not take as well.
    _Alignas(struct cmsghdr) uint8_t control[CMSG_SPACE(IPC_MESSAGE_FDS * sizeof(int))];
    bool short_control = message->msg_control == nullptr || message->msg_controllen < sizeof(control);
    for (;;) {
        struct sockaddr_storage host = {};
        struct msghdr copy = *message;
        if (short_control) {
            copy.msg_control = control;
            copy.msg_controllen = sizeof(control);
        }
        if (message->msg_name != nullptr || private_udp) {
            copy.msg_name = &host;
            copy.msg_namelen = sizeof(host);
        }
        ssize_t count = recvmsg(fd, &copy, flags);
        if (count < 0) {
            return count;
        }
        if (private_udp && copy.msg_namelen > 0 && discard_udp(fd, device_port, &host, flags)) {
            continue;
        }
        struct sockaddr_storage real_local = {};
        socklen_t real_local_len = 0;
        if (private_udp && copy.msg_namelen > 0 &&
            darwin_port_udp_from_relay(&darwin_runtime, device_port, &host, &copy.msg_namelen, &real_local,
                                       &real_local_len)) {
            copy_address_out(&host, copy.msg_namelen, message->msg_name, &message->msg_namelen);
            rewrite_udp_cmsg(&copy, &real_local, real_local_len);
        } else if (message->msg_name != nullptr) {
            address_out(fd, &host, copy.msg_namelen, false, message->msg_name, &message->msg_namelen);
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
        if (short_control) {
            copy_control_out(&copy, message);
        } else {
            message->msg_controllen = copy.msg_controllen;
            message->msg_flags = copy.msg_flags;
        }
        if (has_rights) {
            darwin_ports_start();
        }
        return count;
    }
}
DARWIN_SHIM(recvmsg)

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

static ssize_t shim_recvmsg_x(int fd, struct msghdr_x *messages, unsigned count, int flags) {
    unsigned received = 0;
    ssize_t length = 1;
    while (received < count && length > 0) {
        struct msghdr_x *item = &messages[received];
        struct msghdr message = {
            .msg_name = item->msg_name,
            .msg_namelen = item->msg_namelen,
            .msg_iov = item->msg_iov,
            .msg_iovlen = item->msg_iovlen,
            .msg_control = item->msg_control,
            .msg_controllen = item->msg_controllen,
        };
        length = shim_recvmsg(fd, &message, received == 0 ? flags : flags | MSG_DONTWAIT);
        if (length < 0) {
            return received == 0 ? -1 : (ssize_t)received;
        }
        item->msg_namelen = message.msg_namelen;
        item->msg_controllen = message.msg_controllen;
        item->msg_flags = message.msg_flags;
        item->msg_datalen = (size_t)length;
        ++received;
    }
    return received;
}
DARWIN_SHIM(recvmsg_x)

static void patch_outbound_udp_cmsg(struct msghdr *message, const struct sockaddr_storage *relay) {
    for (struct cmsghdr *c = CMSG_FIRSTHDR(message); c != nullptr; c = CMSG_NXTHDR(message, c)) {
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

// What stands for descriptors that only this process knows while they are in a message.
typedef struct {
    void *control;
    int *sent;
    size_t count;
} sent_rights;

static void sent_rights_finish(sent_rights *rights, bool delivered) {
    int saved = errno;
    for (size_t i = 0; i < rights->count; ++i) {
        darwin_vfd_sent(rights->sent[i], delivered);
    }
    free(rights->sent);
    free(rights->control);
    errno = saved;
}

static bool send_rights(struct msghdr *message, sent_rights *rights) {
    bool virtual = false;
    size_t capacity = 0;
    for (const struct cmsghdr *c = CMSG_FIRSTHDR(message); c != nullptr; c = CMSG_NXTHDR(message, c)) {
        size_t count = ipc_control_fds(message, c);
        capacity += count;
        for (size_t i = 0; i < count; ++i) {
            virtual = virtual || darwin_vfd_is_virtual(((const int *)CMSG_DATA(c))[i]);
        }
    }
    if (!virtual) {
        return true;
    }
    rights->control = malloc(message->msg_controllen);
    rights->sent = malloc(capacity * sizeof(int));
    memcpy(rights->control, message->msg_control, message->msg_controllen);
    message->msg_control = rights->control;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(message); c != nullptr; c = CMSG_NXTHDR(message, c)) {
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

static ssize_t shim_sendmsg(int fd, const struct msghdr *message, int flags) {
    struct msghdr copy = *message;
    darwin_socket_address target = {};
    bool redirected = false;
    if (message->msg_name != nullptr) {
        int error = address_in(message->msg_name, message->msg_namelen, &target);
        if (error != 0) {
            return shim_fail(error);
        }
        if (!permitted("network-outbound", fd, message->msg_name, message->msg_namelen)) {
            return -1;
        }
        redirected = redirect(fd, &target.storage, &target.length);
        copy.msg_name = &target.storage;
        copy.msg_namelen = target.length;
        if (!darwin_socket_address_enter(&target)) {
            return -1;
        }
    }
    void *control_copy = nullptr;
    if (redirected && message->msg_control != nullptr && message->msg_controllen > 0) {
        control_copy = malloc(message->msg_controllen);
        if (control_copy != nullptr) {
            memcpy(control_copy, message->msg_control, message->msg_controllen);
            copy.msg_control = control_copy;
            patch_outbound_udp_cmsg(&copy, &target.storage);
        }
    }
    sent_rights rights = {};
    ssize_t count = -1;
    if (message->msg_control == nullptr || send_rights(&copy, &rights)) {
        count = sendmsg(fd, &copy, flags);
    }
    int saved = errno;
    if (message->msg_name != nullptr) {
        if (count >= 0) {
            multicast_sent(fd, &target);
        }
        darwin_socket_address_leave(&target);
    }
    sent_rights_finish(&rights, count >= 0);
    free(control_copy);
    errno = saved;
    return count;
}
DARWIN_SHIM(sendmsg)

static ssize_t shim_sendto(int fd, const void *buffer, size_t size, int flags, const struct sockaddr *address,
                           socklen_t length) {
    if (address == nullptr) {
        return sendto(fd, buffer, size, flags, address, length);
    }
    darwin_socket_address target;
    int error = address_in(address, length, &target);
    if (error != 0) {
        return shim_fail(error);
    }
    if (!permitted("network-outbound", fd, address, length)) {
        return -1;
    }
    redirect(fd, &target.storage, &target.length);
    if (!darwin_socket_address_enter(&target)) {
        return -1;
    }
    ssize_t count = sendto(fd, buffer, size, flags, (const struct sockaddr *)&target.storage, target.length);
    if (count >= 0) {
        multicast_sent(fd, &target);
    }
    darwin_socket_address_leave(&target);
    return count;
}
DARWIN_SHIM(sendto)

static ssize_t shim_recvfrom(int fd, void *buffer, size_t size, int flags, struct sockaddr *address,
                             socklen_t *length) {
    struct iovec vector = {buffer, size};
    struct msghdr message = {
        .msg_name = address,
        .msg_namelen = address != nullptr && length != nullptr ? *length : 0,
        .msg_iov = &vector,
        .msg_iovlen = 1,
    };
    ssize_t count = shim_recvmsg(fd, &message, flags);
    if (count >= 0 && address != nullptr && length != nullptr) {
        *length = message.msg_namelen;
    }
    return count;
}
DARWIN_SHIM(recvfrom)

static ssize_t shim_recv(int fd, void *buffer, size_t size, int flags) {
    return shim_recvfrom(fd, buffer, size, flags, nullptr, nullptr);
}
DARWIN_SHIM(recv)
