#pragma once

#include <mach/mach.h>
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
// Whether the program has executable pages. The caller holds the lock.
bool jit_is_used(void);
void jit_clear(uintptr_t address, size_t size);
void jit_munmap(uintptr_t address, size_t size);
// Fails when one of the pages is executable already.
bool jit_map_signed_code(uintptr_t address, uintptr_t source, size_t size);
bool jit_write(uintptr_t address, const void *source, size_t size);
// Makes what a forked child got of such memory executable again, in the ranges that the parent could execute.
bool jit_inherit(const struct mach_vm_range *memory, size_t count);

// Has the debugger detach unless the program needed it by now.
void jit_detach(void);

bool jit_listen(void);
bool jit_access(uintptr_t address, uint32_t syndrome, arm_thread_state64_t *state, thread_t thread,
                const void *vectors);
bool jit_handle_fault(uintptr_t address, ucontext_t *context);

void jit_lock(void);
void jit_unlock(void);
