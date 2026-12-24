#pragma once

#include "worker/control.h"

// Overrides the sections that worker/guest.h selects.
#define DARWIN_PROCESS_LOCAL __attribute__((section("__DATA,__data")))
#define DARWIN_STATIC_BUFFER(name, size, member)                                                                       \
    char *const name = worker_control->libc.member;                                                                    \
    static_assert(sizeof(worker_control->libc.member) >= (size))
#define DARWIN_THREAD_BUFFER(name, size, member)                                                                       \
    char *const name = thread_current()->member;                                                                       \
    static_assert(sizeof(thread_current()->member) >= (size))
#define DARWIN_THREAD_STATE(type, name)                                                                                \
    static type *name##_state(void) {                                                                                  \
        static_assert(sizeof(type) <= sizeof(thread_current()->name));                                                 \
        return (type *)thread_current()->name;                                                                         \
    }
