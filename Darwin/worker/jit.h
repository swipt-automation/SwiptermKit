#pragma once

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Whether jit_mmap may succeed.
bool jit_available(void);
void *jit_mmap(size_t size);
// Whether every page of the range came from jit_mmap.
bool jit_contains(uintptr_t address, size_t size);
// Whether this process made the page executable, which outlasts jit_munmap.
bool jit_is_prepared(uintptr_t address);
void jit_clear(uintptr_t address, size_t size);
void jit_munmap(uintptr_t address, size_t size);
bool jit_write(uintptr_t address, const void *source, size_t size);

bool jit_handle_trap(ucontext_t *context);
bool jit_handle_fault(uintptr_t address, ucontext_t *context);

void jit_lock(void);
void jit_unlock(void);
