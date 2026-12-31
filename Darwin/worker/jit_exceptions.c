#include "worker/jit.h"

#include "shared/hold.h"
#include "shared/log.h"
#include "worker/control.h"
#include "worker/signals.h"

#include <mach/mach.h>
#include <pthread.h>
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

static bool handle(fault_request *request) {
    uintptr_t address = request->code[1];
    if (!jit_contains(address, 1)) {
        return false;
    }
    threads_state *threads = &worker_control->threads;
    thread_t thread = MACH_PORT_NULL;
    sigset_t mask;
    signals_block_async(&mask);
    darwin_unfair_lock(&threads->lock);
    for (const guest_thread *it = threads->first; it && !thread; it = it->next) {
        if (it->id == request->thread && !it->exiting) {
            thread = it->port;
        }
    }
    darwin_unfair_unlock(&threads->lock);
    signals_unblock_async(&mask);
    arm_exception_state64_t exception;
    mach_msg_type_number_t count = ARM_EXCEPTION_STATE64_COUNT;
    if (!thread ||
        thread_get_state(thread, ARM_EXCEPTION_STATE64, (thread_state_t)&exception, &count) != KERN_SUCCESS) {
        return false;
    }
    return jit_access(address, exception.__esr, &request->state, thread, nullptr);
}

static void *receive_faults(void *) {
    signals_thread_started(true);
    pthread_setname_np("JIT");
    for (;;) {
        fault_request request;
        mach_msg_header_t *header = &request.header;
        mach_msg_return_t result =
            mach_msg(header, MACH_RCV_MSG, 0, sizeof(request), faults, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
        if (result != MACH_MSG_SUCCESS) {
            darwin_log("JIT: mach_msg: %s\n", mach_error_string(result));
            return nullptr;
        }
        if (header->msgh_id != 2410 || header->msgh_size != offsetof(fault_request, trailer) ||
            MACH_MSGH_BITS_REMOTE(header->msgh_bits) != MACH_MSG_TYPE_PORT_SEND_ONCE ||
            request.exception != EXC_BAD_ACCESS || request.code_count != 2 || request.flavor != ARM_THREAD_STATE64 ||
            request.count != ARM_THREAD_STATE64_COUNT) {
            mach_msg_destroy(header);
            continue;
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
bool jit_listen(void) {
    if (faults) {
        return true;
    }
    mach_port_options_t options = {.flags = MPO_INSERT_SEND_RIGHT};
    mach_port_t port;
    kern_return_t result = mach_port_construct(mach_task_self(), &options, 0, &port);
    if (result == KERN_SUCCESS) {
        result =
            task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, port,
                                     EXCEPTION_STATE_IDENTITY_PROTECTED | MACH_EXCEPTION_CODES, ARM_THREAD_STATE64);
        sigset_t previous;
        signals_block(&previous);
        pthread_t listener;
        faults = port;
        if (result == KERN_SUCCESS && pthread_create(&listener, nullptr, receive_faults, nullptr) == 0) {
            pthread_detach(listener);
        } else {
            task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, MACH_PORT_NULL, EXCEPTION_DEFAULT, 0);
            mach_port_destruct(mach_task_self(), port, -1, 0);
            faults = MACH_PORT_NULL;
        }
        pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    }
    if (!faults) {
        darwin_log("JIT: set exception port: %s\n", mach_error_string(result));
    }
    return faults != MACH_PORT_NULL;
}
