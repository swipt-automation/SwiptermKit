#pragma once

#define DARWIN_SYSCALL_HOOK_SLOTS 192
#define DARWIN_SYSCALL_TRAMPOLINE_SLOTS 16
#define DARWIN_SYSCALL_TRAMPOLINE_STRIDE 128

// Offsets of darwin_syscall_slot for syscall_stubs.S.
#define SYSCALL_SLOT_HANDLER 0
#define SYSCALL_SLOT_TRAMPOLINE 8
#define SYSCALL_SLOT_TARGET 16
#define SYSCALL_SLOT_NUMBER 24
#define SYSCALL_SLOT_CANCELABLE 28
#define SYSCALL_SLOT_SIZE 32
#define SYSCALL_SLOT_SHIFT 5

#ifndef __ASSEMBLER__
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uintptr_t handler;
    uintptr_t trampoline;
    uintptr_t target;
    uint32_t syscall_num;
    uint32_t cancelable;
} darwin_syscall_slot;

extern _Atomic bool darwin_syscall_hooks_active;

int darwin_syscall_hooks_collect_pages(uintptr_t *pages, size_t capacity, size_t *count_out);
int darwin_syscall_hooks_install(bool pages_prepared, char **error_message);
int darwin_syscall_hooks_ensure(char **error_message);
// Whether the hooks do anything. They leave every call to the host otherwise.
void darwin_syscall_hooks_set_active(bool active);
#endif
