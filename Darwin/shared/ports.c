#include "shared/ports.h"

#include "shared/allocation.h"
#include "shared/container.h"
#include "shared/descriptors.h"
#include "shared/gate.h"
#include "shared/host_call.h"
#include "shared/lock.h"
#include "shared/random.h"
#include "shared/wait.h"

#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/param.h>
#include <sys/sockio.h>
#include <time.h>
#include <unistd.h>

enum {
    // From <netinet/tcp_fsm.h>, which the iOS SDK lacks.
    XNU_TCPS_LISTEN = 1,
    DOORBELL_READ_TIMEOUT_MS = 1000,
};

static int socket_type(int fd) {
    int type;
    socklen_t size = sizeof(type);
    return HOST_CALL(getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size)) == 0 ? type : 0;
}

static in_port_t *port_of(struct sockaddr *address, socklen_t length) {
    if (length >= sizeof(struct sockaddr_in) && address->sa_family == AF_INET) {
        return &((struct sockaddr_in *)address)->sin_port;
    }
    if (length >= sizeof(struct sockaddr_in6) && address->sa_family == AF_INET6) {
        return &((struct sockaddr_in6 *)address)->sin6_port;
    }
    return nullptr;
}

static bool same_host(const struct sockaddr *left, const struct sockaddr *right) {
    if (left->sa_family != right->sa_family) {
        return false;
    }
    if (left->sa_family == AF_INET) {
        return ((const struct sockaddr_in *)left)->sin_addr.s_addr ==
               ((const struct sockaddr_in *)right)->sin_addr.s_addr;
    }
    const struct sockaddr_in6 *a = (const struct sockaddr_in6 *)left;
    const struct sockaddr_in6 *b = (const struct sockaddr_in6 *)right;
    if (!IN6_ARE_ADDR_EQUAL(&a->sin6_addr, &b->sin6_addr)) {
        return false;
    }
    if (IN6_IS_ADDR_LINKLOCAL(&a->sin6_addr) && a->sin6_scope_id && b->sin6_scope_id) {
        return a->sin6_scope_id == b->sin6_scope_id;
    }
    return true;
}

static bool interface_address(const struct sockaddr *address) {
    int fd = HOST_CALL(socket(AF_INET, SOCK_DGRAM, 0));
    if (fd < 0) {
        return false;
    }
    struct ifconf list = {};
    size_t capacity = 4096;
    // The last entry that fits hides whether there are more.
    for (;; capacity *= 2) {
        list.ifc_len = (int)capacity;
        HOST_CALL((list.ifc_buf = process_reallocf(list.ifc_buf, capacity)) ? 0 : -1);
        if (!list.ifc_buf || HOST_CALL(ioctl(fd, SIOCGIFCONF, &list)) != 0) {
            list.ifc_len = 0;
            break;
        }
        if ((size_t)list.ifc_len + IFNAMSIZ + sizeof(struct sockaddr_storage) < capacity) {
            break;
        }
    }
    HOST_CALL((close)(fd));
    bool found = false;
    for (size_t offset = 0; offset + sizeof(struct ifreq) <= (size_t)list.ifc_len && !found;) {
        struct sockaddr_storage item = {};
        const struct sockaddr *raw = (const void *)(list.ifc_buf + offset + IFNAMSIZ);
        memcpy(&item, raw, MIN(sizeof(item), raw->sa_len));
        offset += MAX(sizeof(struct ifreq), IFNAMSIZ + (size_t)raw->sa_len);
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)&item;
        // XNU keeps the scope in the address.
        if (item.ss_family == AF_INET6 && IN6_IS_ADDR_LINKLOCAL(&in6->sin6_addr)) {
            uint16_t scope = (uint16_t)(in6->sin6_addr.s6_addr[2] << 8 | in6->sin6_addr.s6_addr[3]);
            in6->sin6_scope_id = scope ?: in6->sin6_scope_id;
            in6->sin6_addr.s6_addr[2] = in6->sin6_addr.s6_addr[3] = 0;
        }
        found = same_host((const struct sockaddr *)&item, address);
    }
    HOST_CALL((process_free(list.ifc_buf), 0));
    return found;
}

// Connecting to an unspecified address reaches the loopback one.
bool darwin_port_is_local(const struct sockaddr *address) {
    struct sockaddr_in mapped = {.sin_len = sizeof(mapped), .sin_family = AF_INET};
    if (address->sa_family == AF_INET6) {
        const struct in6_addr *host = &((const struct sockaddr_in6 *)address)->sin6_addr;
        if (IN6_IS_ADDR_LOOPBACK(host) || IN6_IS_ADDR_UNSPECIFIED(host)) {
            return true;
        }
        if (!IN6_IS_ADDR_V4MAPPED(host)) {
            return interface_address(address);
        }
        memcpy(&mapped.sin_addr, &host->s6_addr[12], sizeof(mapped.sin_addr));
        address = (const struct sockaddr *)&mapped;
    }
    if (address->sa_family != AF_INET) {
        return false;
    }
    in_addr_t host = ntohl(((const struct sockaddr_in *)address)->sin_addr.s_addr);
    return host == INADDR_ANY || host >> IN_CLASSA_NSHIFT == IN_LOOPBACKNET || interface_address(address);
}

bool darwin_port_multicast(const struct sockaddr *address, socklen_t length) {
    if (length >= sizeof(struct sockaddr_in) && address->sa_family == AF_INET) {
        return IN_MULTICAST(ntohl(((const struct sockaddr_in *)address)->sin_addr.s_addr));
    }
    return length >= sizeof(struct sockaddr_in6) && address->sa_family == AF_INET6 &&
           IN6_IS_ADDR_MULTICAST(&((const struct sockaddr_in6 *)address)->sin6_addr);
}

static bool wildcard_address(const struct sockaddr *address) {
    return address->sa_family == AF_INET ? ((const struct sockaddr_in *)address)->sin_addr.s_addr == INADDR_ANY
                                         : IN6_IS_ADDR_UNSPECIFIED(&((const struct sockaddr_in6 *)address)->sin6_addr);
}

uint8_t darwin_port_socket_proto(int fd) {
    int type = socket_type(fd);
    return type == SOCK_STREAM ? DARWIN_PORT_TCP : type == SOCK_DGRAM ? DARWIN_PORT_UDP : 0;
}
DARWIN_ENTRY(darwin_port_socket_proto)

uint16_t darwin_port_guest(const darwin_container *container, uint16_t port, uint8_t proto) {
    const darwin_ports *ports = &container->registry->ports;
    uint16_t guest = ports->guest[port];
    uint8_t mask = proto ?: (DARWIN_PORT_TCP | DARWIN_PORT_UDP);
    if (guest && (ports->listening[port] & mask) && !(ports->listening[guest] & mask)) {
        return port;
    }
    return guest ?: port;
}

void darwin_port_to_guest(const darwin_container *container, struct sockaddr *address, socklen_t length, bool local,
                          uint8_t proto) {
    const darwin_ports *ports = &container->registry->ports;
    in_port_t *port = port_of(address, length);
    if (!port) {
        return;
    }
    uint16_t raw = ntohs(*port);
    uint16_t guest = ports->guest[raw];
    if (!guest) {
        return;
    }
    uint8_t mask = proto ?: (DARWIN_PORT_TCP | DARWIN_PORT_UDP);
    if (local && (ports->listening[raw] & mask) && !(ports->listening[guest] & mask)) {
        return;
    }
    if (local || darwin_port_is_local(address)) {
        *port = htons(guest);
    }
}

void darwin_port_to_device(const darwin_container *container, int fd, struct sockaddr *address, socklen_t length) {
    const darwin_ports *ports = &container->registry->ports;
    in_port_t *port = port_of(address, length);
    if (!port) {
        return;
    }
    uint8_t proto = darwin_port_socket_proto(fd);
    if (proto && (ports->listening[ntohs(*port)] & proto) && darwin_port_is_local(address)) {
        *port = htons(ports->device[ntohs(*port)]);
    }
}

// MARK: - Sockets

static uint16_t unused_port(const darwin_ports *ports) {
    for (;;) {
        struct sockaddr_in6 address = {.sin6_len = sizeof(address), .sin6_family = AF_INET6};
        socklen_t size = sizeof(address);
        int fd = HOST_CALL(socket(AF_INET6, SOCK_STREAM, 0));
        bool found = fd >= 0 && HOST_CALL(bind(fd, (struct sockaddr *)&address, size)) == 0 &&
                     HOST_CALL(getsockname(fd, (struct sockaddr *)&address, &size)) == 0;
        if (fd >= 0) {
            HOST_CALL((close)(fd));
        }
        if (!found) {
            return 0;
        }
        if (!ports->device[ntohs(address.sin6_port)]) {
            return ntohs(address.sin6_port);
        }
    }
}

// Returns a private port for `guest`, or 0 when none is left. Without `reuse`, ports that others had are passed over.
static uint16_t claim_port(darwin_ports *ports, uint16_t guest, bool reuse) {
    const uint32_t count = DARWIN_PRIVATE_PORTS_END - DARWIN_PRIVATE_PORTS;
    uint32_t start;
    getentropy(&start, sizeof(start));
    start %= count;
    for (uint32_t index = 0; index < count; ++index) {
        uint16_t port = (uint16_t)(DARWIN_PRIVATE_PORTS + (start + index) % count);
        if (ports->listening[port] || ports->device[port]) {
            continue;
        }
        uint16_t previous = ports->guest[port];
        if (previous && (!reuse || ports->listening[previous])) {
            continue;
        }
        if (!atomic_compare_exchange_strong(&ports->guest[port], &previous, guest)) {
            continue;
        }
        if (previous) {
            uint16_t expected = port;
            atomic_compare_exchange_strong(&ports->device[previous], &expected, 0);
        }
        return port;
    }
    return 0;
}

int darwin_port_bind(const darwin_container *container, int fd, struct sockaddr *address, socklen_t length,
                     bool *native_udp) {
    darwin_ports *ports = &container->registry->ports;
    in_port_t *port = port_of(address, length);
    int type = port ? socket_type(fd) : 0;
    bool group = darwin_port_multicast(address, length);
    if (type == SOCK_DGRAM) {
        bool multicast =
            group || (native_udp && *native_udp) || (*port == htons(DARWIN_MDNS_PORT) && wildcard_address(address));
        if (multicast) {
            int enabled = 1;
            if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) != 0 ||
                setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &enabled, sizeof(enabled)) != 0) {
                return -1;
            }
        }
        if (multicast || !*port) {
            if (native_udp) {
                *native_udp = true;
            }
            return bind(fd, address, length);
        }
    } else if (type != SOCK_STREAM || group) {
        return bind(fd, address, length);
    }
    uint16_t guest = ntohs(*port) ?: unused_port(ports);
    if (!guest) {
        errno = EADDRNOTAVAIL;
        return -1;
    }
    ports->used = true;
    uint16_t stale = ports->guest[guest];
    if (stale && stale != guest && !ports->listening[stale]) {
        if (atomic_compare_exchange_strong(&ports->guest[guest], &stale, 0)) {
            uint16_t expected = guest;
            atomic_compare_exchange_strong(&ports->device[stale], &expected, 0);
        }
    }
    for (uint32_t attempt = 0; attempt < DARWIN_PRIVATE_PORTS_END - DARWIN_PRIVATE_PORTS; ++attempt) {
        uint16_t device = ports->device[guest];
        bool claimed = !device;
        if (claimed) {
            device = claim_port(ports, guest, false) ?: claim_port(ports, guest, true);
            if (!device) {
                break;
            }
            uint16_t expected = 0;
            if (!atomic_compare_exchange_strong(&ports->device[guest], &expected, device)) {
                ports->guest[device] = 0;
                continue;
            }
        }
        *port = htons(device);
        int status = HOST_CALL(bind(fd, address, length));
        if (status == 0) {
            return 0;
        }
        if (status != -EADDRINUSE || !claimed) {
            errno = -status;
            return -1;
        }
        // Another program of the device has the private port.
        uint16_t expected = device;
        atomic_compare_exchange_strong(&ports->device[guest], &expected, 0);
        ports->guest[device] = 0;
    }
    errno = EADDRINUSE;
    return -1;
}

int darwin_port_listen(const darwin_container *container, int fd, int backlog) {
    struct sockaddr_storage address = {};
    socklen_t size = sizeof(address);
    if (HOST_CALL(getsockname(fd, (struct sockaddr *)&address, &size)) == 0) {
        const in_port_t *port = port_of((struct sockaddr *)&address, size);
        if (port && !*port && darwin_port_bind(container, fd, (struct sockaddr *)&address, size, nullptr) != 0) {
            return -1;
        }
    }
    return listen(fd, backlog);
}

// XNU only updates `so->last_pid` on data/poll paths (soreceive/sopoll), not setsockopt;
// `pid_shutdown_sockets` on host suspend kills sockets still attributed to the host process.
void darwin_port_adopt_socket(int fd) {
    struct sockaddr_storage peer = {};
    socklen_t len = sizeof(peer);
    if (socket_type(fd) == SOCK_STREAM && HOST_CALL(getpeername(fd, (struct sockaddr *)&peer, &len)) == 0 &&
        (peer.ss_family == AF_INET || peer.ss_family == AF_INET6)) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        HOST_CALL((poll)(&pfd, 1, 0));
    }
}

static void copy_bool_opt(int source, int target, int level, int option) {
    int raw = 0;
    socklen_t len = sizeof(raw);
    if (HOST_CALL(getsockopt(source, level, option, &raw, &len)) == 0) {
        int val = raw != 0 ? 1 : 0;
        HOST_CALL(setsockopt(target, level, option, &val, sizeof(val)));
    }
}

static void copy_int_opt(int source, int target, int level, int option) {
    int val = 0;
    socklen_t len = sizeof(val);
    if (HOST_CALL(getsockopt(source, level, option, &val, &len)) == 0) {
        HOST_CALL(setsockopt(target, level, option, &val, sizeof(val)));
    }
}

void darwin_port_sync_options(int source_fd, int target_fd) {
    int flags = HOST_CALL(fcntl(source_fd, F_GETFL));
    if (flags >= 0) {
        HOST_CALL(fcntl(target_fd, F_SETFL, flags & (O_NONBLOCK | O_ASYNC)));
    }
    copy_bool_opt(source_fd, target_fd, SOL_SOCKET, SO_KEEPALIVE);
    copy_bool_opt(source_fd, target_fd, SOL_SOCKET, SO_NOSIGPIPE);
    copy_bool_opt(source_fd, target_fd, SOL_SOCKET, SO_OOBINLINE);
    struct linger linger = {};
    socklen_t linger_len = sizeof(linger);
    if (HOST_CALL(getsockopt(source_fd, SOL_SOCKET, SO_LINGER, &linger, &linger_len)) == 0) {
        HOST_CALL(setsockopt(target_fd, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger)));
    }
    copy_bool_opt(source_fd, target_fd, IPPROTO_TCP, TCP_NODELAY);
    copy_bool_opt(source_fd, target_fd, IPPROTO_TCP, TCP_NOPUSH);
    copy_int_opt(source_fd, target_fd, IPPROTO_TCP, TCP_KEEPALIVE);
    copy_int_opt(source_fd, target_fd, IPPROTO_TCP, TCP_KEEPINTVL);
    copy_int_opt(source_fd, target_fd, IPPROTO_TCP, TCP_KEEPCNT);
    copy_int_opt(source_fd, target_fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT);

    struct sockaddr_storage src_addr = {}, dst_addr = {};
    socklen_t src_len = sizeof(src_addr), dst_len = sizeof(dst_addr);
    if (HOST_CALL(getsockname(source_fd, (struct sockaddr *)&src_addr, &src_len)) == 0 &&
        HOST_CALL(getsockname(target_fd, (struct sockaddr *)&dst_addr, &dst_len)) == 0 &&
        src_addr.ss_family == dst_addr.ss_family) {
        if (dst_addr.ss_family == AF_INET) {
            copy_int_opt(source_fd, target_fd, IPPROTO_IP, IP_TOS);
            copy_int_opt(source_fd, target_fd, IPPROTO_IP, IP_TTL);
        } else if (dst_addr.ss_family == AF_INET6) {
            copy_int_opt(source_fd, target_fd, IPPROTO_IPV6, IPV6_TCLASS);
            copy_int_opt(source_fd, target_fd, IPPROTO_IPV6, IPV6_UNICAST_HOPS);
        }
    }
}

static bool read_doorbell_frame(int fd, darwin_doorbell_frame *frame) {
    uint8_t *cursor = (uint8_t *)frame;
    size_t remaining = sizeof(*frame);
    uint64_t deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + (uint64_t)DOORBELL_READ_TIMEOUT_MS * 1000000ULL;
    while (remaining > 0) {
        ssize_t n = HOST_CALL((read)(fd, cursor, remaining));
        if (n > 0) {
            cursor += n;
            remaining -= (size_t)n;
            continue;
        }
        if (n == 0) {
            return false;
        }
        if (n == -EINTR) {
            continue;
        }
        if (n != -EAGAIN && n != -EWOULDBLOCK) {
            return false;
        }
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (now >= deadline) {
            return false;
        }
        int timeout_ms = (int)((deadline - now + 999999ULL) / 1000000ULL);
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int ready = HOST_CALL((poll)(&pfd, 1, timeout_ms));
        if (ready <= 0) {
            if (ready == -EINTR) {
                continue;
            }
            return false;
        }
    }
    return frame->magic == DARWIN_DOORBELL_MAGIC;
}

int darwin_port_accept(const darwin_container *container, int fd, struct sockaddr_storage *peer, socklen_t *length) {
    for (;;) {
        *peer = (struct sockaddr_storage){};
        *length = sizeof(*peer);
        int connection = wait_accept(fd, (struct sockaddr *)peer, length);
        if (connection < 0) {
            return -1;
        }
        struct sockaddr_storage own = {};
        socklen_t own_size = sizeof(own);
        const in_port_t *own_port = HOST_CALL(getsockname(connection, (struct sockaddr *)&own, &own_size)) == 0
                                        ? port_of((struct sockaddr *)&own, own_size)
                                        : nullptr;
        if (!own_port || !container->registry->ports.guest[ntohs(*own_port)]) {
            return darwin_fd_created(connection);
        }
        const in_port_t *peer_port = port_of((struct sockaddr *)peer, *length);
        if (!peer_port || !darwin_port_is_local((struct sockaddr *)peer)) {
            HOST_CALL((close)(connection));
            continue;
        }
        uint16_t source_port = ntohs(*peer_port);
        if (source_port < DARWIN_DOORBELL_PORTS || source_port >= DARWIN_DOORBELL_PORTS_END) {
            return darwin_fd_created(connection);
        }
        darwin_doorbell_frame frame;
        if (!read_doorbell_frame(connection, &frame)) {
            HOST_CALL((close)(connection));
            continue;
        }
        struct sockaddr_storage claimed_peer = {};
        socklen_t claimed_len = 0;
        int real_fd = darwin_port_claim_handoff(container, frame.token, &claimed_peer, &claimed_len);
        if (real_fd < 0) {
            HOST_CALL((close)(connection));
            continue;
        }
        darwin_port_sync_options(connection, real_fd);
        int replaced = darwin_port_replace_fd(real_fd, connection);
        if (replaced < 0) {
            HOST_CALL((close)(connection));
            errno = -replaced;
            return -1;
        }
        darwin_port_adopt_socket(replaced);
        *peer = (struct sockaddr_storage){};
        *length = sizeof(*peer);
        if (HOST_CALL(getpeername(replaced, (struct sockaddr *)peer, length)) != 0 && claimed_len > 0 &&
            claimed_len <= sizeof(*peer)) {
            memcpy(peer, &claimed_peer, claimed_len);
            *length = claimed_len;
        }
        return darwin_fd_imported(replaced);
    }
}

bool darwin_port_describe(const darwin_container *container, int fd, ipc_listener *listener) {
    const darwin_ports *ports = &container->registry->ports;
    struct sockaddr_storage address = {};
    socklen_t size = sizeof(address);
    if (HOST_CALL(getsockname(fd, (struct sockaddr *)&address, &size)) != 0) {
        return false;
    }
    in_port_t *port = port_of((struct sockaddr *)&address, size);
    uint16_t guest = port ? ports->guest[ntohs(*port)] : 0;
    if (!guest) {
        return false;
    }
    int type = socket_type(fd);
    if (type == SOCK_STREAM) {
        // XNU does not answer SO_ACCEPTCONN.
        struct tcp_connection_info info;
        socklen_t length = sizeof(info);
        if (HOST_CALL(getsockopt(fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &length)) != 0 ||
            info.tcpi_state != XNU_TCPS_LISTEN) {
            return false;
        }
    } else if (type == SOCK_DGRAM) {
        struct sockaddr_storage peer;
        socklen_t length = sizeof(peer);
        if (HOST_CALL(getpeername(fd, (struct sockaddr *)&peer, &length)) == 0) {
            return false;
        }
    } else {
        return false;
    }
    bool v6only = false;
    if (address.ss_family == AF_INET6) {
        int raw = 0;
        socklen_t length = sizeof(raw);
        if (HOST_CALL(getsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &raw, &length)) == 0) {
            v6only = raw != 0;
        }
    }
    *listener = (ipc_listener){
        .udp = type == SOCK_DGRAM,
        .inet6 = address.ss_family == AF_INET6,
        .v6only = v6only,
        .port = guest,
        .scope_id = address.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&address)->sin6_scope_id : 0,
    };
    if (listener->inet6) {
        memcpy(listener->address, &((struct sockaddr_in6 *)&address)->sin6_addr, sizeof(struct in6_addr));
    } else {
        memcpy(listener->address, &((struct sockaddr_in *)&address)->sin_addr, sizeof(struct in_addr));
    }
    return true;
}

// MARK: - UDP Relay Mapping

bool darwin_port_udp_is_private(const darwin_container *container, int fd, uint16_t *device_port_out) {
    if (socket_type(fd) != SOCK_DGRAM) {
        return false;
    }
    struct sockaddr_storage own = {};
    socklen_t size = sizeof(own);
    if (HOST_CALL(getsockname(fd, (struct sockaddr *)&own, &size)) != 0) {
        return false;
    }
    const in_port_t *port = port_of((struct sockaddr *)&own, size);
    if (!port) {
        return false;
    }
    uint16_t device = ntohs(*port);
    if (!container->registry->ports.guest[device]) {
        return false;
    }
    if (device_port_out) {
        *device_port_out = device;
    }
    return true;
}

static bool extract_canonical(const struct sockaddr_storage *addr, socklen_t len, uint8_t *family, uint8_t bytes[16],
                              uint16_t *port, uint32_t *scope) {
    memset(bytes, 0, 16);
    *scope = 0;
    if (len >= sizeof(struct sockaddr_in) && addr->ss_family == AF_INET) {
        const struct sockaddr_in *in = (const struct sockaddr_in *)addr;
        *family = AF_INET;
        memcpy(bytes, &in->sin_addr, 4);
        *port = ntohs(in->sin_port);
        return true;
    }
    if (len >= sizeof(struct sockaddr_in6) && addr->ss_family == AF_INET6) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)addr;
        if (IN6_IS_ADDR_V4MAPPED(&in6->sin6_addr)) {
            *family = AF_INET;
            memcpy(bytes, &in6->sin6_addr.s6_addr[12], 4);
            *port = ntohs(in6->sin6_port);
            return true;
        }
        *family = AF_INET6;
        memcpy(bytes, &in6->sin6_addr, 16);
        *port = ntohs(in6->sin6_port);
        *scope = in6->sin6_scope_id;
        return true;
    }
    return false;
}

static void write_sockaddr(uint8_t target_family, uint8_t src_family, const uint8_t bytes[16], uint16_t port,
                           uint32_t scope, struct sockaddr_storage *out, socklen_t *out_len) {
    *out = (struct sockaddr_storage){};
    if (target_family == AF_INET6) {
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)out;
        in6->sin6_len = sizeof(*in6);
        in6->sin6_family = AF_INET6;
        in6->sin6_port = htons(port);
        if (src_family == AF_INET) {
            in6->sin6_addr.s6_addr[10] = 0xff;
            in6->sin6_addr.s6_addr[11] = 0xff;
            memcpy(&in6->sin6_addr.s6_addr[12], bytes, 4);
        } else {
            memcpy(&in6->sin6_addr, bytes, 16);
            in6->sin6_scope_id = scope;
        }
        *out_len = sizeof(*in6);
    } else {
        struct sockaddr_in *in = (struct sockaddr_in *)out;
        in->sin_len = sizeof(*in);
        in->sin_family = AF_INET;
        in->sin_port = htons(port);
        memcpy(&in->sin_addr, bytes, 4);
        *out_len = sizeof(*in);
    }
}

static bool read_udp_route(const darwin_udp_route *slot, darwin_udp_route *out) {
    for (int tries = 0; tries < 64; ++tries) {
        uint32_t seq = atomic_load_explicit(&slot->sequence, memory_order_acquire);
        if (seq & 1) {
            continue;
        }
        *out = *slot;
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&slot->sequence, memory_order_relaxed) == seq) {
            return out->active != 0;
        }
    }
    return false;
}

static bool addr_matches(uint8_t fam_a, const uint8_t a[16], uint32_t scope_a, uint8_t fam_b, const uint8_t b[16],
                         uint32_t scope_b) {
    if (fam_a != fam_b) {
        return false;
    }
    if (fam_a == AF_INET) {
        return memcmp(a, b, 4) == 0;
    }
    if (memcmp(a, b, 16) != 0) {
        return false;
    }
    if (IN6_IS_ADDR_LINKLOCAL((const struct in6_addr *)a) && scope_a && scope_b) {
        return scope_a == scope_b;
    }
    return true;
}

bool darwin_port_udp_from_relay(const darwin_container *container, uint16_t device_port, struct sockaddr_storage *peer,
                                socklen_t *peer_len, struct sockaddr_storage *local_out, socklen_t *local_len_out) {
    const darwin_ports *ports = &container->registry->ports;
    if (atomic_load_explicit(&ports->udp_route_count, memory_order_acquire) == 0) {
        return false;
    }
    uint8_t fam, bytes[16];
    uint16_t port;
    uint32_t scope;
    if (!extract_canonical(peer, *peer_len, &fam, bytes, &port, &scope)) {
        return false;
    }
    uint8_t orig_family = (uint8_t)peer->ss_family;
    for (size_t i = 0; i < DARWIN_UDP_ROUTE_COUNT; ++i) {
        darwin_udp_route route;
        if (!read_udp_route(&ports->udp_routes[i], &route)) {
            continue;
        }
        if (route.device_port != device_port || route.relay_port != port) {
            continue;
        }
        if (!addr_matches(route.relay_family, route.relay_addr, route.relay_scope, fam, bytes, scope)) {
            continue;
        }
        if (orig_family == AF_INET && route.peer_family == AF_INET6) {
            continue;
        }
        write_sockaddr(orig_family, route.peer_family, route.peer_addr, route.peer_port, route.peer_scope, peer,
                       peer_len);
        if (local_out && local_len_out) {
            if (orig_family != AF_INET || route.local_family == AF_INET) {
                write_sockaddr(orig_family, route.local_family, route.local_addr, route.local_port, route.local_scope,
                               local_out, local_len_out);
            }
        }
        return true;
    }
    return false;
}

bool darwin_port_udp_to_relay(const darwin_container *container, int fd, struct sockaddr_storage *dest,
                              socklen_t *dest_len) {
    const darwin_ports *ports = &container->registry->ports;
    if (atomic_load_explicit(&ports->udp_route_count, memory_order_acquire) == 0) {
        return false;
    }
    uint16_t device_port = 0;
    if (!darwin_port_udp_is_private(container, fd, &device_port)) {
        return false;
    }
    uint8_t fam, bytes[16];
    uint16_t port;
    uint32_t scope;
    if (!extract_canonical(dest, *dest_len, &fam, bytes, &port, &scope)) {
        return false;
    }
    uint8_t orig_family = (uint8_t)dest->ss_family;
    for (size_t i = 0; i < DARWIN_UDP_ROUTE_COUNT; ++i) {
        darwin_udp_route route;
        if (!read_udp_route(&ports->udp_routes[i], &route) || route.active != 1) {
            continue;
        }
        if (route.device_port != device_port || route.peer_port != port) {
            continue;
        }
        if (!addr_matches(route.peer_family, route.peer_addr, route.peer_scope, fam, bytes, scope)) {
            continue;
        }
        if (orig_family == AF_INET && route.relay_family == AF_INET6) {
            continue;
        }
        write_sockaddr(orig_family, route.relay_family, route.relay_addr, route.relay_port, route.relay_scope, dest,
                       dest_len);
        return true;
    }
    return false;
}
