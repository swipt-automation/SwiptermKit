#pragma once

#define FORK_CONTEXT_SIZE 224

#define FORK_PLAIN 0
#define FORK_DAEMON 1
#define FORK_TERMINAL 2

#ifndef __ASSEMBLER__

#include "darwin_broker.h"
#include "shared/common.h"

// Lies on the stack of the thread that forks.
typedef struct {
    uint64_t registers[12];
    double vectors[8];
    uint64_t arguments[4];
    uint64_t kind;
    uint64_t state[3];
} fork_context;

static_assert(sizeof(fork_context) == FORK_CONTEXT_SIZE);

// Copies the parent into the arena and continues it. Returns an errno value on failure.
int fork_restore(darwin_assignment *assignment, char **error_message);

#endif
