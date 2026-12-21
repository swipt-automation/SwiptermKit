#pragma once

#include "darwin_ipc.h"
#include <xpc/xpc.h>

char *darwin_xpc_endpoint_path(xpc_object_t object);
xpc_endpoint_t darwin_xpc_endpoint(const char *path);
bool darwin_xpc_encode(ipc_packet *packet, xpc_object_t value, xpc_type_t *unsupported);
xpc_object_t darwin_xpc_decode(ipc_packet *packet);
