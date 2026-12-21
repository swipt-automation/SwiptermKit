#pragma once

#include "darwin_internal.h"
#include <xpc/xpc.h>

extern xpc_connection_t host_mach_service(const char *, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");

xpc_object_t xpc_create_from_plist(const void *bytes, size_t length);
void darwin_xpc_images_added(darwin_image *const *images, size_t count);
xpc_object_t darwin_xpc_plist(const char *path);
xpc_connection_t darwin_xpc_broker(void);

typedef enum {
    DARWIN_XPC_BOOTSTRAP,
    DARWIN_XPC_BUNDLE,
    DARWIN_XPC_MACH,
    DARWIN_XPC_PRIVILEGED,
} darwin_xpc_scope;

xpc_object_t darwin_xpc_job(const char *name, uid_t uid, darwin_xpc_scope scope, bool non_launching,
                            const unsigned char *instance);
// Only a confirmed miss returns nullptr. A failed guest job still owns its name.
xpc_object_t darwin_xpc_lookup(xpc_connection_t broker, xpc_object_t request);
