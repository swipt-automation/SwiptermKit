#include "darwin_server.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

struct service_job {
    char *key;
    char *label;
    char *version;
    uid_t uid;
    pid_t pid;
    dispatch_source_t process;
    dispatch_source_t owner;
    service_job *next;
};

static void job_free(service_job *job) {
    dispatch_source_cancel(job->process);
    dispatch_release(job->process);
    if (job->owner) {
        dispatch_source_cancel(job->owner);
        dispatch_release(job->owner);
    }
    free(job->key);
    free(job->label);
    free(job->version);
    free(job);
}

void broker_stop(darwin_services *server) {
    while (server->jobs) {
        service_job *job = server->jobs;
        server->jobs = job->next;
        kill(job->pid, SIGKILL);
        while (waitpid(job->pid, nullptr, 0) < 0 && errno == EINTR) {
        }
        job_free(job);
    }
}

static void job_exited(darwin_services *server, service_job *job) {
    while (waitpid(job->pid, nullptr, 0) < 0 && errno == EINTR) {
    }
    for (client *peer = server->clients, *next; peer; peer = next) {
        next = peer->next;
        if (peer->job == job) {
            client_close(peer);
        }
    }
    for (service_job **link = &server->jobs; *link; link = &(*link)->next) {
        if (*link == job) {
            *link = job->next;
            break;
        }
    }
    job_free(job);
}

static service_job *job_start(client *peer, const char *key, ipc_packet *request) {
    darwin_services *server = peer->server;
    darwin_container *container = server->container;
    const char *label = ipc_string(request);
    const char *user = ipc_string(request);
    const char *version = ipc_string(request);
    const char *path = ipc_string(request);
    const char *cwd = ipc_string(request);
    const char *stdio[3];
    for (int i = 0; i < 3; ++i) {
        stdio[i] = ipc_string(request);
    }
    const char **argv = ipc_strings(request, nullptr);
    const char **envp = ipc_strings(request, nullptr);
    swipterm_darwin_spawn_options options = {
        .user = user, .path = path, .argv = argv, .envp = envp, .working_directory = cwd, .stdio = {-1, -1, -1},
    };
    darwin_cred cred;
    service_job *job = nullptr;
    if (request->failed || !darwin_users_login(container, user, &cred)) {
        goto done;
    }
    for (int i = 0; i < 3; ++i) {
        if (*stdio[i]) {
            if (i && darwin_namespace_provide(container, stdio[i], "", 0, 0644) != 0) {
                goto done;
            }
            options.stdio[i] = darwin_namespace_open(container, stdio[i], (i ? O_WRONLY | O_APPEND : O_RDONLY) | O_CLOEXEC);
            if (options.stdio[i] < 0) {
                goto done;
            }
        }
    }
    pid_t pid;
    char *error = nullptr;
    int code = swipterm_darwin_spawn(container, &options, &pid, &error);
    if (code) {
        darwin_log("launchd: %s: %s\n", label, error ? error : strerror(code));
        free(error);
        goto done;
    }
    job = calloc(1, sizeof(*job));
    job->key = strdup(key);
    job->label = strdup(label);
    job->version = strdup(version);
    job->uid = cred.uid;
    job->pid = pid;
    job->next = server->jobs;
    server->jobs = job;
    job->process = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, (uintptr_t)pid, DISPATCH_PROC_EXIT, server->queue);
    dispatch_source_set_event_handler(job->process, ^{
        job_exited(server, job);
    });
    dispatch_activate(job->process);
    if (strncmp(key, "pid/", 4) == 0 && peer->pid > 0) {
        job->owner = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, (uintptr_t)peer->pid, DISPATCH_PROC_EXIT, server->queue);
        dispatch_source_set_event_handler(job->owner, ^{
            kill(pid, SIGKILL);
        });
        dispatch_activate(job->owner);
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

static bool answer(client *peer, ipc_kind kind, const char *value) {
    ipc_packet reply = {.header = {.kind = kind, .size = (uint32_t)strlen(value) + 1}, .data = (uint8_t *)value};
    return ipc_send(peer->fd, &reply);
}

bool broker_receive(client *peer, ipc_packet *packet) {
    darwin_services *server = peer->server;
    const char *name = ipc_string(packet);
    if (!name || peer->name) {
        return false;
    }
    peer->name = strdup(name);
    if (packet->header.kind == IPC_VERSION) {
        darwin_cred cred;
        darwin_slot *slot = darwin_member(server->container->registry, peer->pid);
        if (slot && darwin_slot_read(slot, peer->pid, &cred)) {
            for (service_job *job = server->jobs; job; job = job->next) {
                if (job->uid == cred.uid && *job->version && strcmp(job->label, name) == 0) {
                    answer(peer, IPC_VERSION, job->version);
                    break;
                }
            }
        }
        return false;
    }
    if (packet->header.kind == IPC_REGISTER) {
        const char *endpoint = ipc_string(packet);
        if (!endpoint || !*endpoint) {
            return false;
        }
        for (service_job *job = server->jobs; job; job = job->next) {
            if (job->pid == peer->pid) {
                peer->job = job;
                break;
            }
        }
        if (!answer(peer, IPC_REGISTER, endpoint)) {
            return false;
        }
        peer->endpoint = strdup(endpoint);
        for (client *pending = server->clients, *next; pending; pending = next) {
            next = pending->next;
            if (!pending->endpoint && pending->job && !strcmp(pending->name, name) &&
                (peer->job ? pending->job == peer->job : strncmp(pending->job->key, "pid/", 4) != 0)) {
                answer(pending, IPC_LOOKUP, endpoint);
                client_close(pending);
            }
        }
        return true;
    }
    if (packet->header.kind != IPC_LOOKUP) {
        return false;
    }
    const char *key = ipc_string(packet);
    if (!key) {
        return false;
    }
    if (*key) {
        for (service_job *job = server->jobs; job; job = job->next) {
            if (!strcmp(job->key, key)) {
                peer->job = job;
                break;
            }
        }
    }
    for (client *listener = server->clients; listener; listener = listener->next) {
        if (listener->endpoint && !strcmp(listener->name, name) &&
            (peer->job ? (listener->job == peer->job || (!listener->job && strncmp(key, "pid/", 4) != 0))
                       : !listener->job)) {
            answer(peer, IPC_LOOKUP, listener->endpoint);
            return false;
        }
    }
    if (!peer->job) {
        if (!*key || packet->header.id != 0) {
            if (!*key) {
                answer(peer, IPC_LOOKUP, "");
            }
            return false;
        }
        peer->job = job_start(peer, key, packet);
        if (!peer->job) {
            answer(peer, IPC_LOOKUP, "");
            return false;
        }
    }
    return true;
}
