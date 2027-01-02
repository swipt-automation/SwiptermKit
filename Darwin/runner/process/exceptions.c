#include "runner/process/threads.h"

#include "runner/filesystem/vfd.h"
#include "shared/gate.h"
#include "shared/lock.h"
#include "shared/log.h"
#ifdef DARWIN_WORKER
#include "worker/jit.h"
#include "worker/threads.h"
#endif

#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

// mach_exception_raise_state_identity_protected, mach_exception_raise_identity_protected, and mach_exception_raise,
// osfmk/mach/mach_exc.defs. The iOS SDK only ships exc.h, whose codes are 32 bits. MIG aligns the unprotected request's
// codes to four bytes.
typedef struct {
    exception_type_t exception;
    mach_msg_type_number_t code_count;
    int64_t code[2];
} fault_info;

typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t task;
    NDR_record_t ndr;
    uint64_t thread;
    fault_info info;
    mach_msg_trailer_t trailer;
} protected_request;

typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t thread;
    mach_msg_port_descriptor_t task;
    NDR_record_t ndr;
    natural_t info[sizeof(fault_info) / sizeof(natural_t)];
    mach_msg_trailer_t trailer;
} raise_request;

#ifdef DARWIN_WORKER
typedef struct {
    int flavor;
    mach_msg_type_number_t count;
    arm_thread_state64_t state;
} fault_state;

typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t task;
    NDR_record_t ndr;
    uint64_t thread;
    fault_info info;
    fault_state state;
    mach_msg_trailer_t trailer;
} state_request;

typedef struct {
    mig_reply_error_t result;
    int flavor;
    mach_msg_type_number_t count;
    natural_t state[ARM_THREAD_STATE64_COUNT];
} state_reply;
#endif

static void report(const char *op, const char *message) {
    darwin_log("darwin faults: %s: %s\n", op, message);
}

[[noreturn]] static void fail(const char *op, const char *message) {
    report(op, message);
    abort();
}

static int data_access(thread_t thread) {
    enum {
        DATA_ABORT = 0x24,
        DATA_ABORT_WRITE = 1 << 6,
        STATUS_TYPE = 0x3c,
        TRANSLATION_FAULT = 0x04,
        PERMISSION_FAULT = 0x0c,
    };

    arm_exception_state64_t exception;
    mach_msg_type_number_t count = ARM_EXCEPTION_STATE64_COUNT;
    if (thread_get_state(thread, ARM_EXCEPTION_STATE64, (thread_state_t)&exception, &count) != KERN_SUCCESS ||
        exception.__esr >> 26 != DATA_ABORT) {
        return 0;
    }
    uint32_t type = exception.__esr & STATUS_TYPE;
    if (type != TRANSLATION_FAULT && type != PERMISSION_FAULT) {
        return 0;
    }
    return (exception.__esr & DATA_ABORT_WRITE) ? PROT_WRITE : PROT_READ;
}

static int fault_access(uint64_t id, thread_t thread) {
#ifdef DARWIN_WORKER
    thread = thread ?: threads_find(id);
#endif
    if (thread) {
        return data_access(thread);
    }
    thread_act_array_t threads;
    mach_msg_type_number_t count;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) {
        return 0;
    }
    int access = 0;
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        thread_identifier_info_data_t info;
        mach_msg_type_number_t size = THREAD_IDENTIFIER_INFO_COUNT;
        if (!access && thread_info(threads[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&info, &size) == KERN_SUCCESS &&
            info.thread_id == id) {
            access = data_access(threads[i]);
        }
        mach_port_deallocate(mach_task_self(), threads[i]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(*threads));
    return access;
}

static bool handle(const fault_info *info, uint64_t id, thread_t thread, arm_thread_state64_t *state) {
    uintptr_t address = info->code[1];
#ifdef DARWIN_WORKER
    if (state && jit_handle_exception(address, id, thread, state)) {
        return true;
    }
#else
    (void)state;
#endif
    if (info->code[0] != KERN_PROTECTION_FAILURE && info->code[0] != KERN_INVALID_ADDRESS) {
        return false;
    }
    int access = fault_access(id, thread);
    return access && darwin_vfd_resolve(address, access);
}

static void *receive_faults(void *context) {
    _Atomic mach_port_t *starting = context;
    mach_port_t faults = *starting;
    darwin_gate_serve();
    DARWIN_HOST_BYPASS;
    pthread_setname_np("darwin-faults");
    *starting = MACH_PORT_NULL;
    for (;;) {
        union {
            mach_msg_header_t header;
            protected_request protected;
            raise_request raise;
#ifdef DARWIN_WORKER
            state_request state;
#endif
        } request;

        mach_msg_header_t *header = &request.header;
        mach_msg_return_t result =
            mach_msg(header, MACH_RCV_MSG, 0, sizeof(request), faults, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
        if (result != MACH_MSG_SUCCESS) {
            fail("mach_msg", mach_error_string(result));
        }
        fault_info info;
        uint64_t id = 0;
        thread_t thread = MACH_PORT_NULL;
        mach_port_t task;
        arm_thread_state64_t *state = nullptr;
        if (header->msgh_id == 2408 && header->msgh_size == offsetof(protected_request, trailer) &&
            request.protected.body.msgh_descriptor_count == 1) {
            task = request.protected.task.name;
            id = request.protected.thread;
            info = request.protected.info;
        } else if (header->msgh_id == 2405 && header->msgh_size == offsetof(raise_request, trailer) &&
                   request.raise.body.msgh_descriptor_count == 2) {
            task = request.raise.task.name;
            thread = request.raise.thread.name;
            memcpy(&info, request.raise.info, sizeof(info));
#ifdef DARWIN_WORKER
        } else if (header->msgh_id == 2410 && header->msgh_size == offsetof(state_request, trailer) &&
                   request.state.body.msgh_descriptor_count == 1) {
            if (request.state.state.flavor != ARM_THREAD_STATE64 ||
                request.state.state.count != ARM_THREAD_STATE64_COUNT) {
                fail("mach_msg", "not the fault of a thread");
            }
            task = request.state.task.name;
            id = request.state.thread;
            info = request.state.info;
            state = &request.state.state.state;
#endif
        } else {
            fail("mach_msg", "unexpected exception request");
        }
        if (!(header->msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
            MACH_MSGH_BITS_REMOTE(header->msgh_bits) != MACH_MSG_TYPE_PORT_SEND_ONCE ||
            info.exception != EXC_BAD_ACCESS || info.code_count != 2) {
            fail("mach_msg", "not the fault of a thread");
        }
        bool handled = handle(&info, id, thread, state);
        mach_port_deallocate(mach_task_self(), task);
        if (thread) {
            mach_port_deallocate(mach_task_self(), thread);
        }
#ifdef DARWIN_WORKER
        state_reply reply = {
            .result =
                {
                    .Head = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0),
                             .msgh_size = handled && state ? sizeof(reply) : sizeof(mig_reply_error_t),
                             .msgh_remote_port = header->msgh_remote_port,
                             .msgh_id = header->msgh_id + 100},
                    .NDR = NDR_record,
                    .RetCode = handled ? KERN_SUCCESS : KERN_FAILURE,
                },
            .flavor = ARM_THREAD_STATE64,
            .count = ARM_THREAD_STATE64_COUNT,
        };
        if (handled && state) {
            memcpy(reply.state, state, sizeof(*state));
        }
        mach_msg_header_t *out = &reply.result.Head;
#else
        mig_reply_error_t reply = {
            .Head = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0),
                     .msgh_size = sizeof(reply),
                     .msgh_remote_port = header->msgh_remote_port,
                     .msgh_id = header->msgh_id + 100},
            .NDR = NDR_record,
            .RetCode = handled ? KERN_SUCCESS : KERN_FAILURE,
        };
        mach_msg_header_t *out = &reply.Head;
#endif
        if (mach_msg_send(out) != MACH_MSG_SUCCESS) {
            mach_msg_destroy(out);
        }
    }
}

int darwin_faults_start(void) {
    mach_port_t faults;
    mach_port_options_t options = {.flags = MPO_INSERT_SEND_RIGHT};
    kern_return_t result = mach_port_construct(mach_task_self(), &options, 0, &faults);
    if (result != KERN_SUCCESS) {
        report("mach_port_construct", mach_error_string(result));
        return ENOMEM;
    }
    result = KERN_INVALID_ARGUMENT;
#ifdef DARWIN_WORKER
    result = task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, faults,
                                      EXCEPTION_STATE_IDENTITY_PROTECTED | MACH_EXCEPTION_CODES, ARM_THREAD_STATE64);
#endif
    if (result == KERN_INVALID_ARGUMENT) {
        result = task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, faults,
                                          EXCEPTION_IDENTITY_PROTECTED | MACH_EXCEPTION_CODES, THREAD_STATE_NONE);
    }
    if (result == KERN_INVALID_ARGUMENT) {
        result = task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, faults,
                                          EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, THREAD_STATE_NONE);
    }
    int error = EPERM;
    if (result != KERN_SUCCESS) {
        report("task_set_exception_ports", mach_error_string(result));
    } else {
        sigset_t previous;
        (pthread_sigmask)(SIG_SETMASK, &(sigset_t){~(sigset_t)0}, &previous);
        pthread_t listener;
        _Atomic mach_port_t starting = faults;
        error = pthread_create(&listener, nullptr, receive_faults, &starting);
        if (!error) {
            while (starting) {
                darwin_yield();
            }
        }
        (pthread_sigmask)(SIG_SETMASK, &previous, nullptr);
        if (!error) {
            pthread_detach(listener);
            return 0;
        }
        report("pthread_create", strerror(error));
        task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, MACH_PORT_NULL, EXCEPTION_DEFAULT,
                                 THREAD_STATE_NONE);
    }
    mach_port_destruct(mach_task_self(), faults, -1, 0);
    return error;
}
