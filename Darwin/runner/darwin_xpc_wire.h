#pragma once

#include "darwin_ipc.h"
#include <xpc/xpc.h>

typedef struct {
    ipc_packet packet;
    uint64_t *ports;
    size_t port_count;
} darwin_xpc_wire;

char *darwin_xpc_endpoint_path(xpc_object_t object);
xpc_endpoint_t darwin_xpc_endpoint(const char *path);
bool darwin_xpc_encode(darwin_xpc_wire *wire, xpc_object_t value, bool *invalid);
void darwin_xpc_wire_dispose(darwin_xpc_wire *wire, bool drop_ports);
xpc_object_t darwin_xpc_decode(ipc_packet *packet);
