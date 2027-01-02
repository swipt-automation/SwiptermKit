#pragma once

#include "runner/shim.h"
#include "shared/common.h"

#include <mach/port.h>

struct mach_header;

// Shims that take the place of the runner's own ones in a worker.
#define WORKER_SHIM_AS(symbol, function)                                                                               \
    __attribute__((used, visibility("hidden"), section("__DATA_CONST,__worker_shims")))                                \
    const darwin_shim worker_shim_##symbol = {.name = #symbol, .address = (const void *)function};
#define WORKER_SHIM(symbol)                                                                                            \
    __attribute__((used, visibility("hidden"), section("__DATA_CONST,__worker_shims")))                                \
    const darwin_shim worker_shim_##symbol = {.name = #symbol, .address = (const void *)shim_##symbol};

#define WORKER_CALL_AS(symbol, function)                                                                               \
    DARWIN_CALL_RECORD(worker, "__DATA_CONST,__worker_shims", symbol, function, "call_")
#define WORKER_CALL_CANCELABLE_AS(symbol, function)                                                                    \
    DARWIN_CALL_RECORD(worker, "__DATA_CONST,__worker_shims", symbol, function, "cancel_")
#define WORKER_CALL(symbol)                                                                                            \
    DARWIN_ENTRY(shim_##symbol)                                                                                        \
    DARWIN_CALL_RECORD(worker, "__DATA_CONST,__worker_shims", symbol, shim_##symbol, "call_")
#define WORKER_CALL_CANCELABLE(symbol)                                                                                 \
    DARWIN_ENTRY_CANCELABLE(shim_##symbol)                                                                             \
    DARWIN_CALL_RECORD(worker, "__DATA_CONST,__worker_shims", symbol, shim_##symbol, "cancel_")

// Prepares what dyld would have done for a library that it knows.
void module_init(void);
bool runner_module_header(const struct mach_header *header);
bool runner_module_contains(const void *pointer);

extern mach_port_t worker_xpc_broker_port;
