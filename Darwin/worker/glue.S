#include "worker/glue.h"

.text
.p2align 2

.globl _glue_signal
_glue_signal:
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    sub sp, sp, #SIGNAL_FRAME_SIZE
    mov x3, sp
    bl _signal_enter
    cbz w0, 1f
    ldp x16, x0, [sp]
    ldp x1, x2, [sp, #16]
    blr x16
    mov x0, sp
    bl _signal_leave
1:
    mov sp, x29
    ldp x29, x30, [sp], #16
    ret

.globl _glue_calls
_glue_calls:
    mov x29, #0
    mov x30, #0
    sub sp, sp, #CALL_FRAME_SIZE
    stp xzr, xzr, [sp, #48]
1:
    mov x0, sp
    bl _calls_next
    ldp x16, x0, [sp]
    ldp x1, x2, [sp, #16]
    ldp x3, x4, [sp, #32]
    blr x16
    str x0, [sp, #48]
    b 1b

.globl _glue_thread
_glue_thread:
    mov x29, #0
    mov x30, #0
    mov x16, x0
    mov x0, x1
    blr x16
    bl _thread_returned
    brk #1
