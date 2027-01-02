#include "broker/message.h"
#include "runner/filesystem/host_files.h"
#include "shared/allocation.h"
#include "worker/events.h"
#include "worker/process.h"
#include "worker/shim.h"
#include "worker/signals.h"
#include "worker/threads.h"

#include <dispatch/dispatch.h>
#include <objc/runtime.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <unistd.h>

static void *take_signals(void *) {
    guest_sigmask(SIG_SETMASK, &(sigset_t){}, nullptr);
    for (;;) {
        pause();
    }
}

[[noreturn]] void guest_dispatch_main(void);

// The thread that libdispatch leaves behind for signals is not one of the program.
void guest_dispatch_main(void) {
    pthread_t thread;
    guest_thread_create(&thread, nullptr, take_signals, nullptr);
    dispatch_main();
}
WORKER_SHIM_AS(dispatch_main, guest_dispatch_main)

typedef struct {
    uintptr_t handle;
    uintptr_t mask;
    mach_port_t port;
    _Atomic uint32_t status;
} process_source;

static char receiver_key;

static void close_receiver(process_source *watch) {
    if (watch->port) {
        mach_port_mod_refs(mach_task_self(), watch->port, MACH_PORT_RIGHT_RECEIVE, -1);
        watch->port = MACH_PORT_NULL;
    }
}

static void dispose_receiver(void *context) {
    close_receiver(context);
    process_free(context);
}

static process_source *process_watch(dispatch_source_t source) {
    dispatch_source_t receiver = objc_getAssociatedObject(source, &receiver_key);
    return receiver ? dispatch_get_context(receiver) : nullptr;
}

static dispatch_source_t shim_dispatch_source_create(dispatch_source_type_t type, uintptr_t handle, uintptr_t mask,
                                                     dispatch_queue_t queue) __attribute__((ns_returns_retained)) {
    if (type != DISPATCH_SOURCE_TYPE_PROC) {
        return darwin_host_file_source_create(type, handle, mask, queue);
    }
    const uintptr_t flags = NOTE_EXIT | NOTE_FORK | NOTE_EXEC | NOTE_SIGNAL | NOTE_EXITSTATUS;
    if (!handle || !mask || (mask & ~flags)) {
        return nil;
    }
    process_source *watch = process_calloc(1, sizeof(*watch));
    if (!watch || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &watch->port) != KERN_SUCCESS) {
        process_free(watch);
        return nil;
    }
    watch->handle = handle;
    watch->mask = mask;
    uint64_t watch_id;
    int error = events_watch_process((pid_t)handle, (uint32_t)mask, watch->port, &watch_id);
    if (error && error != ESRCH) {
        dispose_receiver(watch);
        return nil;
    }

    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_DATA_OR, 0, 0, queue);
    dispatch_source_t receiver = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, watch->port, 0, nullptr);
    dispatch_set_context(receiver, watch);
    dispatch_set_finalizer_f(receiver, dispose_receiver);
    objc_setAssociatedObject(source, &receiver_key, receiver, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    __weak dispatch_source_t target = source;
    dispatch_source_set_event_handler(receiver, ^{
        dispatch_source_t current = target;
        broker_packet packet;
        while (current && broker_receive(watch->port, MACH_RCV_TIMEOUT, &packet) == KERN_SUCCESS) {
            darwin_event event;
            memcpy(&event, packet.message.data, sizeof(event));
            broker_packet_dispose(&packet);
            if (event.watch.flags & NOTE_EXITSTATUS) {
                watch->status = (uint32_t)event.watch.data;
            }
            dispatch_source_merge_data(current, event.watch.flags);
        }
    });
    dispatch_source_set_cancel_handler(receiver, ^{ close_receiver(watch); });
    dispatch_activate(receiver);
    if (error == ESRCH) {
        // libdispatch synthesizes a zero-status exit when EVFILT_PROC registration loses the race with reaping.
        dispatch_source_merge_data(source, mask & (NOTE_EXIT | NOTE_EXITSTATUS));
        dispatch_source_cancel(receiver);
    }
    return source;
}
WORKER_SHIM(dispatch_source_create)

static void shim_dispatch_source_cancel(dispatch_source_t source) {
    dispatch_source_t receiver = objc_getAssociatedObject(source, &receiver_key);
    dispatch_source_cancel(source);
    if (receiver) {
        dispatch_source_cancel(receiver);
    }
}
WORKER_SHIM(dispatch_source_cancel)

static uintptr_t shim_dispatch_source_get_handle(dispatch_source_t source) {
    process_source *watch = process_watch(source);
    if (watch) {
        return watch->handle;
    }
    uintptr_t handle;
    return darwin_host_file_source_handle(source, &handle) ? handle : dispatch_source_get_handle(source);
}
WORKER_SHIM(dispatch_source_get_handle)

static uintptr_t shim_dispatch_source_get_mask(dispatch_source_t source) {
    process_source *watch = process_watch(source);
    return watch ? (dispatch_source_testcancel(source) ? 0 : watch->mask) : dispatch_source_get_mask(source);
}
WORKER_SHIM(dispatch_source_get_mask)

typedef struct {
    unsigned long data;
    unsigned long status;
} extended_data;

extern size_t dispatch_source_get_extended_data(dispatch_source_t source, extended_data *data, size_t size);

static size_t shim_dispatch_source_get_extended_data(dispatch_source_t source, extended_data *data, size_t size) {
    size_t count = dispatch_source_get_extended_data(source, data, size);
    if (count >= sizeof(*data) && (data->data & NOTE_EXITSTATUS)) {
        process_source *watch = process_watch(source);
        if (watch) {
            data->status = watch->status;
        }
    }
    return count;
}
WORKER_SHIM(dispatch_source_get_extended_data)
