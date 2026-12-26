#include "control/launchd.h"
#include "control/mount.h"
#include "shared/container.h"
#include "shared/log.h"
#include "shared/metadata.h"
#include "shared/namespace.h"
#include "shared/socket_address.h"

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
    int fd;
    while ((fd = accept(socket->fd, nullptr, nullptr)) >= 0) {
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

static void socket_add(launch_job *job, const char *name, const char *path, int fd, bool listens) {
    launch_socket *socket = calloc(1, sizeof(*socket));
    socket->job = job;
    socket->name = strdup(name);
    socket->path = path ? strdup(path) : nullptr;
    socket->fd = fd;
    socket->suspended = true;
    socket->next = job->sockets;
    job->sockets = socket;
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    socket->source = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0, job->domain->server->queue);
    if (accepts_connections(job)) {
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

static void set_owner(darwin_container *container, const char *path, const darwin_attr *attr) {
    DARWIN_NODE(node);
    if (darwin_namespace_resolve(container, path, false, &node) && node.exists) {
        darwin_meta_set(node.mount, -1, node.rel, &node.host, attr);
    }
}

static darwin_attr domain_owner(const launch_domain *domain, mode_t mode) {
    darwin_attr attr = {.mode = mode};
    char user[256];
    darwin_cred cred;
    if (domain->uid != LAUNCH_SYSTEM && darwin_users_name(domain->server->container, domain->uid, user, sizeof(user)) &&
        darwin_users_login(domain->server->container, user, &cred)) {
        attr.uid = cred.uid;
        attr.gid = cred.groups[0];
    }
    return attr;
}

static int open_file(launch_job *job, const char *name, xpc_object_t options, const char *path) {
    darwin_container *container = job->domain->server->container;
    char host[PATH_MAX];
    darwin_socket_address address;
    bool listens = passive(options);
    int error = swipterm_darwin_host_path(container, path, true, listens, host)
                    ?: darwin_socket_address_set(container->registry->socket_dir, host, &address);
    if (error) {
        return error;
    }
    int type = socket_type(options);
    int fd = socket(AF_UNIX, type, 0);
    if (fd < 0) {
        return errno;
    }
    if (listens) {
        unlink(host);
    }
    const struct sockaddr *target = (const struct sockaddr *)&address.storage;
    if (!darwin_socket_address_enter(&address)) {
        error = errno;
    } else {
        if ((listens ? bind(fd, target, address.length) : connect(fd, target, address.length)) != 0 ||
            (listens && type != SOCK_DGRAM && listen(fd, SOMAXCONN) != 0)) {
            error = errno;
        }
        darwin_socket_address_leave(&address);
    }
    if (error) {
        close(fd);
        return error;
    }
    if (listens) {
        mode_t mode = xpc_dictionary_get_value(options, "SockPathMode")
                          ? (mode_t)xpc_dictionary_get_int64(options, "SockPathMode") & ALLPERMS
                          : 0755;
        darwin_attr attr = domain_owner(job->domain, S_IFSOCK | mode);
        if (job->domain->uid == LAUNCH_SYSTEM) {
            attr.uid = (uid_t)xpc_dictionary_get_int64(options, "SockPathOwner");
            attr.gid = (gid_t)xpc_dictionary_get_int64(options, "SockPathGroup");
        }
        set_owner(container, path, &attr);
    }
    socket_add(job, name, listens ? path : nullptr, fd, listens);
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
    int error = swipterm_darwin_make_directory(container, path, 0700, false);
    if (error) {
        return error;
    }
    darwin_attr attr = domain_owner(job->domain, S_IFDIR | 0700);
    set_owner(container, path, &attr);
    snprintf(path + length, sizeof(path) - length, "/%s", name);
    error = open_file(job, name, options, path);
    if (!error) {
        xpc_dictionary_set_string(job->domain->environment, key, path);
    }
    return error;
}

static int open_address(launch_job *job, const char *name, xpc_object_t options, const struct addrinfo *address) {
    int fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
    if (fd < 0) {
        return errno;
    }
    bool listens = passive(options);
    int enabled = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
    if (address->ai_family == AF_INET6 && !equals(options, "SockFamily", "IPv4v6")) {
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &enabled, sizeof(enabled));
    }
    if ((listens ? bind(fd, address->ai_addr, address->ai_addrlen)
                 : connect(fd, address->ai_addr, address->ai_addrlen)) != 0 ||
        (listens && address->ai_socktype != SOCK_DGRAM && listen(fd, SOMAXCONN) != 0)) {
        int error = errno;
        close(fd);
        return error;
    }
    socket_add(job, name, nullptr, fd, listens);
    return 0;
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
    int result = 0;
    for (const struct addrinfo *address = addresses; address; address = address->ai_next) {
        int error = open_address(job, name, options, address);
        result = result ?: error;
    }
    freeaddrinfo(addresses);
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
}

void launch_sockets_close(launch_job *job) {
    while (job->sockets) {
        launch_socket *socket = job->sockets;
        job->sockets = socket->next;
        dispatch_source_cancel(socket->source);
        if (socket->suspended) {
            dispatch_resume(socket->source);
        }
        dispatch_release(socket->source);
        if (socket->lost) {
            dispatch_source_cancel(socket->lost);
            dispatch_release(socket->lost);
        }
        char host[PATH_MAX];
        if (socket->path &&
            swipterm_darwin_host_path(job->domain->server->container, socket->path, true, true, host) == 0) {
            unlink(host);
        }
        free(socket->name);
        free(socket->path);
        free(socket);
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
