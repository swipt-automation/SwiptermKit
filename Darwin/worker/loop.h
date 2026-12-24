#pragma once

#include "shared/common.h"

typedef enum : int {
    LOOP_START,
    LOOP_REPLACE,
    LOOP_IDLE,
} loop_action;

// Leaves the program's stack for that of the worker.
[[noreturn]] void loop_continue(loop_action action);
[[noreturn]] void worker_switch_stack(uintptr_t stack, void (*function)(void *), void *argument);
