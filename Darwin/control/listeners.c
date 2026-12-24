#include "control/server.h"
#include "shared/program.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>

static int compare(const void *left, const void *right) {
    const swipterm_darwin_listener *a = left, *b = right;
    int order = a->udp != b->udp ? (a->udp ? 1 : -1) : a->port != b->port ? a->port - b->port : 0;
    return order ?: strcmp(a->address, b->address) ?: a->process - b->process;
}

// Processes share the listeners that they inherited. The oldest one stands for them.
static size_t collect(const darwin_services *server, swipterm_darwin_listener **out) {
    size_t count = 0;
    for (const client *peer = server->clients; peer; peer = peer->next) {
        count += peer->listener_count;
    }
    swipterm_darwin_listener *listeners = calloc(count + 1, sizeof(*listeners));
    size_t used = 0;
    for (const client *peer = server->clients; peer; peer = peer->next) {
        for (size_t index = 0; index < peer->listener_count; ++index) {
            const ipc_listener *source = &peer->listeners[index];
            swipterm_darwin_listener *listener = &listeners[used++];
            *listener = (swipterm_darwin_listener){
                .udp = source->udp,
                .port = source->port,
                .device_port = server->container->registry->ports.device[source->port],
                .process = peer->pid,
                .name = peer->name,
                .session = !peer->service,
            };
            inet_ntop(source->inet6 ? AF_INET6 : AF_INET, source->address, listener->address,
                      sizeof(listener->address));
        }
    }
    qsort(listeners, used, sizeof(*listeners), compare);
    size_t unique = 0;
    for (size_t index = 0; index < used; ++index) {
        swipterm_darwin_listener *previous = unique ? &listeners[unique - 1] : nullptr;
        if (previous && previous->udp == listeners[index].udp && previous->port == listeners[index].port &&
            strcmp(previous->address, listeners[index].address) == 0) {
            previous->session |= listeners[index].session;
        } else {
            listeners[unique++] = listeners[index];
        }
    }
    *out = listeners;
    return unique;
}

static bool listening(const darwin_services *server, uint16_t port) {
    for (const client *peer = server->clients; peer; peer = peer->next) {
        for (size_t index = 0; index < peer->listener_count; ++index) {
            if (peer->listeners[index].port == port) {
                return true;
            }
        }
    }
    return false;
}

static void replace(client *peer, ipc_listener *listeners, size_t count) {
    darwin_services *server = peer->server;
    ipc_listener *previous = peer->listeners;
    size_t previous_count = peer->listener_count;
    peer->listeners = listeners;
    peer->listener_count = count;
    darwin_ports *ports = &server->container->registry->ports;
    for (size_t index = 0; index < count; ++index) {
        ports->listening[listeners[index].port] = true;
    }
    for (size_t index = 0; index < previous_count; ++index) {
        ports->listening[previous[index].port] = listening(server, previous[index].port);
    }
    free(previous);
    swipterm_darwin_listener *current;
    size_t total = collect(server, &current);
    const swipterm_darwin_callbacks *callbacks = &server->container->callbacks;
    callbacks->listeners_changed(callbacks->context, current, total);
    free(current);
}

static void identify(client *peer) {
    darwin_container *container = peer->server->container;
    const darwin_slot *slot = darwin_member(container->registry, peer->pid);
    darwin_program program;
    if (!slot || darwin_program_read(container, slot, &program) != 0) {
        return;
    }
    const char *leaf = strrchr(program.path, '/');
    peer->name = strdup(leaf ? leaf + 1 : program.path);
    peer->service = slot->service;
    darwin_program_free(&program);
}

bool darwin_listeners_receive(client *peer, const ipc_packet *packet) {
    size_t size = packet->header.size;
    if (size % sizeof(ipc_listener) != 0) {
        return false;
    }
    if (!peer->name) {
        identify(peer);
    }
    ipc_listener *listeners = malloc(size);
    memcpy(listeners, packet->data, size);
    replace(peer, listeners, size / sizeof(*listeners));
    return ipc_send(peer->fd, &(ipc_packet){.header.kind = IPC_LISTENERS});
}

void darwin_listeners_disconnect(client *peer) {
    if (peer->listener_count) {
        replace(peer, nullptr, 0);
    }
    free(peer->listeners);
    free(peer->name);
}
