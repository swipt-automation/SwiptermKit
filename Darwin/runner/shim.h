#pragma once

#include <errno.h>

#include "shared/gate.h"

typedef struct {
    const char *name;
    const void *address;
    // Of a function of the kernel layer, for a caller that is there, and what is no cancellation point.
    const void *kernel;
    const void *plain;
} darwin_shim;

#define DARWIN_SHIM_AS(symbol, function)                                                                               \
    __attribute__((used, visibility("hidden"), section("__DATA_CONST,__darwin_shims")))                                \
    const darwin_shim darwin_shim_##symbol = {.name = #symbol, .address = (const void *)function};
// Not in terms of DARWIN_SHIM_AS, so that a macro with the name of the symbol does not apply.
#define DARWIN_SHIM(symbol)                                                                                            \
    __attribute__((used, visibility("hidden"), section("__DATA_CONST,__darwin_shims")))                                \
    const darwin_shim darwin_shim_##symbol = {.name = #symbol, .address = (const void *)shim_##symbol};

// For a cancellation point, with the function that is none.
#define DARWIN_SHIM_CANCELABLE(symbol, plain_)                                                                         \
    __attribute__((used, visibility("hidden"), section("__DATA_CONST,__darwin_shims")))                                \
    const darwin_shim darwin_shim_##symbol = {                                                                         \
        .name = #symbol, .address = (const void *)shim_##symbol, .plain = (const void *)plain_};

// The same for functions of the kernel layer, which need an entry. DARWIN_CALL makes it.
#define DARWIN_CALL_RECORD(prefix, section_, symbol, function, entry)                                                  \
    extern const char prefix##_entry_##symbol[] __asm__(entry #function);                                              \
    extern const char prefix##_plain_##symbol[] __asm__("call_" #function);                                            \
    __attribute__((used, visibility("hidden"), section(section_))) const darwin_shim prefix##_shim_##symbol = {        \
        #symbol, prefix##_entry_##symbol, (const void *)function, prefix##_plain_##symbol};
#define DARWIN_CALL_AS(symbol, function)                                                                               \
    DARWIN_CALL_RECORD(darwin, "__DATA_CONST,__darwin_shims", symbol, function, "call_")
#define DARWIN_CALL_CANCELABLE_AS(symbol, function)                                                                    \
    DARWIN_CALL_RECORD(darwin, "__DATA_CONST,__darwin_shims", symbol, function, "cancel_")
#define DARWIN_CALL(symbol)                                                                                            \
    DARWIN_ENTRY(shim_##symbol)                                                                                        \
    DARWIN_CALL_RECORD(darwin, "__DATA_CONST,__darwin_shims", symbol, shim_##symbol, "call_")
#define DARWIN_CALL_CANCELABLE(symbol)                                                                                 \
    DARWIN_ENTRY_CANCELABLE(shim_##symbol)                                                                             \
    DARWIN_CALL_RECORD(darwin, "__DATA_CONST,__darwin_shims", symbol, shim_##symbol, "cancel_")

// Finds what a program calls instead of a function of libSystem.
bool darwin_shim_lookup(const char *name, darwin_shim *shim);

static inline int shim_fail(int error) {
    errno = error;
    return -1;
}

static inline intptr_t shim_result(intptr_t result) {
    return result < 0 ? shim_fail((int)-result) : result;
}
