#pragma once

#include "runner/shim.h"
#include "shared/common.h"

#include <mach/port.h>

struct mach_header;

// Shims that take the place of the runner's own ones in a worker.
#define WORKER_SHIM_AS(symbol, function)                                                                               \
    __attribute__((used, visibility("hidden"), section("__DATA_CONST,__worker_shims")))                                \
    const darwin_shim worker_shim_##symbol = {#symbol, (const void *)function};
#define WORKER_SHIM(symbol)                                                                                            \
    __attribute__((used, visibility("hidden"), section("__DATA_CONST,__worker_shims")))                                \
    const darwin_shim worker_shim_##symbol = {#symbol, (const void *)shim_##symbol};

// Prepares what dyld would have done for a library that it knows.
void module_init(void);
bool worker_symbol(const char *name, uintptr_t *address);
bool runner_module_header(const struct mach_header *header);
bool runner_module_contains(const void *pointer);

extern mach_port_t worker_xpc_broker_port;
