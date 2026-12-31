#include "control/backend.h"
#include "control/crash.h"
#include "control/launchd.h"
#include "shared/log.h"

#include <errno.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <string.h>
#include <uuid/uuid.h>

extern kern_return_t bootstrap_register(mach_port_t, const char *, mach_port_t);
extern mach_port_t xpc_endpoint_copy_listener_port_4sim(xpc_endpoint_t);
extern void xpc_dictionary_get_audit_token(xpc_object_t, audit_token_t *);
extern void xpc_dictionary_set_mach_send(xpc_object_t, const char *, mach_port_t);

struct broker_peer {
    xpc_connection_t connection;
    dispatch_source_t crashes;
    pid_t pid;
    pid_t host_pid;
    uint64_t serial;
    service_process *service;
    char *name;
    xpc_object_t endpoint;
    xpc_object_t pending;
    // Whether a job provides what the peer looks for, even if it does not run.
    bool declared;
    bool retry_on_exit;
    broker_peer *next;
};

static void lookup(darwin_services *server, broker_peer *peer);

static void send_reply(broker_peer *peer, xpc_object_t reply) {
    xpc_connection_send_message(peer->connection, reply);
    xpc_release(reply);
}

static void resolve(broker_peer *peer, broker_peer *listener) {
    xpc_object_t reply = xpc_dictionary_create_reply(peer->pending);
    xpc_dictionary_set_bool(reply, "declared", peer->declared);
    if (listener) {
        xpc_dictionary_set_value(reply, "endpoint", listener->endpoint);
        xpc_dictionary_set_int64(reply, "pid", listener->pid);
        xpc_dictionary_set_uint64(reply, "serial", listener->serial);
    }
    send_reply(peer, reply);
    xpc_release(peer->pending);
    peer->pending = nullptr;
    peer->service = nullptr;
}

static bool member(darwin_services *server, broker_peer *peer) {
    darwin_slot *slot = darwin_member(server->container->registry, peer->pid);
    return slot && slot->unique_id == peer->serial;
}

void darwin_broker_service_ended(darwin_services *server, service_process *process) {
    for (broker_peer *peer = server->peers; peer; peer = peer->next) {
        if (peer->service != process) {
            continue;
        }
        peer->service = nullptr;
        if (peer->endpoint) {
            xpc_release(peer->endpoint);
            peer->endpoint = nullptr;
            xpc_connection_cancel(peer->connection);
        } else if (peer->retry_on_exit && member(server, peer)) {
            lookup(server, peer);
        } else {
            resolve(peer, nullptr);
        }
    }
}

static bool matches(broker_peer *listener, broker_peer *peer) {
    const char *name = xpc_dictionary_get_string(peer->pending, "lookup");
    if (!listener->endpoint || strcmp(listener->name, name)) {
        return false;
    }
    if (listener->service) {
        return listener->service == peer->service && !(listener->service->key && listener->service->deadline);
    }
    return !xpc_dictionary_get_bool(peer->pending, "isolated");
}

// A process that images of the peer declare as a service, instead of a job.
static service_process *start_bundled(darwin_services *server, broker_peer *peer, xpc_object_t service,
                                      const char *instance) {
    const char *key = xpc_dictionary_get_string(service, "key");
    const char *label = xpc_dictionary_get_string(service, "label");
    xpc_object_t definition = xpc_dictionary_get_dictionary(service, "definition");
    if (!label || !definition) {
        return nullptr;
    }
    uid_t uid = (uid_t)xpc_dictionary_get_int64(service, "uid");
    launch_domain *domain = launch_domain_find(server, uid);
    return darwin_service_start(server,
                                &(service_options){
                                    .key = key,
                                    .label = label,
                                    .version = xpc_dictionary_get_string(service, "version"),
                                    .instance = instance,
                                    .uid = uid,
                                    .plist = definition,
                                    .environment = domain ? domain->environment : nullptr,
                                    .config = uid == LAUNCH_SYSTEM ? server->system_config : server->user_config,
                                    .limits = server->limits,
                                    .limits_set = server->limits_set,
                                    .owner_pid = strncmp(key, "pid/", 4) ? 0 : peer->pid,
                                    .socket = -1,
                                });
}

static service_process *running(darwin_services *server, const char *key, launch_job *job, const char *instance) {
    for (service_process *process = server->processes; process; process = process->next) {
        if (key ? process->key && !strcmp(process->key, key)
                : process->job == job && !strcmp(process->instance ?: "", instance ?: "")) {
            return process;
        }
    }
    return nullptr;
}

static void lookup(darwin_services *server, broker_peer *peer) {
    xpc_object_t request = peer->pending;
    launch_job *job = darwin_launch_providing(server, (uid_t)xpc_dictionary_get_int64(request, "uid"),
                                              xpc_dictionary_get_bool(request, "bundle") ||
                                                  xpc_dictionary_get_bool(request, "privileged"),
                                              xpc_dictionary_get_string(request, "lookup"));
    xpc_object_t service = job ? nullptr : xpc_dictionary_get_dictionary(request, "service");
    const char *key = service ? xpc_dictionary_get_string(service, "key") : nullptr;
    const uint8_t *uuid = xpc_dictionary_get_uuid(request, "instance");
    uuid_string_t instance;
    if (uuid) {
        uuid_unparse(uuid, instance);
    }
    peer->declared = key || job;
    peer->service = peer->declared ? running(server, key, job, uuid ? instance : nullptr) : nullptr;
    if (key && peer->service && peer->service->deadline) {
        if (xpc_dictionary_get_bool(request, "probe") || xpc_dictionary_get_bool(request, "non_launching")) {
            resolve(peer, nullptr);
        } else {
            peer->retry_on_exit = true;
        }
        return;
    }
    for (broker_peer *listener = server->peers; listener; listener = listener->next) {
        if (matches(listener, peer) && member(server, listener)) {
            resolve(peer, listener);
            return;
        }
    }
    if (xpc_dictionary_get_bool(request, "probe")) {
        resolve(peer, nullptr);
        return;
    }
    // A reconnect can precede the notification of the exit. Only retry if the service had already
    // published when the request arrived, never for a failed cold launch.
    peer->retry_on_exit = peer->service && peer->service->published;
    if (!peer->service && !xpc_dictionary_get_bool(request, "non_launching")) {
        peer->service = key   ? start_bundled(server, peer, service, uuid ? instance : nullptr)
                        : job ? darwin_launch_demand(job, uuid ? instance : nullptr)
                              : nullptr;
    }
    if (!peer->service) {
        resolve(peer, nullptr);
    }
}

static void publish(darwin_services *server, broker_peer *peer, const char *name, xpc_object_t endpoint) {
    for (service_process *process = server->processes; process; process = process->next) {
        if (process->pid == peer->pid) {
            peer->service = process;
            process->published = true;
            break;
        }
    }
    peer->name = strdup(name);
    peer->endpoint = xpc_retain(endpoint);
    for (broker_peer *waiting = server->peers; waiting; waiting = waiting->next) {
        if (waiting->pending && matches(peer, waiting)) {
            resolve(waiting, peer);
        }
    }
}

static void register_crash_port(broker_peer *peer, xpc_object_t reply) {
    mach_port_t port;
    if (!peer->crashes && (peer->crashes = darwin_crash_receiver(peer->host_pid, &port))) {
        xpc_dictionary_set_mach_send(reply, "crash", port);
    }
}

static void receive(darwin_services *server, broker_peer *peer, xpc_object_t request) {
    audit_token_t token;
    xpc_dictionary_get_audit_token(request, &token);
    pid_t host_pid = (pid_t)token.val[5];
    const darwin_backend *backend = server->container->backend;
    pid_t pid = backend ? backend->process_of(server->container, host_pid) : host_pid;
    darwin_slot *slot = darwin_member(server->container->registry, pid);
    if (!slot || peer->pending || peer->name || (peer->serial && slot->unique_id != peer->serial)) {
        xpc_connection_cancel(peer->connection);
        return;
    }
    peer->pid = pid;
    peer->host_pid = host_pid;
    peer->serial = slot->unique_id;
    if (xpc_dictionary_get_string(request, "lookup")) {
        peer->pending = xpc_retain(request);
        lookup(server, peer);
        return;
    }
    xpc_object_t reply = xpc_dictionary_create_reply(request);
    const char *name = xpc_dictionary_get_string(request, "register");
    const char *label = xpc_dictionary_get_string(request, "version");
    darwin_cred cred;
    if (xpc_dictionary_get_string(request, "launchd")) {
        if (darwin_slot_read(slot, pid, &cred) &&
            !darwin_launch_request(server, pid, &cred, peer->connection, request, reply)) {
            xpc_release(reply);
            return;
        }
    } else if (name) {
        xpc_object_t endpoint = xpc_dictionary_get_value(request, "endpoint");
        bool valid = endpoint && xpc_get_type(endpoint) == XPC_TYPE_ENDPOINT;
        if (valid) {
            publish(server, peer, name, endpoint);
        }
        xpc_dictionary_set_bool(reply, "ok", valid);
    } else if (xpc_dictionary_get_bool(request, "crash")) {
        register_crash_port(peer, reply);
    } else if (label && darwin_slot_read(slot, pid, &cred)) {
        for (service_process *process = server->processes; process; process = process->next) {
            if (process->uid == cred.uid && !process->deadline && process->version && *process->version &&
                !strcmp(process->label, label)) {
                xpc_dictionary_set_string(reply, "version", process->version);
                break;
            }
        }
    }
    send_reply(peer, reply);
}

static void disconnect(darwin_services *server, broker_peer *peer) {
    broker_peer **link = &server->peers;
    while (*link != peer) {
        link = &(*link)->next;
    }
    *link = peer->next;
    if (peer->pending) {
        xpc_release(peer->pending);
    }
    if (peer->endpoint) {
        xpc_release(peer->endpoint);
    }
    if (peer->crashes) {
        dispatch_source_cancel(peer->crashes);
        dispatch_release(peer->crashes);
    }
    xpc_release(peer->connection);
    free(peer->name);
    free(peer);
    dispatch_group_leave(server->group);
}

static void accept_peer(darwin_services *server, xpc_connection_t connection) {
    if (!server->broker) {
        xpc_connection_cancel(connection);
        return;
    }
    broker_peer *peer = calloc(1, sizeof(*peer));
    peer->connection = xpc_retain(connection);
    peer->next = server->peers;
    server->peers = peer;
    dispatch_group_enter(server->group);
    xpc_connection_set_target_queue(connection, server->queue);
    xpc_connection_set_event_handler(connection, ^(xpc_object_t event) {
        if (event == XPC_ERROR_CONNECTION_INVALID) {
            disconnect(server, peer);
        } else if (server->broker && xpc_get_type(event) == XPC_TYPE_DICTIONARY) {
            receive(server, peer, event);
        }
    });
    xpc_connection_activate(connection);
}

int darwin_broker_start(darwin_services *server) {
    darwin_container *container = server->container;
    darwin_registry *registry = container->registry;
    if (!container->backend) {
        uuid_t uuid;
        uuid_string_t name;
        uuid_generate_random(uuid);
        uuid_unparse_lower(uuid, name);
        snprintf(registry->broker_name, sizeof(registry->broker_name), "io.swipterm.darwin.%s", name);
    }
    dispatch_group_enter(server->group);
    server->broker = xpc_connection_create(nullptr, server->queue);
    xpc_connection_set_event_handler(server->broker, ^(xpc_object_t event) {
        if (event == XPC_ERROR_CONNECTION_INVALID) {
            dispatch_group_leave(server->group);
        } else if (xpc_get_type(event) == XPC_TYPE_CONNECTION) {
            accept_peer(server, event);
        }
    });
    xpc_connection_activate(server->broker);
    xpc_endpoint_t endpoint = xpc_endpoint_create(server->broker);
    mach_port_t port = xpc_endpoint_copy_listener_port_4sim(endpoint);
    xpc_release(endpoint);
    if (!MACH_PORT_VALID(port)) {
        return EIO;
    }
    if (container->backend) {
        server->broker_port = port;
        return 0;
    }
    kern_return_t result = bootstrap_register(bootstrap_port, registry->broker_name, port);
    mach_port_deallocate(mach_task_self(), port);
    if (result != KERN_SUCCESS) {
        darwin_log("launchd: bootstrap_register: %d\n", result);
        return EIO;
    }
    return 0;
}

void darwin_broker_stop(darwin_services *server) {
    if (MACH_PORT_VALID(server->broker_port)) {
        mach_port_deallocate(mach_task_self(), server->broker_port);
        server->broker_port = MACH_PORT_NULL;
    }
    xpc_connection_cancel(server->broker);
    xpc_release(server->broker);
    server->broker = nullptr;
    for (broker_peer *peer = server->peers; peer; peer = peer->next) {
        xpc_connection_cancel(peer->connection);
    }
    darwin_launchd_stop(server);
}
