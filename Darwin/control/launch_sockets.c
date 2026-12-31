#define __APPLE_USE_RFC_3542

#include "control/launchd.h"
#include "shared/container.h"
#include "shared/log.h"
#include "shared/ports.h"
#include "shared/socket_address.h"
#include "shared/volume.h"

#include <dns_sd.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern xpc_object_t xpc_fd_create(int fd);
extern const struct dispatch_source_type_s _dispatch_source_type_sock;

// NOTE_READCLOSED of EVFILT_SOCK.
enum { XNU_NOTE_READCLOSED = 2 };

static bool accepts_connections(const launch_job *job) {
    xpc_object_t inetd = xpc_dictionary_get_dictionary(job->plist, "inetdCompatibility");
    return inetd && !xpc_dictionary_get_bool(inetd, "Wait");
}

// The program serves one connection, and keeps doing so without its job.
static void accept_connections(launch_socket *socket) {
    launch_job *job = socket->job;
    struct sockaddr_storage peer;
    socklen_t length;
    int fd;
    while ((fd = darwin_port_accept(job->domain->server->container, socket->fd, &peer, &length)) >= 0) {
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        // XNU lets the connection inherit this from the listener.
        fcntl(fd, F_SETFL, 0);
        ++job->runs;
        darwin_service_start(job->domain->server, &(service_options){
                                                      .label = job->label,
                                                      .uid = job->domain->uid,
                                                      .plist = job->plist,
                                                      .environment = job->domain->environment,
                                                      .socket = fd,
                                                  });
        close(fd);
    }
}

// iOS shuts the sockets of an app down while it suspends the app. A program that took them over needs the new ones.
static void replace_sockets(launch_job *job) {
    bool taken = false;
    for (const launch_socket *socket = job->sockets; socket; socket = socket->next) {
        taken |= socket->activated;
    }
    launch_sockets_close(job);
    launch_sockets_open(job);
    if (job->process && taken) {
        darwin_service_stop(job->process, launch_job_exit_timeout(job));
    }
    launch_job_settle(job);
}

static void socket_add(launch_job *job, const char *name, const char *path, int fd, bool listens, bool native_udp) {
    launch_socket *socket = calloc(1, sizeof(*socket));
    socket->job = job;
    socket->name = strdup(name);
    socket->path = path ? strdup(path) : nullptr;
    socket->fd = fd;
    socket->suspended = true;
    socket->next = job->sockets;
    job->sockets = socket;
    if (native_udp) {
        socket->listener.udp = true;
        struct sockaddr_storage local;
        socklen_t length = sizeof(local);
        if (getsockname(fd, (struct sockaddr *)&local, &length) == 0) {
            socket->listener.port = ntohs(local.ss_family == AF_INET ? ((struct sockaddr_in *)&local)->sin_port
                                                                     : ((struct sockaddr_in6 *)&local)->sin6_port);
        }
    } else if (listens && !path) {
        socket->network = darwin_port_describe(job->domain->server->container, fd, &socket->listener);
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    socket->source = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0, job->domain->server->queue);
    if (accepts_connections(job)) {
        if (socket->network && !socket->listener.udp) {
            atomic_fetch_add_explicit(&job->domain->server->inetd_count, 1, memory_order_release);
        }
        fcntl(fd, F_SETFL, O_NONBLOCK);
        dispatch_source_set_event_handler(socket->source, ^{ accept_connections(socket); });
    } else {
        dispatch_source_set_event_handler(socket->source, ^{ launch_job_schedule(job, "ipc (socket)"); });
    }
    dispatch_source_set_cancel_handler(socket->source, ^{ close(fd); });
    if (listens) {
        int watched = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        socket->lost = dispatch_source_create(&_dispatch_source_type_sock, (uintptr_t)watched, XNU_NOTE_READCLOSED,
                                              job->domain->server->queue);
        dispatch_source_set_event_handler(socket->lost, ^{ replace_sockets(job); });
        dispatch_source_set_cancel_handler(socket->lost, ^{ close(watched); });
        dispatch_activate(socket->lost);
    }
}

static bool equals(xpc_object_t dictionary, const char *key, const char *value) {
    const char *string = xpc_dictionary_get_string(dictionary, key);
    return string && !strcasecmp(string, value);
}

static bool passive(xpc_object_t options) {
    return !xpc_dictionary_get_value(options, "SockPassive") || xpc_dictionary_get_bool(options, "SockPassive");
}

static int socket_type(xpc_object_t options) {
    return equals(options, "SockType", "dgram") || equals(options, "SockProtocol", "UDP") ? SOCK_DGRAM
           : equals(options, "SockType", "seqpacket")                                     ? SOCK_SEQPACKET
                                                                                          : SOCK_STREAM;
}

static darwin_attr domain_owner(const launch_domain *domain, mode_t mode) {
    darwin_attr attr = {.mode = mode};
    char user[256];
    darwin_cred cred;
    if (domain->uid != LAUNCH_SYSTEM &&
        darwin_users_name(domain->server->container, domain->uid, user, sizeof(user)) == 0 &&
        darwin_users_login(domain->server->container, user, &cred) == 0) {
        attr.uid = cred.uid;
        attr.gid = cred.groups[0];
    }
    return attr;
}

// Returns an error code. `host` is where the host has the socket.
static int socket_attach(const darwin_container *container, int fd, int type, const char *host, bool listens) {
    darwin_socket_address address;
    int error = darwin_socket_address_set(container->registry->socket_dir, host, &address);
    if (error != 0) {
        return error;
    }
    if (!darwin_socket_address_enter(&address)) {
        return errno;
    }
    const struct sockaddr *target = (const struct sockaddr *)&address.storage;
    if ((listens ? bind(fd, target, address.length) : connect(fd, target, address.length)) != 0 ||
        (listens && type != SOCK_DGRAM && listen(fd, SOMAXCONN) != 0)) {
        error = errno;
    }
    darwin_socket_address_leave(&address);
    return error;
}

static int listener_make(const launch_job *job, xpc_object_t options, darwin_node *node, int fd, int type) {
    const darwin_container *container = job->domain->server->container;
    if ((node->mount->options.flags & MNT_RDONLY) != 0) {
        return EROFS;
    }
    mode_t mode = xpc_dictionary_get_value(options, "SockPathMode")
                      ? (mode_t)xpc_dictionary_get_int64(options, "SockPathMode") & ALLPERMS
                      : 0755;
    darwin_attr attr = domain_owner(job->domain, S_IFSOCK | mode);
    if (job->domain->uid == LAUNCH_SYSTEM) {
        attr.uid = (uid_t)xpc_dictionary_get_int64(options, "SockPathOwner");
        attr.gid = (gid_t)xpc_dictionary_get_int64(options, "SockPathGroup");
    }
    const darwin_volume_ops *ops = node->mount->ops;
    if (node->exists && ops->remove(node, false) != 0) {
        return errno;
    }
    return ops->make_socket(node, &attr,
                            ^(const char *host) {
                                errno = socket_attach(container, fd, type, host, true);
                                return errno == 0 ? 0 : -1;
                            }) == 0
               ? 0
               : errno;
}

static int open_file(launch_job *job, const char *name, xpc_object_t options, const char *path) {
    darwin_container *container = job->domain->server->container;
    bool listens = passive(options);
    DARWIN_NODE(node);
    if (!darwin_namespace_resolve(container, path, true, &node)) {
        return errno;
    }
    int type = socket_type(options);
    int fd = socket(AF_UNIX, type, 0);
    if (fd < 0) {
        return errno;
    }
    char host[PATH_MAX];
    int error = listens                                       ? listener_make(job, options, &node, fd, type)
                : !node.exists                                ? ENOENT
                : !S_ISSOCK(node.host.st_mode)                ? ENOTSOCK
                : node.mount->ops->endpoint(&node, host) != 0 ? errno
                                                              : socket_attach(container, fd, type, host, false);
    if (error != 0) {
        close(fd);
        return error;
    }
    socket_add(job, name, listens ? path : nullptr, fd, listens, false);
    return 0;
}

// Provides the path of a socket in a directory that only the user can enter as a variable of the domain.
static int open_secure(launch_job *job, const char *name, xpc_object_t options, const char *key) {
    static const char letters[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    char path[DARWIN_PATH_MAX] = "/private/tmp/com.apple.launchd.";
    size_t length = strlen(path);
    for (int i = 0; i < 10; ++i) {
        path[length++] = letters[arc4random_uniform(sizeof(letters) - 1)];
    }
    darwin_container *container = job->domain->server->container;
    darwin_attr attr = domain_owner(job->domain, S_IFDIR | 0700);
    {
        DARWIN_NODE(node);
        if (!darwin_namespace_resolve(container, path, true, &node) || node.mount->ops->make(&node, &attr) != 0) {
            return errno;
        }
    }
    snprintf(path + length, sizeof(path) - length, "/%s", name);
    int error = open_file(job, name, options, path);
    if (!error) {
        xpc_dictionary_set_string(job->domain->environment, key, path);
    }
    return error;
}

static int multicast_join(int fd, const char *group, const struct addrinfo *address) {
    struct addrinfo hints = {.ai_family = address->ai_family, .ai_socktype = address->ai_socktype};
    struct addrinfo *groups;
    if (getaddrinfo(group, nullptr, &hints, &groups)) {
        return EINVAL;
    }
    int result;
    if (address->ai_family == AF_INET6) {
        const struct sockaddr_in6 *target = (const struct sockaddr_in6 *)groups->ai_addr;
        struct ipv6_mreq request = {.ipv6mr_multiaddr = target->sin6_addr, .ipv6mr_interface = target->sin6_scope_id};
        result = setsockopt(fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, &request, sizeof(request));
    } else {
        struct ip_mreq request = {.imr_multiaddr = ((const struct sockaddr_in *)groups->ai_addr)->sin_addr};
        result = setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &request, sizeof(request));
    }
    int error = result ? errno : 0;
    freeaddrinfo(groups);
    return error;
}

static int open_address(launch_job *job, const char *name, xpc_object_t options, const struct addrinfo *address) {
    int fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
    if (fd < 0) {
        return errno;
    }
    const darwin_container *container = job->domain->server->container;
    struct sockaddr_storage target;
    memcpy(&target, address->ai_addr, address->ai_addrlen);
    struct sockaddr *device = (struct sockaddr *)&target;
    bool listens = passive(options);
    int enabled = 1;
    const char *group =
        address->ai_socktype == SOCK_DGRAM ? xpc_dictionary_get_string(options, "MulticastGroup") : nullptr;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
    if (address->ai_family == AF_INET6 && !equals(options, "SockFamily", "IPv4v6")) {
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &enabled, sizeof(enabled));
    }
    if (address->ai_socktype == SOCK_DGRAM && xpc_dictionary_get_bool(options, "ReceivePacketInfo")) {
        if (address->ai_family == AF_INET6) {
            setsockopt(fd, IPPROTO_IPV6, IPV6_RECVPKTINFO, &enabled, sizeof(enabled));
        } else {
            setsockopt(fd, IPPROTO_IP, IP_RECVPKTINFO, &enabled, sizeof(enabled));
        }
    }
    if (!listens) {
        darwin_port_to_device(container, fd, device, address->ai_addrlen);
    }
    bool native_udp = group != nullptr;
    if ((listens ? darwin_port_bind(container, fd, device, address->ai_addrlen, &native_udp)
                 : connect(fd, device, address->ai_addrlen)) != 0 ||
        (listens && address->ai_socktype != SOCK_DGRAM && listen(fd, SOMAXCONN) != 0)) {
        int error = errno;
        close(fd);
        return error;
    }
    int error = group ? multicast_join(fd, group, address) : 0;
    if (error) {
        close(fd);
        return error;
    }
    socket_add(job, name, nullptr, fd, listens, listens && native_udp);
    return 0;
}

static void DNSSD_API announced(DNSServiceRef, DNSServiceFlags, DNSServiceErrorType error, const char *,
                                const char *type, const char *, void *) {
    if (error) {
        darwin_log("launchd: Bonjour: %s: %d\n", type, error);
    }
}

static void announce(launch_socket *socket, const char *service) {
    darwin_services *server = socket->job->domain->server;
    char type[128];
    snprintf(type, sizeof(type), "_%s._%s", service, socket->listener.udp ? "udp" : "tcp");
    uint16_t port = htons(socket->announced_port);
    DNSServiceRef reference;
    DNSServiceErrorType error = DNSServiceRegister(&reference, 0, kDNSServiceInterfaceIndexAny, nullptr, type, nullptr,
                                                   nullptr, port, 0, nullptr, announced, nullptr);
    if (error) {
        darwin_log("launchd: %s: Bonjour: %s: %d\n", socket->job->label, type, error);
        return;
    }
    DNSServiceSetDispatchQueue(reference, server->queue);
    socket->services = realloc(socket->services, (socket->service_count + 1) * sizeof(*socket->services));
    socket->services[socket->service_count++] = reference;
}

static void announce_port(launch_socket *socket, uint16_t port) {
    if (socket->announced_port == port) {
        return;
    }
    for (size_t i = 0; i < socket->service_count; ++i) {
        DNSServiceRefDeallocate(socket->services[i]);
    }
    free(socket->services);
    socket->services = nullptr;
    socket->service_count = 0;
    socket->announced_port = port;
    if (!port) {
        return;
    }
    xpc_object_t names = socket->bonjour;
    if (xpc_get_type(names) == XPC_TYPE_STRING) {
        announce(socket, xpc_string_get_string_ptr(names));
    } else if (xpc_get_type(names) == XPC_TYPE_ARRAY) {
        for (size_t i = 0; i < xpc_array_get_count(names); ++i) {
            const char *name = xpc_array_get_string(names, i);
            if (name) {
                announce(socket, name);
            }
        }
    }
}

void swipterm_darwin_set_bindings(darwin_container *container, const swipterm_darwin_binding *bindings, size_t count) {
    darwin_services *server = container->services;
    dispatch_sync(server->queue, ^{
        for (const launch_domain *domain = server->domains; domain; domain = domain->next) {
            for (const launch_job *job = domain->jobs; job; job = job->next) {
                for (launch_socket *socket = job->sockets; socket; socket = socket->next) {
                    if (!socket->network || !socket->bonjour) {
                        continue;
                    }
                    uint16_t port = 0;
                    for (size_t i = 0; i < count; ++i) {
                        if (bindings[i].udp == socket->listener.udp &&
                            bindings[i].guest_port == socket->listener.port) {
                            port = bindings[i].host_port;
                            break;
                        }
                    }
                    announce_port(socket, port);
                }
            }
        }
    });
}

static int open_network(launch_job *job, const char *name, xpc_object_t options) {
    char number[16];
    const char *service = xpc_dictionary_get_string(options, "SockServiceName");
    if (!service && xpc_dictionary_get_value(options, "SockServiceName")) {
        snprintf(number, sizeof(number), "%lld", xpc_dictionary_get_int64(options, "SockServiceName"));
        service = number;
    }
    struct addrinfo hints = {
        .ai_flags = passive(options) ? AI_PASSIVE : 0,
        .ai_family = equals(options, "SockFamily", "IPv4")                                              ? AF_INET
                     : equals(options, "SockFamily", "IPv6") || equals(options, "SockFamily", "IPv4v6") ? AF_INET6
                                                                                                        : AF_UNSPEC,
        .ai_socktype = socket_type(options),
    };
    struct addrinfo *addresses;
    if (!service || getaddrinfo(xpc_dictionary_get_string(options, "SockNodeName"), service, &hints, &addresses)) {
        return EINVAL;
    }
    const launch_socket *previous = job->sockets;
    int result = 0;
    for (const struct addrinfo *address = addresses; address; address = address->ai_next) {
        int error = open_address(job, name, options, address);
        result = result ?: error;
    }
    freeaddrinfo(addresses);
    xpc_object_t names = xpc_dictionary_get_value(options, "Bonjour");
    // The sockets of both address families are one service.
    if (names && job->sockets != previous && passive(options)) {
        launch_socket *socket = job->sockets;
        if (xpc_get_type(names) == XPC_TYPE_BOOL) {
            if (xpc_bool_get_value(names)) {
                socket->bonjour = xpc_string_create(service);
            }
        } else {
            socket->bonjour = xpc_retain(names);
        }
        if (socket->bonjour && !socket->network) {
            announce_port(socket, socket->listener.port);
        }
    }
    return result;
}

static void open_socket(launch_job *job, const char *name, xpc_object_t options) {
    if (xpc_get_type(options) != XPC_TYPE_DICTIONARY) {
        return;
    }
    const char *key = xpc_dictionary_get_string(options, "SecureSocketWithKey");
    const char *path = xpc_dictionary_get_string(options, "SockPathName");
    int error = key    ? open_secure(job, name, options, key)
                : path ? open_file(job, name, options, path)
                       : open_network(job, name, options);
    if (error) {
        darwin_log("launchd: %s: socket %s: %s\n", job->label, name, strerror(error));
    }
}

static bool on_network(const launch_job *job) {
    for (const launch_socket *socket = job->sockets; socket; socket = socket->next) {
        if (socket->network) {
            return true;
        }
    }
    return false;
}

void launch_sockets_open(launch_job *job) {
    xpc_object_t sockets = xpc_dictionary_get_dictionary(job->plist, "Sockets");
    if (!sockets) {
        return;
    }
    xpc_dictionary_apply(sockets, ^bool(const char *name, xpc_object_t options) {
        if (xpc_get_type(options) == XPC_TYPE_ARRAY) {
            for (size_t i = 0; i < xpc_array_get_count(options); ++i) {
                open_socket(job, name, xpc_array_get_value(options, i));
            }
        } else {
            open_socket(job, name, options);
        }
        return true;
    });
    if (on_network(job)) {
        darwin_listeners_changed(job->domain->server);
    }
}

void launch_sockets_close(launch_job *job) {
    bool network = on_network(job);
    while (job->sockets) {
        launch_socket *socket = job->sockets;
        job->sockets = socket->next;
        if (socket->network && !socket->listener.udp && accepts_connections(job)) {
            atomic_fetch_sub_explicit(&job->domain->server->inetd_count, 1, memory_order_release);
        }
        dispatch_source_cancel(socket->source);
        if (socket->suspended) {
            dispatch_resume(socket->source);
        }
        dispatch_release(socket->source);
        if (socket->lost) {
            dispatch_source_cancel(socket->lost);
            dispatch_release(socket->lost);
        }
        if (socket->bonjour) {
            announce_port(socket, 0);
            xpc_release(socket->bonjour);
        }
        if (socket->path) {
            DARWIN_NODE(node);
            if (darwin_namespace_resolve(job->domain->server->container, socket->path, true, &node) && node.exists) {
                node.mount->ops->remove(&node, false);
            }
        }
        free(socket->name);
        free(socket->path);
        free(socket);
    }
    if (network) {
        darwin_listeners_changed(job->domain->server);
    }
}

void launch_sockets_resume(launch_job *job) {
    for (launch_socket *socket = job->sockets; socket; socket = socket->next) {
        if (socket->suspended) {
            socket->suspended = false;
            dispatch_resume(socket->source);
        }
    }
}

void launch_sockets_suspend(launch_job *job) {
    for (launch_socket *socket = job->sockets; socket; socket = socket->next) {
        if (!socket->suspended) {
            socket->suspended = true;
            dispatch_suspend(socket->source);
        }
    }
}

static int append_descriptor(xpc_object_t descriptors, const launch_socket *socket) {
    xpc_object_t descriptor = xpc_fd_create(socket->fd);
    if (!descriptor) {
        return errno;
    }
    xpc_array_append_value(descriptors, descriptor);
    xpc_release(descriptor);
    return 0;
}

int launch_sockets_activate(launch_job *job, const char *name, xpc_object_t descriptors) {
    int error = ENOENT;
    for (launch_socket *socket = job->sockets; socket; socket = socket->next) {
        if (strcmp(socket->name, name)) {
            continue;
        }
        if (socket->activated) {
            return EALREADY;
        }
        error = append_descriptor(descriptors, socket);
        if (error) {
            return error;
        }
    }
    for (launch_socket *socket = job->sockets; socket; socket = socket->next) {
        socket->activated |= !strcmp(socket->name, name);
    }
    return error;
}

int launch_sockets_activate_all(launch_job *job, xpc_object_t sockets) {
    for (launch_socket *socket = job->sockets; socket; socket = socket->next) {
        xpc_object_t descriptors = xpc_dictionary_get_array(sockets, socket->name);
        if (!descriptors) {
            descriptors = xpc_array_create_empty();
            xpc_dictionary_set_value(sockets, socket->name, descriptors);
            xpc_release(descriptors);
        }
        int error = append_descriptor(descriptors, socket);
        if (error) {
            return error;
        }
    }
    for (launch_socket *socket = job->sockets; socket; socket = socket->next) {
        socket->activated = true;
    }
    return 0;
}

static int listener_match_score(const ipc_listener *listener, const struct sockaddr_storage *local, socklen_t len) {
    if (listener->udp) {
        return 0;
    }
    if (local->ss_family == AF_INET && len >= sizeof(struct sockaddr_in)) {
        const struct in_addr *addr = &((const struct sockaddr_in *)local)->sin_addr;
        if (!listener->inet6) {
            uint32_t bound;
            memcpy(&bound, listener->address, sizeof(bound));
            if (bound == addr->s_addr) {
                return 2;
            }
            return bound == INADDR_ANY ? 1 : 0;
        }
        if (!listener->v6only) {
            struct in6_addr bound;
            memcpy(&bound, listener->address, sizeof(bound));
            return IN6_IS_ADDR_UNSPECIFIED(&bound) ? 1 : 0;
        }
        return 0;
    }
    if (local->ss_family == AF_INET6 && len >= sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)local;
        if (IN6_IS_ADDR_V4MAPPED(&in6->sin6_addr)) {
            if (listener->inet6 && !listener->v6only) {
                struct in6_addr bound;
                memcpy(&bound, listener->address, sizeof(bound));
                return IN6_IS_ADDR_UNSPECIFIED(&bound) ? 1 : 0;
            }
            if (!listener->inet6) {
                uint32_t bound, target;
                memcpy(&bound, listener->address, sizeof(bound));
                memcpy(&target, &in6->sin6_addr.s6_addr[12], sizeof(target));
                if (bound == target) {
                    return 2;
                }
                return bound == INADDR_ANY ? 1 : 0;
            }
            return 0;
        }
        if (!listener->inet6) {
            return 0;
        }
        struct in6_addr bound;
        memcpy(&bound, listener->address, sizeof(bound));
        if (IN6_ARE_ADDR_EQUAL(&bound, &in6->sin6_addr)) {
            if (!IN6_IS_ADDR_LINKLOCAL(&bound) || !listener->scope_id || !in6->sin6_scope_id ||
                listener->scope_id == in6->sin6_scope_id) {
                return 2;
            }
            return 0;
        }
        return IN6_IS_ADDR_UNSPECIFIED(&bound) ? 1 : 0;
    }
    return 0;
}

bool launch_sockets_handoff_inetd(darwin_services *server, uint16_t device_port, int real_fd,
                                  const struct sockaddr_storage *local, socklen_t local_len) {
    if (atomic_load_explicit(&server->inetd_count, memory_order_acquire) == 0) {
        return false;
    }
    __block bool handled = false;
    dispatch_sync(server->queue, ^{
        const darwin_ports *ports = &server->container->registry->ports;
        launch_socket *best = nullptr;
        int best_score = 0;
        for (launch_domain *domain = server->domains; domain; domain = domain->next) {
            for (launch_job *job = domain->jobs; job; job = job->next) {
                if (!accepts_connections(job)) {
                    continue;
                }
                for (launch_socket *socket = job->sockets; socket; socket = socket->next) {
                    if (!socket->network || socket->suspended || ports->device[socket->listener.port] != device_port) {
                        continue;
                    }
                    int score = listener_match_score(&socket->listener, local, local_len);
                    if (score > best_score) {
                        best_score = score;
                        best = socket;
                    }
                }
            }
        }
        if (!best) {
            return;
        }
        uint16_t guest_port = best->listener.port;
        for (const client *peer = server->clients; peer; peer = peer->next) {
            for (size_t i = 0; i < peer->listener_count; ++i) {
                if (peer->listeners[i].port == guest_port &&
                    listener_match_score(&peer->listeners[i], local, local_len) > best_score) {
                    return;
                }
            }
        }
        for (const launch_domain *domain = server->domains; domain; domain = domain->next) {
            for (const launch_job *job = domain->jobs; job; job = job->next) {
                if (accepts_connections(job)) {
                    continue;
                }
                for (const launch_socket *socket = job->sockets; socket; socket = socket->next) {
                    if (socket->network && socket->listener.port == guest_port &&
                        listener_match_score(&socket->listener, local, local_len) > best_score) {
                        return;
                    }
                }
            }
        }
        fcntl(real_fd, F_SETFD, FD_CLOEXEC);
        darwin_port_sync_options(best->fd, real_fd);
        fcntl(real_fd, F_SETFL, 0);
        launch_job *job = best->job;
        ++job->runs;
        darwin_service_start(server, &(service_options){
                                         .label = job->label,
                                         .uid = job->domain->uid,
                                         .plist = job->plist,
                                         .environment = job->domain->environment,
                                         .socket = real_fd,
                                     });
        close(real_fd);
        handled = true;
    });
    return handled;
}
