#pragma once

#include "shared/common.h"

#include <mach/mach.h>

// The parts of the arena that are at the same address in every worker for as long as it lives.
enum : uint64_t {
    ARENA_BASE = 0x7000000000,
    ARENA_SIZE = 0x180000000,
    // Needs the com.apple.developer.kernel.extended-virtual-addressing entitlement.
    ARENA_SIZE_EXTENDED = 0x1000000000,
    ARENA_FILE_SIZE = 1ull << 40,

    // Code and variables of the runner, which a forked child has already.
    ARENA_MODULE = ARENA_BASE,
    // Everything that describes the program, starting with the variables of the runner that do.
    ARENA_VARIABLES = ARENA_BASE + (16 << 20),
    ARENA_CONTROL = ARENA_BASE + (17 << 20),
    ARENA_STREAMS = ARENA_BASE + (30 << 20),
    // The mappings above this address belong to a program and go away with it.
    ARENA_PROGRAM = ARENA_BASE + (32 << 20),
    ARENA_IMAGE = ARENA_PROGRAM,
    ARENA_DATA_OFFSET = 0x80000000,
    ARENA_DATA_OFFSET_EXTENDED = 0x400000000,
};

static inline uint64_t arena_data_base(uint64_t size) {
    return ARENA_BASE + (size < ARENA_SIZE_EXTENDED ? ARENA_DATA_OFFSET : ARENA_DATA_OFFSET_EXTENDED);
}

// The module has a pointer to such a function in __DATA_CONST,__darwin_entry.
typedef void (*darwin_worker_entry)(mach_port_t bootstrap, size_t arena_size);
