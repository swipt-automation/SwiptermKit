#include "darwin_server.h"

#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <unistd.h>

struct relayed_port {
    uint64_t token;
    mach_port_t port;
    mach_msg_type_name_t disposition;
    relayed_port *next;
};

static void relayed_port_release(mach_port_t port, mach_msg_type_name_t disposition) {
    if (!MACH_PORT_VALID(port)) {
        return;
    }
    if (disposition == MACH_MSG_TYPE_PORT_RECEIVE) {
        mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
    } else {
        mach_port_deallocate(mach_task_self(), port);
    }
}

static void port_relay_receive(darwin_services *server) {
    for (;;) {
        port_relay_buffer buffer = {};
        if (mach_msg(&buffer.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(buffer), server->port_relay, 0,
                     MACH_PORT_NULL) != KERN_SUCCESS) {
            break;
        }
        mach_port_t reply_port = buffer.header.msgh_remote_port;
        mach_msg_type_name_t reply_disp = MACH_MSGH_BITS_REMOTE(buffer.header.msgh_bits);
        bool complex = (buffer.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) != 0;
        if (buffer.header.msgh_id == PORT_RELAY_PUT && complex &&
            buffer.header.msgh_size == sizeof(port_relay_complex) &&
            buffer.in_complex.complex.body.msgh_descriptor_count == 1 &&
            buffer.in_complex.complex.port.type == MACH_MSG_PORT_DESCRIPTOR) {
            relayed_port *entry = malloc(sizeof(*entry));
            *entry = (relayed_port){
                .token = buffer.in_complex.complex.token,
                .port = buffer.in_complex.complex.port.name,
                .disposition = buffer.in_complex.complex.port.disposition,
                .next = server->ports,
            };
            server->ports = entry;
            if (MACH_PORT_VALID(reply_port)) {
                port_relay_simple ack = {
                    .header = {
                        .msgh_bits = MACH_MSGH_BITS(reply_disp, 0),
                        .msgh_size = sizeof(ack),
                        .msgh_remote_port = reply_port,
                        .msgh_id = PORT_RELAY_PUT,
                    },
                    .token = entry->token,
                };
                if (mach_msg(&ack.header, MACH_SEND_MSG, sizeof(ack), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL) !=
                    KERN_SUCCESS) {
                    mach_msg_destroy(&ack.header);
                }
            }
        } else if (buffer.header.msgh_id == PORT_RELAY_GET && !complex &&
                   buffer.header.msgh_size == sizeof(port_relay_simple)) {
            uint64_t token = buffer.in_simple.simple.token;
            relayed_port *found = nullptr;
            for (relayed_port **link = &server->ports; *link; link = &(*link)->next) {
                if ((*link)->token == token) {
                    found = *link;
                    *link = found->next;
                    break;
                }
            }
            if (MACH_PORT_VALID(reply_port)) {
                mach_port_type_t ptype = 0;
                bool dead = found && (!MACH_PORT_VALID(found->port) ||
                                      mach_port_type(mach_task_self(), found->port, &ptype) != KERN_SUCCESS ||
                                      (ptype & MACH_PORT_TYPE_DEAD_NAME) != 0);
                if (found && !dead) {
                    port_relay_complex reply = {
                        .header = {
                            .msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(reply_disp, 0),
                            .msgh_size = sizeof(reply),
                            .msgh_remote_port = reply_port,
                            .msgh_id = PORT_RELAY_GET,
                        },
                        .body = {.msgh_descriptor_count = 1},
                        .port = {
                            .name = found->port,
                            .disposition = found->disposition,
                            .type = MACH_MSG_PORT_DESCRIPTOR,
                        },
                        .token = token,
                    };
                    if (mach_msg(&reply.header, MACH_SEND_MSG, sizeof(reply), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL) !=
                        KERN_SUCCESS) {
                        relayed_port_release(found->port, found->disposition);
                    }
                } else {
                    if (found) {
                        relayed_port_release(found->port, found->disposition);
                    }
                    port_relay_simple reply = {
                        .header = {
                            .msgh_bits = MACH_MSGH_BITS(reply_disp, 0),
                            .msgh_size = sizeof(reply),
                            .msgh_remote_port = reply_port,
                            .msgh_id = PORT_RELAY_GET,
                        },
                        .token = found ? 1 : 0,
                    };
                    if (mach_msg(&reply.header, MACH_SEND_MSG, sizeof(reply), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL) !=
                        KERN_SUCCESS) {
                        mach_msg_destroy(&reply.header);
                    }
                }
            } else if (found) {
                relayed_port_release(found->port, found->disposition);
            }
            free(found);
        } else if (buffer.header.msgh_id == PORT_RELAY_DROP && !complex &&
                   buffer.header.msgh_size == sizeof(port_relay_simple)) {
            uint64_t token = buffer.in_simple.simple.token;
            for (relayed_port **link = &server->ports; *link; link = &(*link)->next) {
                if ((*link)->token == token) {
                    relayed_port *entry = *link;
                    *link = entry->next;
                    relayed_port_release(entry->port, entry->disposition);
                    free(entry);
                    break;
                }
            }
            mach_msg_destroy(&buffer.header);
        } else {
            mach_msg_destroy(&buffer.header);
        }
    }
}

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
    mach_port_t relay = MACH_PORT_NULL;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &relay) != KERN_SUCCESS ||
        mach_port_insert_right(mach_task_self(), relay, relay, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) {
        if (MACH_PORT_VALID(relay)) {
            mach_port_mod_refs(mach_task_self(), relay, MACH_PORT_RIGHT_RECEIVE, -1);
        }
        close(fd);
        return ENOMEM;
    }
    darwin_services *server = calloc(1, sizeof(*server));
    server->container = container;
    server->port_relay = relay;
    int error = commands_publish(server);
    if (error) {
        mach_port_deallocate(mach_task_self(), relay);
        mach_port_mod_refs(mach_task_self(), relay, MACH_PORT_RIGHT_RECEIVE, -1);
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
    dispatch_group_enter(server->group);
    server->port_source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, relay, 0, server->queue);
    dispatch_source_set_event_handler(server->port_source, ^{
        port_relay_receive(server);
    });
    dispatch_source_set_cancel_handler(server->port_source, ^{
        mach_port_deallocate(mach_task_self(), relay);
        mach_port_mod_refs(mach_task_self(), relay, MACH_PORT_RIGHT_RECEIVE, -1);
        dispatch_group_leave(server->group);
    });
    container->services = server;
    dispatch_activate(server->listener);
    dispatch_activate(server->port_source);
    return 0;
}

void darwin_services_stop(darwin_container *container) {
    darwin_services *server = container->services;
    if (!server) {
        return;
    }
    dispatch_sync(server->queue, ^{
        dispatch_source_cancel(server->listener);
        dispatch_source_cancel(server->port_source);
        while (server->ports) {
            relayed_port *entry = server->ports;
            server->ports = entry->next;
            relayed_port_release(entry->port, entry->disposition);
            free(entry);
        }
        while (server->clients) {
            client_close(server->clients);
        }
        broker_stop(server);
    });
    dispatch_group_wait(server->group, DISPATCH_TIME_FOREVER);
    dispatch_release(server->listener);
    dispatch_release(server->port_source);
    dispatch_release(server->group);
    dispatch_release(server->queue);
    commands_free(server);
    pthread_mutex_destroy(&server->command_lock);
    free(server);
    container->services = nullptr;
}

mach_port_t darwin_services_port(const darwin_container *container) {
    return container->services ? container->services->port_relay : MACH_PORT_NULL;
}
