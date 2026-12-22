#include "control/mount.h"
#include "control/server.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

static void client_close(client *peer) {
    darwin_services *server = peer->server;
    for (client **link = &server->clients; *link; link = &(*link)->next) {
        if (*link == peer) {
            *link = peer->next;
            break;
        }
    }
    if (peer->invocation) {
        darwin_command_disconnect(peer);
    }
    shutdown(peer->fd, SHUT_RDWR);
    dispatch_source_cancel(peer->reader);
}

static bool client_receive(client *peer, ipc_packet *packet) {
    if (peer->invocation || packet->header.kind == IPC_COMMAND) {
        return darwin_command_receive(peer, packet);
    }
    if (packet->header.kind == IPC_UNMOUNT) {
        darwin_container *container = peer->server->container;
        darwin_slot *slot = darwin_member(container->registry, peer->pid);
        darwin_cred cred;
        int error = EPERM;
        if (slot && darwin_slot_read(slot, peer->pid, &cred)) {
            error = darwin_unmount_device(container, (dev_t)packet->header.id, cred.uid,
                                          (packet->header.id >> 32) & MNT_FORCE, nullptr);
        }
        ipc_send(peer->fd, &(ipc_packet){.header = {.kind = IPC_UNMOUNT, .id = error}});
        return false;
    }
    return false;
}

static void client_open(darwin_services *server, int fd) {
    client *peer = calloc(1, sizeof(*peer));
    peer->server = server;
    peer->fd = fd;
    peer->pid = ipc_peer(fd);
    peer->next = server->clients;
    server->clients = peer;
    dispatch_group_enter(server->group);
    peer->reader = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0,
                                          dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0));
    dispatch_source_set_event_handler(peer->reader, ^{
        __block ipc_packet packet;
        bool read = ipc_receive(fd, &packet);
        if (read && packet.header.kind == IPC_STORAGE && !peer->invocation) {
            darwin_storage_receive(peer, &packet);
            ipc_dispose(&packet);
            read = false;
        }
        dispatch_sync(server->queue, ^{
            if (dispatch_source_testcancel(peer->reader)) {
                return;
            }
            if (!read || !client_receive(peer, &packet)) {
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
        free(peer);
        dispatch_group_leave(server->group);
    });
    dispatch_activate(peer->reader);
}

int darwin_services_start(darwin_container *container) {
    int fd = ipc_socket(container, "control.sock", true);
    if (fd < 0) {
        return errno;
    }
    darwin_services *server = calloc(1, sizeof(*server));
    server->container = container;
    int error = darwin_commands_publish(server);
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
    darwin_storage_start(server);
    dispatch_activate(server->listener);
    error = darwin_broker_start(server);
    if (error) {
        darwin_services_stop(container);
    }
    return error;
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
        darwin_broker_stop(server);
    });
    darwin_transfers_stop(server);
    dispatch_group_wait(server->group, DISPATCH_TIME_FOREVER);
    dispatch_release(server->listener);
    dispatch_release(server->group);
    dispatch_release(server->queue);
    darwin_storage_stop(server);
    darwin_commands_free(server);
    pthread_mutex_destroy(&server->command_lock);
    free(server);
    container->services = nullptr;
}
