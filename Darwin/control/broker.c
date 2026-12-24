#include "control/backend.h"
#include "control/crash.h"
#include "control/mount.h"
#include "control/server.h"
#include "shared/directory.h"
#include "shared/log.h"
#include "shared/namespace.h"

#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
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
    service_job *job;
    char *name;
    xpc_object_t endpoint;
    xpc_object_t pending;
    bool retry_on_exit;
    broker_peer *next;
};

struct service_job {
    char *key;
    char *label;
    char *version;
    uid_t uid;
    pid_t pid;
    pid_t owner_pid;
    bool published;
    dispatch_source_t process;
    dispatch_source_t owner;
    service_job *next;
};

static void lookup(darwin_services *server, broker_peer *peer);

static void send_reply(broker_peer *peer, xpc_object_t reply) {
    xpc_connection_send_message(peer->connection, reply);
    xpc_release(reply);
}

static void resolve(broker_peer *peer, broker_peer *listener) {
    xpc_object_t reply = xpc_dictionary_create_reply(peer->pending);
    if (listener) {
        xpc_dictionary_set_value(reply, "endpoint", listener->endpoint);
        xpc_dictionary_set_int64(reply, "pid", listener->pid);
        xpc_dictionary_set_uint64(reply, "serial", listener->serial);
    }
    send_reply(peer, reply);
    xpc_release(peer->pending);
    peer->pending = nullptr;
    peer->job = nullptr;
}

static bool member(darwin_services *server, broker_peer *peer) {
    darwin_slot *slot = darwin_member(server->container->registry, peer->pid);
    return slot && slot->unique_id == peer->serial;
}

static void job_free(service_job *job) {
    if (job->process) {
        dispatch_source_cancel(job->process);
        dispatch_release(job->process);
    }
    if (job->owner) {
        dispatch_source_cancel(job->owner);
        dispatch_release(job->owner);
    }
    free(job->key);
    free(job->label);
    free(job->version);
    free(job);
}

static void job_exited(darwin_services *server, service_job *job) {
    service_job **link = &server->jobs;
    while (*link != job) {
        link = &(*link)->next;
    }
    *link = job->next;
    for (broker_peer *peer = server->peers; peer; peer = peer->next) {
        if (peer->job != job) {
            continue;
        }
        peer->job = nullptr;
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
    job_free(job);
}

static const char **job_strings(xpc_object_t request, const char *key) {
    xpc_object_t array = xpc_dictionary_get_array(request, key);
    if (!array) {
        return nullptr;
    }
    size_t count = xpc_array_get_count(array);
    const char **items = calloc(count + 1, sizeof(*items));
    for (size_t i = 0; i < count; ++i) {
        items[i] = xpc_array_get_string(array, i);
        if (!items[i]) {
            free(items);
            return nullptr;
        }
    }
    return items;
}

static service_job *job_start(darwin_services *server, broker_peer *peer, const char *key) {
    darwin_container *container = server->container;
    xpc_object_t request = peer->pending;
    const char *label = xpc_dictionary_get_string(request, "label");
    const char *user = xpc_dictionary_get_string(request, "user");
    const char *version = xpc_dictionary_get_string(request, "version");
    const char **argv = job_strings(request, "argv");
    const char **envp = job_strings(request, "envp");
    swipterm_darwin_spawn_options options = {
        .user = user,
        .path = xpc_dictionary_get_string(request, "path"),
        .argv = argv,
        .envp = envp,
        .working_directory = xpc_dictionary_get_string(request, "WorkingDirectory"),
        .stdio = {-1, -1, -1},
    };
    darwin_cred cred;
    service_job *job = nullptr;
    if (!label || !user || !options.path || !argv || !envp || !darwin_users_login(container, user, &cred)) {
        goto done;
    }
    static const char *const stdio[] = {"StandardInPath", "StandardOutPath", "StandardErrorPath"};
    for (int i = 0; i < 3; ++i) {
        const char *path = xpc_dictionary_get_string(request, stdio[i]);
        if (path && *path) {
            if (i && darwin_namespace_provide(container, path, "", 0, 0644) != 0) {
                goto done;
            }
            options.stdio[i] = darwin_namespace_open(container, path, (i ? O_WRONLY | O_APPEND : O_RDONLY) | O_CLOEXEC);
            if (options.stdio[i] < 0) {
                goto done;
            }
        }
    }
    pid_t pid;
    char *error = nullptr;
    int code = container->backend ? darwin_spawn_service(container, &options, &pid, &error)
                                  : swipterm_darwin_spawn(container, &options, &pid, &error);
    if (code) {
        darwin_log("launchd: %s: %s\n", label, error ? error : strerror(code));
        free(error);
        goto done;
    }
    job = calloc(1, sizeof(*job));
    job->key = strdup(key);
    job->label = strdup(label);
    job->version = version ? strdup(version) : nullptr;
    job->uid = cred.uid;
    job->pid = pid;
    job->next = server->jobs;
    server->jobs = job;
    if (container->backend) {
        if (!strncmp(key, "pid/", 4)) {
            job->owner_pid = peer->pid;
        }
    } else {
        job->process =
            dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, (uintptr_t)pid, DISPATCH_PROC_EXIT, server->queue);
        dispatch_source_set_event_handler(job->process, ^{
            while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
            job_exited(server, job);
        });
        dispatch_activate(job->process);
        if (!strncmp(key, "pid/", 4)) {
            job->owner = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, (uintptr_t)peer->pid, DISPATCH_PROC_EXIT,
                                                server->queue);
            dispatch_source_set_event_handler(job->owner, ^{ kill(pid, SIGKILL); });
            dispatch_activate(job->owner);
        }
    }
done:
    for (int i = 0; i < 3; ++i) {
        if (options.stdio[i] >= 0) {
            close(options.stdio[i]);
        }
    }
    free(argv);
    free(envp);
    return job;
}

static bool matches(broker_peer *listener, broker_peer *peer) {
    const char *name = xpc_dictionary_get_string(peer->pending, "lookup");
    if (!listener->endpoint || strcmp(listener->name, name)) {
        return false;
    }
    if (listener->job) {
        return listener->job == peer->job;
    }
    return !xpc_dictionary_get_bool(peer->pending, "isolated");
}

static void lookup(darwin_services *server, broker_peer *peer) {
    xpc_object_t request = peer->pending;
    const char *key = xpc_dictionary_get_string(request, "key");
    if (key) {
        for (service_job *job = server->jobs; job; job = job->next) {
            if (!strcmp(job->key, key)) {
                peer->job = job;
                break;
            }
        }
    }
    for (broker_peer *listener = server->peers; listener; listener = listener->next) {
        if (matches(listener, peer) && member(server, listener)) {
            resolve(peer, listener);
            return;
        }
    }
    // A reconnect can precede PROC_EXIT. Only retry if the job had already
    // published when the request arrived, never for a failed cold launch.
    peer->retry_on_exit = peer->job && peer->job->published;
    if (!peer->job && key && !xpc_dictionary_get_bool(request, "non_launching")) {
        peer->job = job_start(server, peer, key);
    }
    if (!peer->job) {
        resolve(peer, nullptr);
    }
}

static void publish(darwin_services *server, broker_peer *peer, const char *name, xpc_object_t endpoint) {
    for (service_job *job = server->jobs; job; job = job->next) {
        if (job->pid == peer->pid) {
            peer->job = job;
            job->published = true;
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

static xpc_object_t declaring_job(darwin_services *server, const char *name) {
    if (!server->submitted) {
        return nullptr;
    }
    __block xpc_object_t result = nullptr;
    xpc_dictionary_apply(server->submitted, ^bool(const char *, xpc_object_t plist) {
        xpc_object_t services = xpc_dictionary_get_dictionary(plist, "MachServices");
        if (xpc_dictionary_get_value(services, name)) {
            result = plist;
            return false;
        }
        return true;
    });
    return result;
}

static int submit_job(darwin_services *server, broker_peer *peer, const char *label, xpc_object_t plist) {
    const char *manager = xpc_dictionary_get_string(plist, "_ManagedBy");
    const char *program = xpc_dictionary_get_string(plist, "Program");
    const char *declared = xpc_dictionary_get_string(plist, "Label");
    xpc_object_t services = xpc_dictionary_get_dictionary(plist, "MachServices");
    if (!declared || strcmp(declared, label) || !program || *program != '/' || !services ||
        !xpc_dictionary_get_count(services)) {
        return EINVAL;
    }
    service_job *owner = server->jobs;
    while (owner && owner->pid != peer->pid) {
        owner = owner->next;
    }
    if (!manager || !owner || strcmp(manager, owner->label)) {
        return EPERM;
    }
    if (!server->submitted) {
        server->submitted = xpc_dictionary_create_empty();
    }
    if (xpc_dictionary_get_value(server->submitted, label) ||
        !xpc_dictionary_apply(
            services, ^bool(const char *name, xpc_object_t) { return declaring_job(server, name) == nullptr; })) {
        return EEXIST;
    }
    xpc_dictionary_set_value(server->submitted, label, plist);
    return 0;
}

static void job_request(darwin_services *server, broker_peer *peer, xpc_object_t request, xpc_object_t reply) {
    const char *label = xpc_dictionary_get_string(request, "job_label");
    xpc_object_t plist = xpc_dictionary_get_dictionary(request, "definition");
    if (plist) {
        int error = submit_job(server, peer, label, plist);
        if (error) {
            xpc_dictionary_set_int64(reply, "errno", error);
            return;
        }
    } else {
        plist = server->submitted ? xpc_dictionary_get_dictionary(server->submitted, label) : nullptr;
    }
    if (plist) {
        xpc_dictionary_set_value(reply, "definition", plist);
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
    const char *lookup_name = xpc_dictionary_get_string(request, "lookup");
    if (lookup_name && xpc_dictionary_get_bool(request, "managed") && !xpc_dictionary_get_string(request, "key")) {
        xpc_object_t definition = declaring_job(server, lookup_name);
        if (definition) {
            xpc_object_t reply = xpc_dictionary_create_reply(request);
            xpc_dictionary_set_value(reply, "definition", definition);
            send_reply(peer, reply);
            return;
        }
    }
    if (lookup_name) {
        peer->pending = xpc_retain(request);
        lookup(server, peer);
        return;
    }
    xpc_object_t reply = xpc_dictionary_create_reply(request);
    const char *name = xpc_dictionary_get_string(request, "register");
    const char *label = xpc_dictionary_get_string(request, "version");
    if (xpc_dictionary_get_string(request, "job_label")) {
        job_request(server, peer, request, reply);
    } else if (name) {
        xpc_object_t endpoint = xpc_dictionary_get_value(request, "endpoint");
        bool valid = endpoint && xpc_get_type(endpoint) == XPC_TYPE_ENDPOINT;
        if (valid) {
            publish(server, peer, name, endpoint);
        }
        xpc_dictionary_set_bool(reply, "ok", valid);
    } else if (xpc_dictionary_get_bool(request, "crash")) {
        register_crash_port(peer, reply);
    } else if (label) {
        darwin_cred cred;
        if (darwin_slot_read(slot, pid, &cred)) {
            for (service_job *job = server->jobs; job; job = job->next) {
                if (job->uid == cred.uid && job->version && *job->version && !strcmp(job->label, label)) {
                    xpc_dictionary_set_string(reply, "version", job->version);
                    break;
                }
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

void darwin_broker_process_ended(darwin_services *server, pid_t process) {
    if (!server) {
        return;
    }
    dispatch_async(server->queue, ^{
        if (!server->broker) {
            return;
        }
        service_job *exited = nullptr;
        for (service_job *job = server->jobs; job; job = job->next) {
            if (job->pid == process) {
                exited = job;
            }
            if (job->owner_pid == process) {
                server->container->backend->kill(server->container, job->pid, SIGKILL);
            }
        }
        if (exited) {
            job_exited(server, exited);
        }
    });
}

void darwin_broker_stop(darwin_services *server) {
    if (server->submitted) {
        xpc_release(server->submitted);
        server->submitted = nullptr;
    }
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
    const darwin_backend *backend = server->container->backend;
    while (server->jobs) {
        service_job *job = server->jobs;
        server->jobs = job->next;
        if (backend) {
            backend->kill(server->container, job->pid, SIGKILL);
        } else {
            kill(job->pid, SIGKILL);
            while (waitpid(job->pid, nullptr, 0) < 0 && errno == EINTR) {}
        }
        job_free(job);
    }
}
