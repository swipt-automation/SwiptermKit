#include "worker/jit.h"

#include "worker/control.h"

#include <dispatch/dispatch.h>
#include <stdatomic.h>

bool jit_handle_exception(uintptr_t address, uint64_t id, thread_t thread, arm_thread_state64_t *state) {
    if (!jit_is_reserved() || !jit_contains(address, 1)) {
        return false;
    }
    thread = thread ?: threads_find(id);
    arm_exception_state64_t exception;
    mach_msg_type_number_t count = ARM_EXCEPTION_STATE64_COUNT;
    if (!thread ||
        thread_get_state(thread, ARM_EXCEPTION_STATE64, (thread_state_t)&exception, &count) != KERN_SUCCESS) {
        return false;
    }
    return jit_access(address, exception.__esr, state, thread, nullptr);
}

void jit_watch_pressure(void) {
    static _Atomic bool started;
    if (!jit_is_reserved() || atomic_exchange(&started, true)) {
        return;
    }
    dispatch_source_t pressure = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
                                                        DISPATCH_MEMORYPRESSURE_NORMAL | DISPATCH_MEMORYPRESSURE_WARN |
                                                            DISPATCH_MEMORYPRESSURE_CRITICAL,
                                                        dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    dispatch_source_set_event_handler(pressure, ^{
        jit_pressure = (dispatch_source_get_data(pressure) &
                        (DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL)) != 0;
    });
    dispatch_activate(pressure);
}
