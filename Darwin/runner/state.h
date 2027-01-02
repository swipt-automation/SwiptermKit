#pragma once

// How the runner keeps what belongs to its program. A worker runs several of them and copies them to other workers, so
// it has definitions of its own.
#ifdef DARWIN_WORKER
#include "worker/state.h"
#else
#include "shared/common.h"

#include <limits.h>

// Not made of thread-local variables, which dyld allocates with the malloc(3) of the program.
typedef struct {
    _Alignas(16) uint8_t records[8192];
    _Alignas(16) uint8_t shells[PATH_MAX + 32];
    _Alignas(16) uint8_t failure[PATH_MAX + 256];
    _Alignas(16) uint8_t loader_depth[16];
    _Alignas(16) uint8_t last_opened[16];
    _Alignas(16) uint8_t host_failure[PATH_MAX + 256];
    char crypt_result[512];
    char login[256];
} darwin_thread_state;

darwin_thread_state *darwin_state_current(void);

#define DARWIN_PROCESS_LOCAL
#define DARWIN_STATIC_BUFFER(name, size, member) static char name[size]
#define DARWIN_THREAD_BUFFER(name, size, member)                                                                       \
    char *const name = darwin_state_current()->member;                                                                 \
    static_assert(sizeof(darwin_state_current()->member) >= (size))
// Defines name_state(), which returns the variable of the calling thread.
#define DARWIN_THREAD_STATE(type, name)                                                                                \
    static type *name##_state(void) {                                                                                  \
        static_assert(sizeof(type) <= sizeof(darwin_state_current()->name));                                           \
        return (type *)darwin_state_current()->name;                                                                   \
    }
#endif
