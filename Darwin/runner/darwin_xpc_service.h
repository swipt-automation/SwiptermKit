#pragma once

#include "darwin_internal.h"
#include <xpc/xpc.h>

xpc_object_t xpc_create_from_plist(const void *bytes, size_t length);
xpc_object_t darwin_xpc_plist(const char *path);
xpc_connection_t darwin_xpc_broker(void);
xpc_object_t darwin_xpc_job(const char *name, uid_t uid, bool bundle, bool privileged, bool non_launching,
                            const unsigned char *instance);
