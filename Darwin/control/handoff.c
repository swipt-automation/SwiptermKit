#include "control/launchd.h"
#include "control/server.h"
#include "shared/host_call.h"
#include "shared/ipc.h"
#include "shared/ports.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
    HANDOFF_MAX_PENDING = 1024,
    HANDOFF_CONNECT_TIMEOUT_MS = 5000,
    HANDOFF_TTL_SECONDS = 30,
};

typedef struct handoff_entry {
    struct darwin_handoff *owner;
    darwin_services *server;
    uint8_t token[16];
    int real_fd;
    int knock_fd;
    struct sockaddr_storage peer;
    socklen_t peer_len;
    dispatch_source_t watch;
    dispatch_source_t timer;
    _Atomic uint32_t refs;
    bool setup_done;
    bool claimed;
    bool linger_close;
    struct handoff_entry *next;
} handoff_entry;

struct darwin_handoff {
    darwin_services *server;
    pthread_mutex_t lock;
    pthread_mutex_t udp_lock;
    dispatch_queue_t queue;
    handoff_entry *entries;
    size_t count;
    bool closed;
    _Atomic uint32_t next_doorbell_port;
    uint32_t udp_generation[DARWIN_UDP_ROUTE_COUNT];
};

static void close_socket_linger(int fd, bool linger_abort) {
    if (fd < 0) {
        return;
    }
    if (linger_abort) {
        struct linger linger = {.l_onoff = 1, .l_linger = 0};
        setsockopt(fd, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger));
    }
    (close)(fd);
}

static void entry_release(handoff_entry *entry) {
    if (atomic_fetch_sub_explicit(&entry->refs, 1, memory_order_acq_rel) != 1) {
        return;
    }
    darwin_services *server = entry->server;
    if (entry->watch) {
        dispatch_release(entry->watch);
    }
    if (entry->timer) {
        dispatch_release(entry->timer);
    }
    free(entry);
    dispatch_group_leave(server->group);
}

static void entry_expire(handoff_entry *entry) {
    darwin_handoff *handoff = entry->owner;
    pthread_mutex_lock(&handoff->lock);
    if (entry->claimed) {
        pthread_mutex_unlock(&handoff->lock);
        return;
    }
    entry->claimed = true;
    for (handoff_entry **link = &handoff->entries; *link; link = &(*link)->next) {
        if (*link == entry) {
            *link = entry->next;
            --handoff->count;
            break;
        }
    }
    int real_fd = entry->real_fd;
    entry->real_fd = -1;
    entry->linger_close = false;
    dispatch_source_t watch = entry->watch;
    dispatch_source_t timer = entry->timer;
    pthread_mutex_unlock(&handoff->lock);
    if (real_fd >= 0) {
        (close)(real_fd);
    }
    if (timer) {
        dispatch_source_cancel(timer);
    }
    if (watch) {
        dispatch_source_cancel(watch);
    }
}

void darwin_handoff_start(darwin_services *server) {
    darwin_handoff *handoff = calloc(1, sizeof(*handoff));
    handoff->server = server;
    pthread_mutex_init(&handoff->lock, nullptr);
    pthread_mutex_init(&handoff->udp_lock, nullptr);
    handoff->queue = dispatch_queue_create("swipterm.darwin.handoff", DISPATCH_QUEUE_SERIAL);
    handoff->next_doorbell_port = arc4random_uniform(DARWIN_DOORBELL_PORTS_END - DARWIN_DOORBELL_PORTS);
    server->handoff = handoff;
}

void darwin_handoff_shutdown(darwin_services *server) {
    darwin_handoff *handoff = server->handoff;
    if (!handoff) {
        return;
    }
    pthread_mutex_lock(&handoff->lock);
    handoff->closed = true;
    while (handoff->entries) {
        handoff_entry *entry = handoff->entries;
        handoff->entries = entry->next;
        --handoff->count;
        entry->claimed = true;
        entry->linger_close = false;
        int real_fd = entry->real_fd;
        entry->real_fd = -1;
        bool setup = entry->setup_done;
        dispatch_source_t watch = entry->watch;
        dispatch_source_t timer = entry->timer;
        pthread_mutex_unlock(&handoff->lock);
        if (real_fd >= 0) {
            (close)(real_fd);
        }
        if (setup) {
            if (timer) {
                dispatch_source_cancel(timer);
            }
            if (watch) {
                dispatch_source_cancel(watch);
            }
        }
        pthread_mutex_lock(&handoff->lock);
    }
    pthread_mutex_unlock(&handoff->lock);
}

void darwin_handoff_free(darwin_services *server) {
    darwin_handoff *handoff = server->handoff;
    if (!handoff) {
        return;
    }
    dispatch_release(handoff->queue);
    pthread_mutex_destroy(&handoff->udp_lock);
    pthread_mutex_destroy(&handoff->lock);
    free(handoff);
    server->handoff = nullptr;
}

static int claim_entry(darwin_handoff *handoff, const uint8_t token[16], struct sockaddr_storage *peer_out,
                       socklen_t *peer_len_out) {
    pthread_mutex_lock(&handoff->lock);
    handoff_entry *found = nullptr;
    for (handoff_entry **link = &handoff->entries; *link; link = &(*link)->next) {
        if (memcmp((*link)->token, token, sizeof((*link)->token)) == 0) {
            found = *link;
            *link = found->next;
            --handoff->count;
            break;
        }
    }
    if (!found) {
        pthread_mutex_unlock(&handoff->lock);
        errno = ENOENT;
        return -1;
    }
    found->claimed = true;
    found->linger_close = true;
    int real_fd = found->real_fd;
    found->real_fd = -1;
    bool setup = found->setup_done;
    dispatch_source_t watch = found->watch;
    dispatch_source_t timer = found->timer;
    if (peer_out && peer_len_out) {
        *peer_out = found->peer;
        *peer_len_out = found->peer_len;
    }
    pthread_mutex_unlock(&handoff->lock);
    if (setup) {
        if (timer) {
            dispatch_source_cancel(timer);
        }
        if (watch) {
            dispatch_source_cancel(watch);
        }
    }
    return real_fd;
}

int darwin_port_claim_handoff(const darwin_container *container, const uint8_t token[16],
                              struct sockaddr_storage *peer_out, socklen_t *peer_len_out) {
    if (!container || !container->services || !container->services->handoff) {
        return -ENOENT;
    }
    return HOST_CALL(claim_entry(container->services->handoff, token, peer_out, peer_len_out));
}

int darwin_port_replace_fd(int source_fd, int target_fd) {
    int result = HOST_CALL(dup2(source_fd, target_fd));
    HOST_CALL((close)(source_fd));
    return result;
}

bool darwin_handoff_receive(darwin_services *server, int peer_fd, const ipc_packet *packet) {
    if (!server->handoff || packet->header.size != 16) {
        return false;
    }
    struct sockaddr_storage peer = {};
    socklen_t peer_len = 0;
    int real_fd = claim_entry(server->handoff, packet->data, &peer, &peer_len);
    ipc_packet reply = {.header = {.kind = IPC_HANDOFF_CLAIM, .id = real_fd >= 0 ? 0 : (uint64_t)ENOENT}};
    if (real_fd >= 0) {
        if (peer_len > 0) {
            ipc_append(&reply, &peer, peer_len);
        }
        ipc_add_fd(&reply, real_fd);
    }
    bool sent = ipc_send(peer_fd, &reply);
    ipc_dispose(&reply);
    return sent;
}

static int bind_doorbell(darwin_handoff *handoff, const struct sockaddr_storage *target, socklen_t target_len) {
    int fd = socket(target->ss_family, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    fcntl(fd, F_SETFL, O_NONBLOCK);

    const uint32_t span = DARWIN_DOORBELL_PORTS_END - DARWIN_DOORBELL_PORTS;
    struct sockaddr_storage bind_addr = *target;
    for (uint32_t attempt = 0; attempt < span; ++attempt) {
        uint16_t port =
            (uint16_t)(DARWIN_DOORBELL_PORTS +
                       (atomic_fetch_add_explicit(&handoff->next_doorbell_port, 1, memory_order_relaxed) % span));
        if (bind_addr.ss_family == AF_INET) {
            ((struct sockaddr_in *)&bind_addr)->sin_port = htons(port);
        } else {
            ((struct sockaddr_in6 *)&bind_addr)->sin6_port = htons(port);
        }
        if (bind(fd, (const struct sockaddr *)&bind_addr, target_len) == 0) {
            return fd;
        }
        if (errno != EADDRINUSE) {
            int saved = errno;
            (close)(fd);
            errno = saved;
            return -1;
        }
    }
    (close)(fd);
    errno = EADDRINUSE;
    return -1;
}

static int connect_nonblock(int fd, const struct sockaddr *target, socklen_t len) {
    if (connect(fd, target, len) == 0) {
        return 0;
    }
    if (errno != EINPROGRESS) {
        return errno;
    }
    struct pollfd pfd = {.fd = fd, .events = POLLOUT};
    int ready;
    do {
        ready = poll(&pfd, 1, HANDOFF_CONNECT_TIMEOUT_MS);
    } while (ready < 0 && errno == EINTR);
    if (ready <= 0) {
        return ready == 0 ? ETIMEDOUT : errno;
    }
    int error = 0;
    socklen_t error_len = sizeof(error);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &error_len) != 0) {
        return errno;
    }
    return error;
}

static bool write_all(int fd, const void *data, size_t size) {
    const uint8_t *cursor = data;
    while (size > 0) {
        ssize_t n = write(fd, cursor, size);
        if (n > 0) {
            cursor += n;
            size -= (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = {.fd = fd, .events = POLLOUT};
            if (poll(&pfd, 1, HANDOFF_CONNECT_TIMEOUT_MS) > 0) {
                continue;
            }
        }
        return false;
    }
    return true;
}

static bool resolve_doorbell_target(const struct sockaddr_storage *local, uint16_t device_port,
                                    struct sockaddr_storage *target, socklen_t *target_len) {
    *target = (struct sockaddr_storage){};
    if (local->ss_family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&((const struct sockaddr_in6 *)local)->sin6_addr)) {
        struct sockaddr_in *in = (struct sockaddr_in *)target;
        in->sin_len = sizeof(*in);
        in->sin_family = AF_INET;
        in->sin_port = htons(device_port);
        memcpy(&in->sin_addr, &((const struct sockaddr_in6 *)local)->sin6_addr.s6_addr[12], sizeof(in->sin_addr));
        *target_len = sizeof(*in);
    } else if (local->ss_family == AF_INET) {
        *target = *local;
        ((struct sockaddr_in *)target)->sin_port = htons(device_port);
        *target_len = sizeof(struct sockaddr_in);
    } else if (local->ss_family == AF_INET6) {
        *target = *local;
        ((struct sockaddr_in6 *)target)->sin6_port = htons(device_port);
        *target_len = sizeof(struct sockaddr_in6);
    } else {
        return false;
    }

    // Self-dialing a point-to-point (utun) local address on XNU returns ECONNREFUSED (IPv4) or hangs 75s (IPv6
    // link-local).
    struct ifaddrs *interfaces = nullptr;
    if (getifaddrs(&interfaces) != 0) {
        return true;
    }
    bool is_p2p = false;
    struct sockaddr_storage fallback = {};
    socklen_t fallback_len = 0;
    for (const struct ifaddrs *item = interfaces; item; item = item->ifa_next) {
        if (!item->ifa_addr || item->ifa_addr->sa_family != target->ss_family) {
            continue;
        }
        bool match = false;
        if (target->ss_family == AF_INET) {
            match = ((const struct sockaddr_in *)item->ifa_addr)->sin_addr.s_addr ==
                    ((const struct sockaddr_in *)target)->sin_addr.s_addr;
        } else {
            const struct sockaddr_in6 *a = (const struct sockaddr_in6 *)item->ifa_addr;
            const struct sockaddr_in6 *b = (const struct sockaddr_in6 *)target;
            match = IN6_ARE_ADDR_EQUAL(&a->sin6_addr, &b->sin6_addr) &&
                    (!IN6_IS_ADDR_LINKLOCAL(&a->sin6_addr) || !a->sin6_scope_id || !b->sin6_scope_id ||
                     a->sin6_scope_id == b->sin6_scope_id);
        }
        if (match && (item->ifa_flags & IFF_POINTOPOINT)) {
            is_p2p = true;
        }
        if (!fallback_len && (item->ifa_flags & IFF_RUNNING) && !(item->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT))) {
            if (target->ss_family == AF_INET) {
                memcpy(&fallback, item->ifa_addr, sizeof(struct sockaddr_in));
                ((struct sockaddr_in *)&fallback)->sin_port = htons(device_port);
                fallback_len = sizeof(struct sockaddr_in);
            } else if (!IN6_IS_ADDR_LINKLOCAL(&((const struct sockaddr_in6 *)item->ifa_addr)->sin6_addr)) {
                memcpy(&fallback, item->ifa_addr, sizeof(struct sockaddr_in6));
                ((struct sockaddr_in6 *)&fallback)->sin6_port = htons(device_port);
                fallback_len = sizeof(struct sockaddr_in6);
            }
        }
    }
    freeifaddrs(interfaces);
    if (is_p2p) {
        if (fallback_len > 0) {
            *target = fallback;
            *target_len = fallback_len;
        } else if (target->ss_family == AF_INET) {
            struct sockaddr_in *in = (struct sockaddr_in *)target;
            *in = (struct sockaddr_in){
                .sin_len = sizeof(*in),
                .sin_family = AF_INET,
                .sin_port = htons(device_port),
                .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
            };
            *target_len = sizeof(*in);
        } else {
            struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)target;
            *in6 = (struct sockaddr_in6){
                .sin6_len = sizeof(*in6),
                .sin6_family = AF_INET6,
                .sin6_port = htons(device_port),
                .sin6_addr = in6addr_loopback,
            };
            *target_len = sizeof(*in6);
        }
    }
    return true;
}

int swipterm_darwin_handoff_tcp(swipterm_darwin_container *container, uint16_t device_port, int fd) {
    if (!container || !container->services || !container->services->handoff || fd < 0 || device_port == 0) {
        return EINVAL;
    }
    darwin_services *server = container->services;
    darwin_handoff *handoff = server->handoff;

    struct sockaddr_storage local = {};
    socklen_t local_len = sizeof(local);
    if (getsockname(fd, (struct sockaddr *)&local, &local_len) != 0) {
        return errno;
    }
    if (local.ss_family != AF_INET && local.ss_family != AF_INET6) {
        return EAFNOSUPPORT;
    }
    if (launch_sockets_handoff_inetd(server, device_port, fd, &local, local_len)) {
        return 0;
    }

    struct sockaddr_storage target = {};
    socklen_t target_len = 0;
    if (!resolve_doorbell_target(&local, device_port, &target, &target_len)) {
        return EAFNOSUPPORT;
    }

    int knock_fd = bind_doorbell(handoff, &target, target_len);
    if (knock_fd < 0) {
        return errno;
    }

    handoff_entry *entry = calloc(1, sizeof(*entry));
    entry->owner = handoff;
    entry->server = server;
    entry->real_fd = fd;
    entry->knock_fd = knock_fd;
    entry->peer_len = sizeof(entry->peer);
    if (getpeername(fd, (struct sockaddr *)&entry->peer, &entry->peer_len) != 0) {
        entry->peer_len = 0;
    }
    arc4random_buf(entry->token, sizeof(entry->token));

    pthread_mutex_lock(&handoff->lock);
    if (handoff->closed || handoff->count >= HANDOFF_MAX_PENDING) {
        int error = handoff->closed ? ESHUTDOWN : EAGAIN;
        pthread_mutex_unlock(&handoff->lock);
        (close)(knock_fd);
        free(entry);
        return error;
    }
    entry->next = handoff->entries;
    handoff->entries = entry;
    ++handoff->count;
    dispatch_group_enter(server->group);
    pthread_mutex_unlock(&handoff->lock);

    darwin_doorbell_frame frame = {.magic = DARWIN_DOORBELL_MAGIC};
    memcpy(frame.token, entry->token, sizeof(frame.token));
    int error = connect_nonblock(knock_fd, (const struct sockaddr *)&target, target_len);
    if (error == 0 && !write_all(knock_fd, &frame, sizeof(frame))) {
        error = errno ?: EIO;
    }

    pthread_mutex_lock(&handoff->lock);
    if (entry->claimed) {
        bool linger = entry->linger_close;
        pthread_mutex_unlock(&handoff->lock);
        close_socket_linger(knock_fd, linger);
        free(entry);
        dispatch_group_leave(server->group);
        return 0;
    }
    if (error != 0 || handoff->closed) {
        for (handoff_entry **link = &handoff->entries; *link; link = &(*link)->next) {
            if (*link == entry) {
                *link = entry->next;
                --handoff->count;
                break;
            }
        }
        int result = error ?: ESHUTDOWN;
        pthread_mutex_unlock(&handoff->lock);
        (close)(knock_fd);
        free(entry);
        dispatch_group_leave(server->group);
        return result;
    }
    entry->refs = 2;
    entry->watch = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)knock_fd, 0, handoff->queue);
    dispatch_source_set_event_handler(entry->watch, ^{ entry_expire(entry); });
    dispatch_source_set_cancel_handler(entry->watch, ^{
        close_socket_linger(entry->knock_fd, entry->linger_close);
        entry->knock_fd = -1;
        entry_release(entry);
    });
    entry->timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, handoff->queue);
    dispatch_source_set_timer(entry->timer,
                              dispatch_time(DISPATCH_TIME_NOW, HANDOFF_TTL_SECONDS * (int64_t)NSEC_PER_SEC),
                              DISPATCH_TIME_FOREVER, NSEC_PER_SEC);
    dispatch_source_set_event_handler(entry->timer, ^{ entry_expire(entry); });
    dispatch_source_set_cancel_handler(entry->timer, ^{ entry_release(entry); });
    entry->setup_done = true;
    dispatch_activate(entry->watch);
    dispatch_activate(entry->timer);
    pthread_mutex_unlock(&handoff->lock);
    return 0;
}

// MARK: - UDP Relay Mapping

static bool parse_ip(const char *text, uint8_t *family, uint8_t bytes[16], uint32_t *scope) {
    memset(bytes, 0, 16);
    *scope = 0;
    if (!text || !*text) {
        return false;
    }
    struct addrinfo hints = {.ai_flags = AI_NUMERICHOST, .ai_family = AF_UNSPEC};
    struct addrinfo *res = nullptr;
    if (getaddrinfo(text, nullptr, &hints, &res) != 0 || !res) {
        return false;
    }
    bool ok = false;
    if (res->ai_family == AF_INET) {
        *family = AF_INET;
        memcpy(bytes, &((struct sockaddr_in *)res->ai_addr)->sin_addr, 4);
        ok = true;
    } else if (res->ai_family == AF_INET6) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)res->ai_addr;
        if (IN6_IS_ADDR_V4MAPPED(&in6->sin6_addr)) {
            *family = AF_INET;
            memcpy(bytes, &in6->sin6_addr.s6_addr[12], 4);
        } else {
            *family = AF_INET6;
            memcpy(bytes, &in6->sin6_addr, 16);
            *scope = in6->sin6_scope_id;
        }
        ok = true;
    }
    freeaddrinfo(res);
    return ok;
}

static bool relay_matches(const darwin_udp_route *slot, const darwin_udp_route *next) {
    if (slot->active == 0 || slot->device_port != next->device_port || slot->relay_port != next->relay_port ||
        slot->relay_family != next->relay_family) {
        return false;
    }
    if (slot->relay_family == AF_INET) {
        return memcmp(slot->relay_addr, next->relay_addr, 4) == 0;
    }
    if (memcmp(slot->relay_addr, next->relay_addr, 16) != 0) {
        return false;
    }
    if (IN6_IS_ADDR_LINKLOCAL((const struct in6_addr *)slot->relay_addr) && slot->relay_scope && next->relay_scope) {
        return slot->relay_scope == next->relay_scope;
    }
    return true;
}

uint32_t swipterm_darwin_udp_route_add(swipterm_darwin_container *container, uint16_t device_port, uint16_t guest_port,
                                       const char *relay_addr, uint16_t relay_port, const char *peer_addr,
                                       uint16_t peer_port, const char *local_addr, bool avoid_collision) {
    if (!container || !container->registry || !container->services || !container->services->handoff) {
        return 0;
    }
    darwin_udp_route next = {
        .device_port = device_port,
        .relay_port = relay_port,
        .peer_port = peer_port,
        .local_port = guest_port,
        .active = 1,
    };
    if (!parse_ip(relay_addr, &next.relay_family, next.relay_addr, &next.relay_scope) ||
        !parse_ip(peer_addr, &next.peer_family, next.peer_addr, &next.peer_scope)) {
        return 0;
    }
    if (!parse_ip(local_addr, &next.local_family, next.local_addr, &next.local_scope)) {
        next.local_family = next.relay_family;
        memcpy(next.local_addr, next.relay_addr, sizeof(next.local_addr));
        next.local_scope = next.relay_scope;
    }

    darwin_handoff *handoff = container->services->handoff;
    darwin_ports *ports = &container->registry->ports;
    pthread_mutex_lock(&handoff->udp_lock);
    size_t chosen = DARWIN_UDP_ROUTE_COUNT;
    size_t cooldown_slot = DARWIN_UDP_ROUTE_COUNT;
    for (size_t i = 0; i < DARWIN_UDP_ROUTE_COUNT; ++i) {
        const darwin_udp_route *slot = &ports->udp_routes[i];
        if (avoid_collision && relay_matches(slot, &next)) {
            pthread_mutex_unlock(&handoff->udp_lock);
            return 0;
        }
        if (chosen == DARWIN_UDP_ROUTE_COUNT && slot->active == 0) {
            chosen = i;
        } else if (cooldown_slot == DARWIN_UDP_ROUTE_COUNT && slot->active == 2) {
            cooldown_slot = i;
        }
    }
    if (chosen == DARWIN_UDP_ROUTE_COUNT) {
        chosen = cooldown_slot;
    }
    if (chosen == DARWIN_UDP_ROUTE_COUNT) {
        pthread_mutex_unlock(&handoff->udp_lock);
        return 0;
    }
    darwin_udp_route *slot = &ports->udp_routes[chosen];
    bool was_empty = slot->active == 0;
    uint32_t seq = (atomic_load_explicit(&slot->sequence, memory_order_relaxed) + 1) | 1;
    atomic_store_explicit(&slot->sequence, seq, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    slot->device_port = next.device_port;
    slot->relay_port = next.relay_port;
    slot->peer_port = next.peer_port;
    slot->local_port = next.local_port;
    slot->relay_family = next.relay_family;
    slot->peer_family = next.peer_family;
    slot->local_family = next.local_family;
    slot->active = 1;
    slot->relay_scope = next.relay_scope;
    slot->peer_scope = next.peer_scope;
    slot->local_scope = next.local_scope;
    memcpy(slot->relay_addr, next.relay_addr, 16);
    memcpy(slot->peer_addr, next.peer_addr, 16);
    memcpy(slot->local_addr, next.local_addr, 16);
    atomic_store_explicit(&slot->sequence, seq + 1, memory_order_release);
    if (was_empty) {
        atomic_fetch_add_explicit(&ports->udp_route_count, 1, memory_order_release);
    }
    uint32_t gen = ++handoff->udp_generation[chosen];
    if (gen == 0) {
        gen = ++handoff->udp_generation[chosen];
    }
    pthread_mutex_unlock(&handoff->udp_lock);
    return ((gen & 0xFFFFFu) << 12) | ((uint32_t)chosen & 0xFFFu);
}

void swipterm_darwin_udp_route_remove(swipterm_darwin_container *container, uint32_t handle, bool release) {
    if (!container || !container->registry || !container->services || !container->services->handoff || handle == 0) {
        return;
    }
    size_t index = handle & 0xFFFu;
    uint32_t gen = handle >> 12;
    if (index >= DARWIN_UDP_ROUTE_COUNT) {
        return;
    }
    darwin_handoff *handoff = container->services->handoff;
    darwin_ports *ports = &container->registry->ports;
    pthread_mutex_lock(&handoff->udp_lock);
    if ((handoff->udp_generation[index] & 0xFFFFFu) != gen) {
        pthread_mutex_unlock(&handoff->udp_lock);
        return;
    }
    darwin_udp_route *slot = &ports->udp_routes[index];
    uint8_t prev = slot->active;
    uint8_t next_state = release ? 0 : 2;
    if (prev != next_state) {
        uint32_t seq = (atomic_load_explicit(&slot->sequence, memory_order_relaxed) + 1) | 1;
        atomic_store_explicit(&slot->sequence, seq, memory_order_relaxed);
        atomic_thread_fence(memory_order_release);
        slot->active = next_state;
        atomic_store_explicit(&slot->sequence, seq + 1, memory_order_release);
        if (release && prev != 0) {
            atomic_fetch_sub_explicit(&ports->udp_route_count, 1, memory_order_release);
        }
    }
    pthread_mutex_unlock(&handoff->udp_lock);
}
