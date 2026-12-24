#include "runner/services/jobs.h"

#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/credentials.h"

#include <mach/mach.h>
#include <unistd.h>
#include <uuid/uuid.h>

extern mach_port_t xpc_endpoint_copy_listener_port_4sim(xpc_endpoint_t);
extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);
extern kern_return_t bootstrap_look_up2(mach_port_t, const char *, mach_port_t *, pid_t, uint64_t);
extern kern_return_t bootstrap_look_up3(mach_port_t, const char *, mach_port_t *, pid_t, const uuid_t, uint64_t);
extern kern_return_t bootstrap_look_up_per_user(mach_port_t, const char *, uid_t, mach_port_t *);

enum {
    BOOTSTRAP_UNKNOWN_SERVICE = 1102,
    BOOTSTRAP_PER_PID_SERVICE = 1 << 0,
    BOOTSTRAP_PRIVILEGED_SERVER = 1 << 3,
    BOOTSTRAP_SPECIFIC_INSTANCE = 1 << 5,
};

static bool guest_service(const char *name, mach_port_t *port, uid_t uid, pid_t pid, const uuid_t instance,
                          uint64_t flags) {
    if (!darwin_xpc_has_broker() || ((flags & BOOTSTRAP_PER_PID_SERVICE) && pid != getpid())) {
        return false;
    }
    darwin_xpc_scope scope = flags & BOOTSTRAP_PRIVILEGED_SERVER ? DARWIN_XPC_PRIVILEGED : DARWIN_XPC_BOOTSTRAP;
    xpc_object_t request =
        darwin_xpc_job(name, uid, scope, false, flags & BOOTSTRAP_SPECIFIC_INSTANCE ? instance : nullptr);
    xpc_connection_t broker = darwin_xpc_broker();
    xpc_connection_activate(broker);
    xpc_object_t reply = darwin_xpc_lookup(broker, request);
    xpc_release(request);
    darwin_xpc_close(broker);
    if (!reply) {
        return false;
    }
    xpc_object_t endpoint =
        xpc_get_type(reply) == XPC_TYPE_DICTIONARY ? xpc_dictionary_get_value(reply, "endpoint") : nullptr;
    *port = endpoint ? xpc_endpoint_copy_listener_port_4sim(endpoint) : MACH_PORT_NULL;
    xpc_release(reply);
    return true;
}

static kern_return_t shim_bootstrap_look_up(mach_port_t bp, const char *name, mach_port_t *port) {
    if (guest_service(name, port, darwin_cred_current()->uid, 0, nullptr, 0)) {
        return MACH_PORT_VALID(*port) ? KERN_SUCCESS : BOOTSTRAP_UNKNOWN_SERVICE;
    }
    return bootstrap_look_up(bp, name, port);
}
DARWIN_SHIM(bootstrap_look_up)

static kern_return_t shim_bootstrap_look_up2(mach_port_t bp, const char *name, mach_port_t *port, pid_t pid,
                                             uint64_t flags) {
    if (guest_service(name, port, darwin_cred_current()->uid, pid, nullptr, flags)) {
        return MACH_PORT_VALID(*port) ? KERN_SUCCESS : BOOTSTRAP_UNKNOWN_SERVICE;
    }
    return bootstrap_look_up2(bp, name, port, pid, flags);
}
DARWIN_SHIM(bootstrap_look_up2)

static kern_return_t shim_bootstrap_look_up3(mach_port_t bp, const char *name, mach_port_t *port, pid_t pid,
                                             const uuid_t instance, uint64_t flags) {
    if (guest_service(name, port, darwin_cred_current()->uid, pid, instance, flags)) {
        return MACH_PORT_VALID(*port) ? KERN_SUCCESS : BOOTSTRAP_UNKNOWN_SERVICE;
    }
    return bootstrap_look_up3(bp, name, port, pid, instance, flags);
}
DARWIN_SHIM(bootstrap_look_up3)

static kern_return_t shim_bootstrap_look_up_per_user(mach_port_t bp, const char *name, uid_t uid, mach_port_t *port) {
    if (name && guest_service(name, port, uid, 0, nullptr, 0)) {
        return MACH_PORT_VALID(*port) ? KERN_SUCCESS : BOOTSTRAP_UNKNOWN_SERVICE;
    }
    return bootstrap_look_up_per_user(bp, name, uid, port);
}
DARWIN_SHIM(bootstrap_look_up_per_user)
