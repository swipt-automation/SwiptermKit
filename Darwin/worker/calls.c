#include "worker/calls.h"

#include "runner/runtime.h"
#include "shared/allocation.h"
#include "worker/control.h"
#include "worker/glue.h"
#include "worker/process.h"
#include "worker/shim.h"

#include <errno.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static calls_state *state(void) {
    return &worker_control->calls;
}

void calls_add_initializer(void *function, const uintptr_t arguments[5]) {
    calls_state *calls = state();
    if (calls->initializer_count % 64 == 0) {
        calls->initializers =
            runtime_realloc(calls->initializers, (calls->initializer_count + 64) * sizeof(*calls->initializers));
    }
    call_frame *frame = &calls->initializers[calls->initializer_count++];
    *frame = (call_frame){.function = function};
    memcpy(frame->arguments, arguments, sizeof(frame->arguments));
}

static bool next_exit_handler(call_frame *frame, const void *image) {
    os_unfair_lock_lock(&worker_control->libc.lock);
    exit_handler **link = &state()->exit_handlers;
    while (*link && image && (*link)->image != image) {
        link = &(*link)->next;
    }
    exit_handler *handler = *link;
    if (handler) {
        *link = handler->next;
        frame->function = handler->function;
        frame->arguments[0] = (uintptr_t)handler->argument;
    }
    os_unfair_lock_unlock(&worker_control->libc.lock);
    runtime_free(handler);
    return handler != nullptr;
}

void calls_next(call_frame *frame) {
    calls_state *calls = state();
    switch (calls->phase) {
    case CALLS_INITIALIZERS:
        if (calls->next_initializer < calls->initializer_count) {
            *frame = calls->initializers[calls->next_initializer++];
            return;
        }
        calls->phase = CALLS_MAIN;
        [[fallthrough]];
    case CALLS_MAIN:
        calls->phase = CALLS_MAIN_RETURNED;
        frame->function = calls->entry;
        memcpy(frame->arguments, calls->arguments, sizeof(frame->arguments));
        return;
    case CALLS_MAIN_RETURNED:
        calls->phase = CALLS_EXIT;
        calls->status = (int)frame->result;
        [[fallthrough]];
    case CALLS_EXIT:
        if (next_exit_handler(frame, nullptr)) {
            return;
        }
        fflush(nullptr);
        worker_exit(calls->status);
    }
}

void calls_reset(void) {
    memset(state(), 0, sizeof(*state()));
}

void guest_exit(int status) {
    state()->status = status;
    state()->phase = CALLS_EXIT;
    glue_calls();
}
WORKER_SHIM_AS(exit, guest_exit)

[[noreturn]] static void shim__exit(int status) {
    worker_exit(status);
}
WORKER_SHIM(_exit)
WORKER_SHIM_AS(_Exit, shim__exit)

static int add_handler(void (*function)(void *), void *argument, const void *image) {
    exit_handler *handler = runtime_malloc(sizeof(*handler));
    if (!handler) {
        return -1;
    }
    *handler = (exit_handler){.function = function, .argument = argument, .image = image};
    os_unfair_lock_lock(&worker_control->libc.lock);
    handler->next = state()->exit_handlers;
    state()->exit_handlers = handler;
    os_unfair_lock_unlock(&worker_control->libc.lock);
    return 0;
}

static int shim_atexit(void (*function)(void)) {
    return add_handler((void (*)(void *))function, nullptr, nullptr);
}
WORKER_SHIM(atexit)

static int shim___cxa_atexit(void (*function)(void *), void *argument, const void *image) {
    return add_handler(function, argument, image);
}
WORKER_SHIM(__cxa_atexit)

void worker_finalize_image(const void *image) {
    call_frame frame = {};
    while (next_exit_handler(&frame, image)) {
        ((void (*)(uintptr_t))frame.function)(frame.arguments[0]);
    }
}
WORKER_SHIM_AS(__cxa_finalize, worker_finalize_image)

// MARK: - Forks

static int shim_pthread_atfork(void (*prepare)(void), void (*parent)(void), void (*child)(void)) {
    atfork_handler *handler = runtime_malloc(sizeof(*handler));
    if (!handler) {
        return ENOMEM;
    }
    calls_state *calls = state();
    os_unfair_lock_lock(&worker_control->libc.lock);
    *handler = (atfork_handler){.prepare = prepare, .parent = parent, .child = child, .previous = calls->atfork_last};
    if (calls->atfork_last) {
        calls->atfork_last->next = handler;
    } else {
        calls->atfork_first = handler;
    }
    calls->atfork_last = handler;
    os_unfair_lock_unlock(&worker_control->libc.lock);
    return 0;
}
WORKER_SHIM(pthread_atfork)

void calls_atfork_prepare(void) {
    for (atfork_handler *handler = state()->atfork_last; handler; handler = handler->previous) {
        if (handler->prepare) {
            handler->prepare();
        }
    }
}

void calls_atfork_parent(void) {
    for (atfork_handler *handler = state()->atfork_first; handler; handler = handler->next) {
        if (handler->parent) {
            handler->parent();
        }
    }
}

void calls_atfork_child(void) {
    for (atfork_handler *handler = state()->atfork_first; handler; handler = handler->next) {
        if (handler->child) {
            handler->child();
        }
    }
}
