#pragma once

#include <errno.h>

typedef struct {
    const char *name;
    const void *address;
} darwin_shim;

#define DARWIN_SHIM_AS(symbol, function)                                                                               \
    __attribute__((used, visibility("hidden"), section("__DATA_CONST,__darwin_shims")))                                \
    const darwin_shim darwin_shim_##symbol = {#symbol, (const void *)function};
#define DARWIN_SHIM(symbol) DARWIN_SHIM_AS(symbol, shim_##symbol)

static inline int shim_fail(int error) {
    errno = error;
    return -1;
}
