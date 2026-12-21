#include "darwin_server.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct command {
    char *path;
    void *context;
    command *next;
};

static command *command_find(darwin_services *server, const char *path) {
    for (command *entry = server->commands; entry; entry = entry->next) {
        if (strcmp(entry->path, path) == 0) {
            return entry;
        }
    }
    return nullptr;
}

int commands_publish(darwin_services *server) {
    darwin_container *container = server->container;
    ipc_packet paths = {};
    for (command *entry = server->commands; entry; entry = entry->next) {
        ipc_add_string(&paths, entry->path);
    }
    ipc_add_string(&paths, "");
    int error = darwin_file_provide(container->run_lock, "commands", paths.data, paths.header.size, 0600);
    ipc_dispose(&paths);
    if (error) {
        return error;
    }
    atomic_fetch_add_explicit(&container->registry->command_generation, 1, memory_order_release);
    return 0;
}

int swipterm_darwin_register_command(swipterm_darwin_container *handle, const char *path, void *context) {
    darwin_container *container = (darwin_container *)handle;
    darwin_services *server = container->services;
    char guest[DARWIN_PATH_MAX];
    int length = strchr(path, '/') ? snprintf(guest, sizeof(guest), "%s", path)
                                  : snprintf(guest, sizeof(guest), "/usr/local/bin/%s", path);
    if (!*path || length >= (int)sizeof(guest) || *guest != '/') {
        return EINVAL;
    }
    static const char stub[] = "#!/bin/sh\necho \"$0: command provided by the host\" >&2\nexit 126\n";
    int error = darwin_namespace_provide(container, guest, stub, sizeof(stub) - 1, 0755);
    if (error) {
        return error;
    }
    pthread_mutex_lock(&server->command_lock);
    if (command_find(server, guest)) {
        pthread_mutex_unlock(&server->command_lock);
        return EEXIST;
    }
    command *entry = malloc(sizeof(*entry));
    *entry = (command){strdup(guest), context, server->commands};
    server->commands = entry;
    error = commands_publish(server);
    if (error) {
        server->commands = entry->next;
        free(entry->path);
        free(entry);
    }
    pthread_mutex_unlock(&server->command_lock);
    return error;
}

void commands_free(darwin_services *server) {
    while (server->commands) {
        command *entry = server->commands;
        server->commands = entry->next;
        free(entry->path);
        free(entry);
    }
}

struct swipterm_darwin_invocation {
    swipterm_darwin_callbacks callbacks;
    void *context;
    dispatch_queue_t events;
    _Atomic unsigned refs;
    pthread_mutex_t lock;
    pthread_cond_t reply;
    int fd;
    bool finished;
    bool waiting;
    ipc_terminal terminal;
};

void swipterm_darwin_invocation_release(swipterm_darwin_invocation *invocation) {
    if (atomic_fetch_sub(&invocation->refs, 1) != 1) {
        return;
    }
    invocation->callbacks.command_release(invocation->context);
    dispatch_release(invocation->events);
    pthread_cond_destroy(&invocation->reply);
    pthread_mutex_destroy(&invocation->lock);
    free(invocation);
}

void swipterm_darwin_invocation_finish(swipterm_darwin_invocation *invocation, int status) {
    pthread_mutex_lock(&invocation->lock);
    if (!invocation->finished && invocation->fd >= 0) {
        invocation->finished = true;
        ipc_send(invocation->fd, &(ipc_packet){.header = {.kind = IPC_FINISH, .id = (uint8_t)status}});
    }
    pthread_mutex_unlock(&invocation->lock);
}

int swipterm_darwin_invocation_raw_tty(swipterm_darwin_invocation *invocation, unsigned short *columns,
                                       unsigned short *rows) {
    pthread_mutex_lock(&invocation->lock);
    while (invocation->waiting && invocation->fd >= 0) {
        pthread_cond_wait(&invocation->reply, &invocation->lock);
    }
    if (invocation->fd < 0 || invocation->finished ||
        !ipc_send(invocation->fd, &(ipc_packet){.header.kind = IPC_TERMINAL_RAW})) {
        pthread_mutex_unlock(&invocation->lock);
        return -ESRCH;
    }
    invocation->waiting = true;
    while (invocation->waiting && invocation->fd >= 0) {
        pthread_cond_wait(&invocation->reply, &invocation->lock);
    }
    ipc_terminal result = invocation->terminal;
    int error = invocation->fd < 0 ? ESRCH : result.error;
    pthread_mutex_unlock(&invocation->lock);
    if (!error) {
        *columns = result.columns;
        *rows = result.rows;
    }
    return -error;
}

bool command_receive(client *peer, ipc_packet *packet) {
    swipterm_darwin_invocation *invocation = peer->invocation;
    darwin_services *server = peer->server;
    if (!invocation) {
        darwin_slot *slot = darwin_member(server->container->registry, peer->pid);
        swipterm_darwin_callbacks callbacks = server->container->callbacks;
        if (!slot || !slot->proxy || packet->count != 3) {
            return false;
        }
        const char *path = ipc_string(packet);
        const char *directory = ipc_string(packet);
        size_t argc = 0;
        const char **argv = ipc_strings(packet, &argc);
        const char **envp = ipc_strings(packet, nullptr);
        pthread_mutex_lock(&server->command_lock);
        command *entry = packet->failed ? nullptr : command_find(server, path);
        pthread_mutex_unlock(&server->command_lock);
        if (!entry) {
            free(argv);
            free(envp);
            return false;
        }
        invocation = calloc(1, sizeof(*invocation));
        peer->invocation = invocation;
        invocation->refs = 2;
        invocation->fd = peer->fd;
        invocation->callbacks = callbacks;
        invocation->events = dispatch_queue_create("swipterm.darwin.command", DISPATCH_QUEUE_SERIAL);
        pthread_mutex_init(&invocation->lock, nullptr);
        pthread_cond_init(&invocation->reply, nullptr);
        int *fds = packet->fds;
        uint8_t *data = packet->data;
        *packet = (ipc_packet){};
        dispatch_group_async(server->group, invocation->events, ^{
            size_t skip = argc ? 1 : 0;
            invocation->context = callbacks.command_start(entry->context, invocation, argc - skip, argv + skip,
                                                          envp, directory, fds[0], fds[1], fds[2]);
            free(argv);
            free(envp);
            free(data);
            free(fds);
        });
        return true;
    }
    ipc_terminal terminal;
    if (packet->header.size != sizeof(terminal)) {
        return false;
    }
    memcpy(&terminal, packet->data, sizeof(terminal));
    if (packet->header.kind == IPC_TERMINAL_RAW) {
        pthread_mutex_lock(&invocation->lock);
        invocation->terminal = terminal;
        invocation->waiting = false;
        pthread_cond_broadcast(&invocation->reply);
        pthread_mutex_unlock(&invocation->lock);
    } else if (packet->header.kind == IPC_TERMINAL_SIZE) {
        dispatch_group_async(server->group, invocation->events, ^{
            invocation->callbacks.command_resize(invocation->context, terminal.columns, terminal.rows);
        });
    }
    return true;
}

void command_disconnect(client *peer) {
    swipterm_darwin_invocation *invocation = peer->invocation;
    pthread_mutex_lock(&invocation->lock);
    invocation->fd = -1;
    bool abort = !invocation->finished;
    pthread_cond_broadcast(&invocation->reply);
    pthread_mutex_unlock(&invocation->lock);
    dispatch_group_async(peer->server->group, invocation->events, ^{
        if (abort) {
            invocation->callbacks.command_abort(invocation->context);
        }
        swipterm_darwin_invocation_release(invocation);
    });
}
