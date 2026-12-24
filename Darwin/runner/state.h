#pragma once

// How the runner keeps what belongs to its program. A worker runs several of them and copies them to other workers, so
// it has definitions of its own.
#ifdef DARWIN_WORKER
#include "worker/state.h"
#else
#define DARWIN_PROCESS_LOCAL
#define DARWIN_STATIC_BUFFER(name, size, member) static char name[size]
#define DARWIN_THREAD_BUFFER(name, size, member) static _Thread_local char name[size]
// Defines name_state(), which returns the variable of the calling thread.
#define DARWIN_THREAD_STATE(type, name)                                                                                \
    static type *name##_state(void) {                                                                                  \
        static _Thread_local type state;                                                                               \
        return &state;                                                                                                 \
    }
#endif
