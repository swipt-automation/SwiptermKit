#include "darwin_internal.h"

#include <dispatch/dispatch.h>
#include <errno.h>
#include <notify.h>
#include <stdlib.h>

static char *notification_name(const char *name) {
    char *prefixed;
    const struct timespec *boot = &darwin_runtime.registry->boot_time;
    asprintf(&prefixed, "swipterm.%lld.%ld.%s", (long long)boot->tv_sec, boot->tv_nsec, name);
    return prefixed;
}

static uint32_t shim_notify_post(const char *name) {
    char *key = notification_name(name);
    uint32_t result = notify_post(key);
    free(key);
    return result;
}
DARWIN_SHIM(notify_post)

static uint32_t shim_notify_register_check(const char *name, int *token) {
    char *key = notification_name(name);
    uint32_t result = notify_register_check(key, token);
    free(key);
    return result;
}
DARWIN_SHIM(notify_register_check)

static uint32_t shim_notify_register_dispatch(const char *name, int *token, dispatch_queue_t queue, notify_handler_t handler) {
    char *key = notification_name(name);
    uint32_t result = notify_register_dispatch(key, token, queue, handler);
    free(key);
    return result;
}
DARWIN_SHIM(notify_register_dispatch)

static uint32_t shim_notify_register_signal(const char *name, int signal, int *token) {
    char *key = notification_name(name);
    uint32_t result = notify_register_signal(key, signal, token);
    free(key);
    return result;
}
DARWIN_SHIM(notify_register_signal)

static uint32_t shim_notify_register_mach_port(const char *name, mach_port_t *port, int flags, int *token) {
    char *key = notification_name(name);
    uint32_t result = notify_register_mach_port(key, port, flags, token);
    free(key);
    return result;
}
DARWIN_SHIM(notify_register_mach_port)

static uint32_t shim_notify_register_file_descriptor(const char *name, int *fd, int flags, int *token) {
    char *key = notification_name(name);
    uint32_t result = notify_register_file_descriptor(key, fd, flags, token);
    free(key);
    return result;
}
DARWIN_SHIM(notify_register_file_descriptor)

static dispatch_source_t shim_dispatch_source_create(dispatch_source_type_t type, uintptr_t handle, unsigned long mask,
                                                      dispatch_queue_t queue) {
    if (type == DISPATCH_SOURCE_TYPE_PROC && !darwin_member(darwin_runtime.registry, (pid_t)handle)) {
        errno = ESRCH;
        return nullptr;
    }
    return dispatch_source_create(type, handle, mask, queue);
}
DARWIN_SHIM(dispatch_source_create)
