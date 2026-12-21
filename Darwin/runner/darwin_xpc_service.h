#pragma once

#include "darwin_ipc.h"
#include <xpc/xpc.h>

xpc_object_t xpc_create_from_plist(const void *bytes, size_t length);
xpc_object_t darwin_xpc_plist(const char *path);
bool darwin_xpc_job(ipc_packet *request, const char *name, uid_t uid, bool bundle, bool privileged);
char *darwin_xpc_request(int fd, ipc_packet *request);
