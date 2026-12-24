#pragma once

#include <errno.h>

typedef struct {
    const char *name;
    const void *address;
} darwin_shim;

#define DARWIN_SHIM_AS(symbol, function)                                                                               \
    __attribute__((used, visibility("hidden"), section("__DATA_CONST,__darwin_shims")))                                \
    const darwin_shim darwin_shim_##symbol = {#symbol, (const void *)function};
// Not in terms of DARWIN_SHIM_AS, so that a macro with the name of the symbol does not apply.
#define DARWIN_SHIM(symbol)                                                                                            \
    __attribute__((used, visibility("hidden"), section("__DATA_CONST,__darwin_shims")))                                \
    const darwin_shim darwin_shim_##symbol = {#symbol, (const void *)shim_##symbol};

static inline int shim_fail(int error) {
    errno = error;
    return -1;
}
