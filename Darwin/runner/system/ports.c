#include "runner/system/ports.h"

#include "runner/filesystem/descriptors.h"
#include "runner/runtime.h"
#include "shared/ipc.h"

#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
    // Below the ports that XNU hands out itself.
    PRIVATE_PORTS = 40000,
    PRIVATE_PORTS_END = 49152,
    // From <netinet/tcp_fsm.h>, which the iOS SDK lacks.
    XNU_TCPS_LISTEN = 1,
};

static _Atomic bool tracked[DARWIN_MAX_FILES];
static int connection = -1;

static darwin_ports *ports(void) {
    return &darwin_runtime.registry->ports;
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
    return IN6_ARE_ADDR_EQUAL(&((const struct sockaddr_in6 *)left)->sin6_addr,
                              &((const struct sockaddr_in6 *)right)->sin6_addr);
}

static bool interface_address(const struct sockaddr *address) {
    struct ifaddrs *interfaces;
    if (getifaddrs(&interfaces) != 0) {
        return false;
    }
    bool found = false;
    for (const struct ifaddrs *item = interfaces; item && !found; item = item->ifa_next) {
        found = item->ifa_addr && same_host(item->ifa_addr, address);
    }
    freeifaddrs(interfaces);
    return found;
}

// Connecting to an unspecified address reaches the loopback one.
static bool local_address(const struct sockaddr *address) {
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
    in_addr_t host = ntohl(((const struct sockaddr_in *)address)->sin_addr.s_addr);
    return host == INADDR_ANY || host >> IN_CLASSA_NSHIFT == IN_LOOPBACKNET || interface_address(address);
}

static bool multicast_address(const struct sockaddr *address) {
    return address->sa_family == AF_INET ? IN_MULTICAST(ntohl(((const struct sockaddr_in *)address)->sin_addr.s_addr))
                                         : IN6_IS_ADDR_MULTICAST(&((const struct sockaddr_in6 *)address)->sin6_addr);
}

uint16_t darwin_port_guest(uint16_t port) {
    return ports()->guest[port] ?: port;
}

void darwin_port_to_guest(struct sockaddr *address, socklen_t length, bool local) {
    in_port_t *port = port_of(address, length);
    uint16_t guest = port ? ports()->guest[ntohs(*port)] : 0;
    if (guest && (local || local_address(address))) {
        *port = htons(guest);
    }
}

void darwin_port_to_device(struct sockaddr *address, socklen_t length) {
    in_port_t *port = port_of(address, length);
    if (port && ports()->listening[ntohs(*port)] && local_address(address)) {
        *port = htons(ports()->device[ntohs(*port)]);
    }
}

// MARK: - Sockets

// A TCP socket that is limited to the loopback interface accepts no connections from others.
static void set_scope(int fd, sa_family_t family, unsigned interface) {
    if (family == AF_INET) {
        setsockopt(fd, IPPROTO_IP, IP_BOUND_IF, &interface, sizeof(interface));
    } else {
        setsockopt(fd, IPPROTO_IPV6, IPV6_BOUND_IF, &interface, sizeof(interface));
    }
}

static int socket_type(int fd) {
    int type;
    socklen_t size = sizeof(type);
    return getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) == 0 ? type : 0;
}

static uint16_t unused_port(void) {
    for (;;) {
        struct sockaddr_in6 address = {.sin6_len = sizeof(address), .sin6_family = AF_INET6};
        socklen_t size = sizeof(address);
        int fd = socket(AF_INET6, SOCK_STREAM, 0);
        bool found = fd >= 0 && bind(fd, (struct sockaddr *)&address, size) == 0 &&
                     getsockname(fd, (struct sockaddr *)&address, &size) == 0;
        if (fd >= 0) {
            (close)(fd);
        }
        if (!found) {
            return 0;
        }
        if (!ports()->device[ntohs(address.sin6_port)]) {
            return ntohs(address.sin6_port);
        }
    }
}

// Returns a private port for `guest`, or 0 when none is left. Without `reuse`, ports that others had are passed over.
static uint16_t claim_port(uint16_t guest, bool reuse) {
    const uint32_t count = PRIVATE_PORTS_END - PRIVATE_PORTS;
    uint32_t start = arc4random_uniform(count);
    for (uint32_t index = 0; index < count; ++index) {
        uint16_t port = (uint16_t)(PRIVATE_PORTS + (start + index) % count);
        uint16_t previous = ports()->guest[port];
        if (previous && (!reuse || ports()->listening[previous])) {
            continue;
        }
        if (!atomic_compare_exchange_strong(&ports()->guest[port], &previous, guest)) {
            continue;
        }
        if (previous) {
            uint16_t expected = port;
            atomic_compare_exchange_strong(&ports()->device[previous], &expected, 0);
        }
        return port;
    }
    return 0;
}

int darwin_port_bind(int fd, struct sockaddr *address, socklen_t length) {
    in_port_t *port = port_of(address, length);
    int type = port ? socket_type(fd) : 0;
    // XNU picks the port of a UDP socket that only sends, which needs none of its own.
    if ((type != SOCK_STREAM && (type != SOCK_DGRAM || !*port)) || multicast_address(address)) {
        return bind(fd, address, length);
    }
    uint16_t guest = ntohs(*port) ?: unused_port();
    if (!guest) {
        errno = EADDRNOTAVAIL;
        return -1;
    }
    ports()->used = true;
    for (uint32_t attempt = 0; attempt < PRIVATE_PORTS_END - PRIVATE_PORTS; ++attempt) {
        uint16_t device = ports()->device[guest];
        bool claimed = !device;
        if (claimed) {
            device = claim_port(guest, false) ?: claim_port(guest, true);
            if (!device) {
                break;
            }
            uint16_t expected = 0;
            if (!atomic_compare_exchange_strong(&ports()->device[guest], &expected, device)) {
                ports()->guest[device] = 0;
                continue;
            }
        }
        *port = htons(device);
        if (bind(fd, address, length) == 0) {
            if (type == SOCK_STREAM) {
                set_scope(fd, address->sa_family, if_nametoindex("lo0"));
            } else {
                darwin_ports_update();
            }
            return 0;
        }
        if (errno != EADDRINUSE || !claimed) {
            return -1;
        }
        // Another program of the device has the private port.
        uint16_t expected = device;
        atomic_compare_exchange_strong(&ports()->device[guest], &expected, 0);
        ports()->guest[device] = 0;
    }
    errno = EADDRINUSE;
    return -1;
}

int darwin_port_listen(int fd, int backlog) {
    struct sockaddr_storage address = {};
    socklen_t size = sizeof(address);
    in_port_t *port = nullptr;
    if (getsockname(fd, (struct sockaddr *)&address, &size) == 0) {
        port = port_of((struct sockaddr *)&address, size);
    }
    if (port && !*port && darwin_port_bind(fd, (struct sockaddr *)&address, size) != 0) {
        return -1;
    }
    int result = listen(fd, backlog);
    if (result == 0 && port) {
        darwin_ports_update();
    }
    return result;
}

void darwin_port_connect(int fd, struct sockaddr *address, socklen_t length) {
    if (!ports()->used || !port_of(address, length)) {
        return;
    }
    struct sockaddr_storage own;
    socklen_t size = sizeof(own);
    in_port_t *port =
        getsockname(fd, (struct sockaddr *)&own, &size) == 0 ? port_of((struct sockaddr *)&own, size) : nullptr;
    if (port && ports()->guest[ntohs(*port)] && socket_type(fd) == SOCK_STREAM) {
        set_scope(fd, own.ss_family, 0);
    }
    darwin_port_to_device(address, length);
}

// MARK: - Listeners

static bool describe(int fd, ipc_listener *listener) {
    struct sockaddr_storage address = {};
    socklen_t size = sizeof(address);
    if (getsockname(fd, (struct sockaddr *)&address, &size) != 0) {
        return false;
    }
    in_port_t *port = port_of((struct sockaddr *)&address, size);
    uint16_t guest = port ? ports()->guest[ntohs(*port)] : 0;
    if (!guest) {
        return false;
    }
    int type = socket_type(fd);
    if (type == SOCK_STREAM) {
        // XNU does not answer SO_ACCEPTCONN.
        struct tcp_connection_info info;
        socklen_t length = sizeof(info);
        if (getsockopt(fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &length) != 0 ||
            info.tcpi_state != XNU_TCPS_LISTEN) {
            return false;
        }
    } else {
        struct sockaddr_storage peer;
        socklen_t length = sizeof(peer);
        if (getpeername(fd, (struct sockaddr *)&peer, &length) == 0) {
            return false;
        }
    }
    *listener = (ipc_listener){.udp = type == SOCK_DGRAM, .inet6 = address.ss_family == AF_INET6, .port = guest};
    if (listener->inet6) {
        memcpy(listener->address, &((struct sockaddr_in6 *)&address)->sin6_addr, sizeof(struct in6_addr));
    } else {
        memcpy(listener->address, &((struct sockaddr_in *)&address)->sin_addr, sizeof(struct in_addr));
    }
    return true;
}

void darwin_ports_update(void) {
    int saved = errno;
    pthread_mutex_lock(&darwin_locks.ports);
    ipc_packet request = {.header.kind = IPC_LISTENERS};
    darwin_fd_info *files;
    int count = darwin_fd_list(&files);
    memset((void *)tracked, 0, sizeof(tracked));
    for (int index = 0; index < count; ++index) {
        ipc_listener listener;
        if (files[index].type == XNU_PROX_FDTYPE_SOCKET && describe(files[index].fd, &listener)) {
            tracked[files[index].fd] = true;
            ipc_append(&request, &listener, sizeof(listener));
        }
    }
    free(files);
    if (request.header.size != 0 && connection < 0) {
        connection = ipc_socket(&darwin_runtime, "control.sock", false);
    }
    if (connection >= 0) {
        // The host reads what the program may rely on once this returns.
        ipc_packet reply;
        bool replied = ipc_send(connection, &request) && ipc_receive(connection, &reply);
        if (replied) {
            ipc_dispose(&reply);
        }
        if (!replied || request.header.size == 0) {
            (close)(connection);
            connection = -1;
        }
    }
    free(request.data);
    pthread_mutex_unlock(&darwin_locks.ports);
    errno = saved;
}

bool darwin_ports_tracked(int fd) {
    return (unsigned)fd < DARWIN_MAX_FILES && atomic_load_explicit(&tracked[fd], memory_order_relaxed);
}

void darwin_ports_start(void) {
    if (ports()->used) {
        darwin_ports_update();
    }
}

void darwin_ports_forked(void) {
    if (connection >= 0) {
        // It belongs to the parent, whose listeners the host forgets once every copy is closed.
        (close)(connection);
        connection = -1;
        darwin_ports_update();
    }
}

void darwin_ports_reset(void) {
    if (connection >= 0) {
        (close)(connection);
        connection = -1;
    }
    memset((void *)tracked, 0, sizeof(tracked));
}
