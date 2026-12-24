#include "worker/fork.h"

.text
.p2align 2

.macro entry name, kind
.globl \name
\name:
    mov x16, #\kind
    b fork_enter
.endm

entry _worker_fork, FORK_PLAIN
entry _worker_daemon, FORK_DAEMON
entry _worker_forkpty, FORK_TERMINAL

// The child continues here with a copy of the parent's stack, for which no frame of the runner may be needed.
fork_enter:
    sub sp, sp, #FORK_CONTEXT_SIZE
    stp x19, x20, [sp]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    stp x0, x1, [sp, #160]
    stp x2, x3, [sp, #176]
    str x16, [sp, #192]
    add x29, sp, #80
    mov x0, sp
    bl _fork_parent
    b fork_leave

// void worker_fork_resume(fork_context *)
.globl _worker_fork_resume
_worker_fork_resume:
    mov sp, x0
    add x29, sp, #80
    bl _fork_child

fork_leave:
    ldp x19, x20, [sp]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    add sp, sp, #FORK_CONTEXT_SIZE
    ret

// void worker_switch_stack(uintptr_t stack, void (*function)(void *), void *argument)
.globl _worker_switch_stack
_worker_switch_stack:
    mov sp, x0
    mov x29, #0
    mov x30, #0
    mov x0, x2
    blr x1
    brk #1
