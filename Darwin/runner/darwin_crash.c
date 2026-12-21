#include "darwin_xpc_service.h"

#include <mach/mach.h>

extern mach_port_t xpc_dictionary_copy_mach_send(xpc_object_t, const char *);

static xpc_connection_t reporter;
static mach_port_t previous;
static exception_behavior_t behavior;
static thread_state_flavor_t flavor;

static int shim_swipterm_crash_reporting(bool enabled) {
    const exception_behavior_t protected = EXCEPTION_IDENTITY_PROTECTED | MACH_EXCEPTION_CODES;
    if (enabled) {
        kern_return_t result = task_set_exception_ports(mach_task_self(), EXC_MASK_CRASH, previous,
                                                       previous ? behavior : protected, previous ? flavor : THREAD_STATE_NONE);
        if (result == KERN_SUCCESS) {
            if (previous) {
                mach_port_deallocate(mach_task_self(), previous);
            }
            xpc_connection_cancel(reporter);
            xpc_release(reporter);
            reporter = nullptr;
        }
        return result;
    }

    xpc_connection_t broker = darwin_xpc_broker();
    xpc_connection_activate(broker);
    xpc_object_t request = xpc_dictionary_create_empty();
    xpc_dictionary_set_bool(request, "crash", true);
    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(broker, request);
    mach_port_t port = xpc_get_type(reply) == XPC_TYPE_DICTIONARY ? xpc_dictionary_copy_mach_send(reply, "crash") : 0;
    xpc_release(reply);
    xpc_release(request);

    kern_return_t result = KERN_FAILURE;
    if (MACH_PORT_VALID(port)) {
        exception_mask_t mask;
        mach_msg_type_number_t count = 1;
        result = task_swap_exception_ports(mach_task_self(), EXC_MASK_CRASH, port, protected, THREAD_STATE_NONE,
                                           &mask, &count, &previous, &behavior, &flavor);
        mach_port_deallocate(mach_task_self(), port);
    }
    if (result == KERN_SUCCESS) {
        reporter = broker;
    } else {
        xpc_connection_cancel(broker);
        xpc_release(broker);
    }
    return result;
}
DARWIN_SHIM(swipterm_crash_reporting)
