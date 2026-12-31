#include "control/backend.h"
#include "control/crash.h"
#include "control/data.h"
#include "control/launchd.h"
#include "control/mount.h"
#include "shared/log.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
    darwin_listeners_disconnect(peer);
    shutdown(peer->fd, SHUT_RDWR);
    dispatch_source_cancel(peer->reader);
}

static int mount_directory(darwin_container *container, ipc_packet *packet) {
    const int *flags = ipc_take(packet, sizeof(*flags));
    const char *source = flags ? ipc_string(packet) : nullptr;
    const char *path = source ? ipc_string(packet) : nullptr;
    if (!path) {
        return EINVAL;
    }
    darwin_mount_options options = {
        .flags = (*flags & (MNT_RDONLY | MNT_DONTBROWSE)) | MNT_NOSUID,
        .metadata = DARWIN_METADATA_NONE,
        .owner = (uid_t)(packet->header.id >> 32),
        .removable = true,
        .device = (dev_t)packet->header.id,
    };
    DARWIN_NODE(node);
    char shown[PATH_MAX];
    if (!darwin_namespace_resolve(container, source, true, &node)) {
        return errno;
    }
    if (!node.exists) {
        return ENOENT;
    }
    const darwin_mount *mount = node.mount;
    if (mount->ops->host_files) {
        if (mount->ops->host_path(&node, shown) != 0) {
            return errno;
        }
    } else {
        if (snprintf(shown, sizeof(shown), "%s%s", mount->host, node.guest + mount->guest_length) >=
            (int)sizeof(shown)) {
            return ENAMETOOLONG;
        }
        options.metadata = DARWIN_METADATA_NATIVE;
        options.ops = mount->ops;
        options.image = mount->options.image;
        options.image_device = mount->options.image_device;
    }
    return darwin_mount_add(container, shown, path, &options, nullptr);
}

static bool client_receive(client *peer, ipc_packet *packet) {
    ipc_kind kind = packet->header.kind;
    if (peer->invocation || kind == IPC_COMMAND) {
        return darwin_command_receive(peer, packet);
    }
    if (kind == IPC_LISTENERS) {
        return darwin_listeners_receive(peer, packet);
    }
    if (kind == IPC_CRASH) {
        darwin_crash_received(peer->server->container, peer->pid, packet);
        ipc_send(peer->fd, &(ipc_packet){.header = {.kind = kind}});
        return false;
    }
    if (kind != IPC_MOUNT && kind != IPC_UNMOUNT) {
        return false;
    }
    darwin_container *container = peer->server->container;
    darwin_slot *slot = darwin_member(container->registry, peer->pid);
    darwin_cred cred;
    int error = EPERM;
    pid_t busy = 0;
    if (slot && darwin_slot_read(slot, peer->pid, &cred)) {
        if (kind == IPC_UNMOUNT) {
            error = darwin_unmount_device(container, (dev_t)packet->header.id, cred.uid,
                                          (packet->header.id >> 32) & MNT_FORCE, &busy);
        } else if (cred.uid == 0) {
            error = mount_directory(container, packet);
        }
    }
    ipc_send(peer->fd, &(ipc_packet){.header = {.kind = kind, .id = (uint32_t)error | (uint64_t)busy << 32}});
    return false;
}

static bool sign_receive(darwin_container *container, int fd, const ipc_packet *packet) {
    if (packet->header.size != sizeof(ipc_sign_request) || packet->count > 1) {
        return false;
    }
    int signed_fd = -1;
    int error = ENOTSUP;
    if (container->callbacks.sign != nullptr) {
        ipc_sign_request request;
        memcpy(&request, packet->data, sizeof(request));
        if (request.offset < 0) {
            error = EINVAL;
        } else {
            int source = packet->count == 1 ? packet->fds[0] : -1;
            uint8_t digest[32];
            char *message = nullptr;
            error = darwin_data_sign(container, source, (dev_t)request.device, (ino_t)request.inode,
                                     (off_t)request.offset, (size_t)request.size, container->callbacks.sign,
                                     container->callbacks.context, &signed_fd, digest, &message);
            if (error == 0 && signed_fd < 0) {
                error = EIO;
            }
            if (error != 0) {
                darwin_log("sign: %s\n", message != nullptr ? message : strerror(error));
            }
            free(message);
        }
    }
    ipc_packet reply = {.header = {.kind = IPC_SIGN, .id = (uint32_t)error}};
    if (error == 0) {
        ipc_add_fd(&reply, signed_fd);
    }
    bool sent = ipc_send(fd, &reply);
    ipc_dispose(&reply);
    return sent;
}

static void client_open(darwin_services *server, int fd) {
    client *peer = calloc(1, sizeof(*peer));
    peer->server = server;
    peer->fd = fd;
    peer->pid = ipc_peer(fd);
    const darwin_backend *backend = server->container->backend;
    if (backend) {
        peer->pid = backend->process_of(server->container, peer->pid);
    }
    peer->next = server->clients;
    server->clients = peer;
    dispatch_group_enter(server->group);
    peer->reader = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0,
                                          dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0));
    dispatch_source_set_event_handler(peer->reader, ^{
        __block ipc_packet packet;
        bool read = ipc_receive(fd, &packet);
        if (read && (packet.header.kind == IPC_HANDOFF_CLAIM || packet.header.kind == IPC_SIGN)) {
            bool ok = packet.header.kind == IPC_HANDOFF_CLAIM ? darwin_handoff_receive(server, fd, &packet)
                                                              : sign_receive(server->container, fd, &packet);
            ipc_dispose(&packet);
            if (!ok) {
                dispatch_sync(server->queue, ^{
                    if (!dispatch_source_testcancel(peer->reader)) {
                        client_close(peer);
                    }
                });
            }
            return;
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

int darwin_services_start(darwin_container *container, char **error_message) {
    int fd = ipc_socket(container, "control.sock", true);
    if (fd < 0) {
        return darwin_error(error_message, "create control.sock in", container->run_path, errno);
    }
    darwin_services *server = calloc(1, sizeof(*server));
    server->container = container;
    int error = darwin_commands_publish(server);
    if (error) {
        free(server);
        close(fd);
        return darwin_error(error_message, "write the commands of", container->run_path, error);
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
    darwin_handoff_start(server);
    darwin_launchd_start(server);
    dispatch_activate(server->listener);
    error = darwin_broker_start(server);
    if (error) {
        darwin_services_stop(container);
    }
    return darwin_error(error_message, container->backend ? "start" : "register",
                        container->backend ? "the service broker" : container->registry->broker_name, error);
}

void darwin_services_shutdown(darwin_container *container) {
    darwin_services *server = container->services;
    if (!server) {
        return;
    }
    dispatch_sync(server->queue, ^{
        dispatch_source_cancel(server->listener);
        while (server->clients) {
            client_close(server->clients);
        }
        if (server->broker) {
            darwin_broker_stop(server);
        }
    });
    darwin_handoff_shutdown(server);
    dispatch_group_wait(server->group, DISPATCH_TIME_FOREVER);
}

void darwin_services_free(darwin_container *container) {
    darwin_services *server = container->services;
    if (!server) {
        return;
    }
    dispatch_sync(server->queue, ^{});
    dispatch_release(server->listener);
    dispatch_release(server->group);
    dispatch_release(server->queue);
    darwin_handoff_free(server);
    darwin_commands_free(server);
    pthread_mutex_destroy(&server->command_lock);
    free(server->listeners);
    free(server);
    container->services = nullptr;
}

void darwin_services_stop(darwin_container *container) {
    darwin_services_shutdown(container);
    darwin_services_free(container);
}
