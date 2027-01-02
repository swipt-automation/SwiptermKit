#include "worker/jit.h"

#include "shared/gate.h"
#include "shared/log.h"
#include "worker/control.h"
#include "worker/signals.h"

#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

// mach_exception_raise_state_identity_protected, osfmk/mach/mach_exc.defs. The iOS SDK only ships exc.h, whose codes
// are 32 bits.
typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t task;
    NDR_record_t ndr;
    uint64_t thread;
    exception_type_t exception;
    mach_msg_type_number_t code_count;
    int64_t code[2];
    int flavor;
    mach_msg_type_number_t count;
    arm_thread_state64_t state;
    mach_msg_trailer_t trailer;
} fault_request;

typedef struct {
    mig_reply_error_t result;
    int flavor;
    mach_msg_type_number_t count;
    natural_t state[ARM_THREAD_STATE64_COUNT];
} fault_reply;

static mach_port_t faults;

static void report(const char *op, const char *message) {
    darwin_log("JIT: %s: %s\n", op, message);
}

// A fault that nobody receives would never end.
[[noreturn]] static void fail(const char *op, const char *message) {
    report(op, message);
    abort();
}

static bool handle(fault_request *request) {
    uintptr_t address = request->code[1];
    if (!jit_contains(address, 1)) {
        return false;
    }
    thread_t thread = threads_find(request->thread);
    arm_exception_state64_t exception;
    mach_msg_type_number_t count = ARM_EXCEPTION_STATE64_COUNT;
    if (!thread ||
        thread_get_state(thread, ARM_EXCEPTION_STATE64, (thread_state_t)&exception, &count) != KERN_SUCCESS) {
        return false;
    }
    return jit_access(address, exception.__esr, &request->state, thread, nullptr);
}

static void *receive_faults(void *) {
    pthread_setname_np("JIT");
    darwin_gate_serve();
    for (;;) {
        fault_request request;
        mach_msg_header_t *header = &request.header;
        mach_msg_return_t result =
            mach_msg(header, MACH_RCV_MSG, 0, sizeof(request), faults, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
        if (result != MACH_MSG_SUCCESS) {
            fail("mach_msg", mach_error_string(result));
        }
        if (header->msgh_id != 2410 || header->msgh_size != offsetof(fault_request, trailer) ||
            MACH_MSGH_BITS_REMOTE(header->msgh_bits) != MACH_MSG_TYPE_PORT_SEND_ONCE ||
            request.exception != EXC_BAD_ACCESS || request.code_count != 2 || request.flavor != ARM_THREAD_STATE64 ||
            request.count != ARM_THREAD_STATE64_COUNT) {
            fail("mach_msg", "not the fault of a thread");
        }
        bool handled = handle(&request);
        mach_port_deallocate(mach_task_self(), request.task.name);
        fault_reply reply = {
            .result =
                {
                    .Head = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0),
                             .msgh_size = handled ? sizeof(reply) : sizeof(mig_reply_error_t),
                             .msgh_remote_port = header->msgh_remote_port,
                             .msgh_id = header->msgh_id + 100},
                    .NDR = NDR_record,
                    .RetCode = handled ? KERN_SUCCESS : KERN_FAILURE,
                },
            .flavor = ARM_THREAD_STATE64,
            .count = ARM_THREAD_STATE64_COUNT,
        };
        if (handled) {
            memcpy(reply.state, &request.state, sizeof(request.state));
        }
        if (mach_msg_send(&reply.result.Head) != MACH_MSG_SUCCESS) {
            mach_msg_destroy(&reply.result.Head);
        }
    }
}

// A debugger takes the exceptions of the task that it does not ignore, and every signal. Access faults reach neither
// while the task takes them itself (LLVM 559e74e, lldb/tools/debugserver/source/MacOSX/MachTask.mm:656-669).
static bool take_faults(void) {
    mach_port_options_t options = {.flags = MPO_INSERT_SEND_RIGHT};
    kern_return_t result = mach_port_construct(mach_task_self(), &options, 0, &faults);
    if (result != KERN_SUCCESS) {
        report("mach_port_construct", mach_error_string(result));
        return false;
    }
    result = task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, faults,
                                      EXCEPTION_STATE_IDENTITY_PROTECTED | MACH_EXCEPTION_CODES, ARM_THREAD_STATE64);
    if (result != KERN_SUCCESS) {
        report("task_set_exception_ports", mach_error_string(result));
    } else {
        sigset_t previous;
        signals_block(&previous);
        pthread_t listener;
        int error = pthread_create(&listener, nullptr, receive_faults, nullptr);
        pthread_sigmask(SIG_SETMASK, &previous, nullptr);
        if (!error) {
            pthread_detach(listener);
            return true;
        }
        report("pthread_create", strerror(error));
        task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, MACH_PORT_NULL, EXCEPTION_DEFAULT,
                                 THREAD_STATE_NONE);
    }
    mach_port_destruct(mach_task_self(), faults, -1, 0);
    faults = MACH_PORT_NULL;
    return false;
}

bool jit_listen(void) {
    static _Atomic bool started, listening;
    if (!jit_is_reserved() || atomic_exchange(&started, true)) {
        return listening;
    }
    if (!take_faults()) {
        jit_disable();
        return false;
    }
    listening = true;
    dispatch_source_t pressure = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
                                                        DISPATCH_MEMORYPRESSURE_NORMAL | DISPATCH_MEMORYPRESSURE_WARN |
                                                            DISPATCH_MEMORYPRESSURE_CRITICAL,
                                                        dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    dispatch_source_set_event_handler(pressure, ^{
        jit_pressure = (dispatch_source_get_data(pressure) &
                        (DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL)) != 0;
    });
    dispatch_activate(pressure);
    return true;
}
