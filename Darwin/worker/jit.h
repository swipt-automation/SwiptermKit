#pragma once

#include <mach/mach.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Whether jit_mmap may succeed.
bool jit_available(void);
// Maps zeros. The kernel only gets to know the memory as executable when something is written there.
void *jit_mmap(size_t size, size_t alignment, vm_prot_t protection, vm_prot_t maximum, bool map_jit);
// Whether every page of the range came from jit_mmap or jit_adopt.
bool jit_contains(uintptr_t address, size_t size);
// The same including what the program gave back, which nothing but jit_replace may map again.
bool jit_owns(uintptr_t address, size_t size);
// Whether something reserved memory.
bool jit_is_reserved(void);
// Whether the program has executable pages.
bool jit_is_used(void);
void jit_clear(uintptr_t address, size_t size);
// Maps zeros at pages for which jit_owns holds.
bool jit_replace(uintptr_t address, size_t size, vm_prot_t protection, vm_prot_t maximum);
// Changes what the program may do with such pages, or the most that it may.
kern_return_t jit_protect(uintptr_t address, size_t size, bool set_maximum, vm_prot_t protection);
// Makes other memory of the program executable, which keeps its contents. Returns an errno value.
int jit_adopt(uintptr_t address, size_t size, vm_prot_t protection, vm_prot_t maximum);
// Maps what the table has as code from files. Fails when one of the pages is executable already.
bool jit_map_signed_code(uintptr_t address, uintptr_t source, size_t size);
bool jit_write(uintptr_t address, const void *source, size_t size);
bool jit_copy(uintptr_t address, uintptr_t source, size_t size);
// Makes what a forked child got of such memory executable again, in the ranges that the parent could execute.
bool jit_inherit(const struct mach_vm_range *memory, size_t count);

// Keeps such memory as it is, since faults of threads that are suspended can still change it.
void jit_lock(void);
void jit_unlock(void);

// Has the debugger detach unless the program needed it by now.
void jit_detach(void);
// Makes no more code executable, and has the debugger detach, which would keep the faults of such pages.
void jit_disable(void);

// Receives the faults of such pages as soon as there are some. Returns whether it does.
bool jit_listen(void);
// Whether the system runs out of memory.
extern _Atomic bool jit_pressure;
bool jit_access(uintptr_t address, uint32_t syndrome, arm_thread_state64_t *state, thread_t thread,
                const void *vectors);
bool jit_handle_fault(uintptr_t address, ucontext_t *context);
