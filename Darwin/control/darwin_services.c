#include "darwin_server.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

void client_close(client *peer) {
    darwin_services *server = peer->server;
    for (client **link = &server->clients; *link; link = &(*link)->next) {
        if (*link == peer) {
            *link = peer->next;
            break;
        }
    }
    if (peer->invocation) {
        command_disconnect(peer);
    }
    shutdown(peer->fd, SHUT_RDWR);
    dispatch_source_cancel(peer->reader);
}

static void client_open(darwin_services *server, int fd) {
    pid_t pid = ipc_peer(fd);
    if (!darwin_member(server->container->registry, pid)) {
        close(fd);
        return;
    }
    client *peer = calloc(1, sizeof(*peer));
    peer->server = server;
    peer->fd = fd;
    peer->pid = pid;
    peer->next = server->clients;
    server->clients = peer;
    dispatch_group_enter(server->group);
    peer->reader = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0,
                                           dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0));
    dispatch_source_set_event_handler(peer->reader, ^{
        __block ipc_packet packet;
        bool read = ipc_receive(fd, &packet);
        dispatch_sync(server->queue, ^{
            if (dispatch_source_testcancel(peer->reader)) {
                return;
            }
            bool keep = read && (peer->invocation || packet.header.kind == IPC_COMMAND
                                     ? command_receive(peer, &packet)
                                     : broker_receive(peer, &packet));
            if (!keep) {
                client_close(peer);
            }
        });
        if (read) {
            ipc_dispose(&packet);
        }
    });
    dispatch_source_set_cancel_handler(peer->reader, ^{
        close(fd);
        dispatch_release(peer->reader);
        free(peer->name);
        free(peer->endpoint);
        free(peer);
        dispatch_group_leave(server->group);
    });
    dispatch_activate(peer->reader);
}

int darwin_services_start(darwin_container *container) {
    char path[DARWIN_PATH_MAX];
    snprintf(path, sizeof(path), "%s/xpc", container->run_path);
    if (mkdir(path, 0700) != 0) {
        return errno;
    }
    int fd = ipc_socket(container, "control.sock", true);
    if (fd < 0) {
        return errno;
    }
    darwin_services *server = calloc(1, sizeof(*server));
    server->container = container;
    int error = commands_publish(server);
    if (error) {
        free(server);
        close(fd);
        return error;
    }
    pthread_mutex_init(&server->command_lock, nullptr);
    server->queue = dispatch_queue_create("swipterm.darwin.control", DISPATCH_QUEUE_SERIAL);
    server->group = dispatch_group_create();
    dispatch_group_enter(server->group);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    server->listener = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0, server->queue);
    dispatch_source_set_event_handler(server->listener, ^{
        int accepted;
        while ((accepted = ipc_accept(fd)) >= 0) {
            fcntl(accepted, F_SETFL, 0);
            client_open(server, accepted);
        }
    });
    dispatch_source_set_cancel_handler(server->listener, ^{
        close(fd);
        dispatch_group_leave(server->group);
    });
    container->services = server;
    dispatch_activate(server->listener);
    return 0;
}

void darwin_services_stop(darwin_container *container) {
    darwin_services *server = container->services;
    if (!server) {
        return;
    }
    dispatch_sync(server->queue, ^{
        dispatch_source_cancel(server->listener);
        while (server->clients) {
            client_close(server->clients);
        }
        broker_stop(server);
    });
    dispatch_group_wait(server->group, DISPATCH_TIME_FOREVER);
    dispatch_release(server->listener);
    dispatch_release(server->group);
    dispatch_release(server->queue);
    commands_free(server);
    pthread_mutex_destroy(&server->command_lock);
    free(server);
    container->services = nullptr;
}
