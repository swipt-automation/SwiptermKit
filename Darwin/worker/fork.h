#pragma once

#define FORK_CONTEXT_SIZE 240

#define FORK_PLAIN 0
#define FORK_DAEMON 1
#define FORK_TERMINAL 2
// Runs no handlers of pthread_atfork(3).
#define FORK_RAW 3

#ifndef __ASSEMBLER__

#include "darwin_broker.h"
#include "shared/common.h"

#include <fenv.h>
#include <signal.h>

// Lies on the stack of the thread that forks.
typedef struct {
    uint64_t registers[12];
    double vectors[8];
    uint64_t arguments[4];
    uint64_t kind;
    uint64_t state[2];
    // What the thread continues with in either process.
    fenv_t environment;
    sigset_t mask;
    int error;
} fork_context;

static_assert(sizeof(fork_context) == FORK_CONTEXT_SIZE);

// Copies the process to another worker, whose fork_restore continues with the context. What is above the kernel layer
// must be consistent already. Returns an errno value.
int fork_copy(const fork_context *context, uint32_t loader_depth, pid_t *process);
// Copies the parent into the arena and continues it. Returns an errno value on failure.
int fork_restore(darwin_assignment *assignment, char **error_message);

#endif
