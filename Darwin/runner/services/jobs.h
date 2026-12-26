#pragma once

#include "runner/loader/image.h"

#include <xpc/xpc.h>

typedef enum {
    DARWIN_XPC_BOOTSTRAP,
    DARWIN_XPC_BUNDLE,
    DARWIN_XPC_MACH,
    DARWIN_XPC_PRIVILEGED,
} darwin_xpc_scope;

extern xpc_connection_t host_mach_service(const char *, dispatch_queue_t,
                                          uint64_t) __asm__("_xpc_connection_create_mach_service");

bool darwin_xpc_has_broker(void);
xpc_connection_t darwin_xpc_broker(void);
void darwin_xpc_close(xpc_connection_t connection);
void darwin_xpc_reset(void);

xpc_object_t darwin_xpc_job(const char *name, uid_t uid, darwin_xpc_scope scope, bool non_launching,
                            const unsigned char *instance);
xpc_object_t darwin_xpc_lookup(xpc_connection_t broker, xpc_object_t request);

// Performs a request of the interfaces of launchd. Returns the reply, or NULL after setting errno.
xpc_object_t darwin_launchd_request(xpc_object_t request) XPC_RETURNS_RETAINED;

void darwin_xpc_images_added(darwin_image *const *images, size_t count);
