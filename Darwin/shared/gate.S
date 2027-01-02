#include "shared/gate.h"

.text
.p2align 2

.macro load_gate gate, scratch
    adrp \scratch, _darwin_gate_key@PAGE
    ldr \scratch, [\scratch, _darwin_gate_key@PAGEOFF]
    mrs \gate, TPIDRRO_EL0
    and \gate, \gate, #0xfffffffffffffff8
    ldr \gate, [\gate, \scratch, lsl #3]
.endm

.macro push_call
    sub sp, sp, #112
    stp x29, x30, [sp]
    mov x29, sp
    stp x0, x1, [sp, #16]
    stp x2, x3, [sp, #32]
    stp x4, x5, [sp, #48]
    stp x6, x7, [sp, #64]
    stp x8, x16, [sp, #80]
    str x17, [sp, #96]
.endm

.macro pop_call
    ldp x0, x1, [sp, #16]
    ldp x2, x3, [sp, #32]
    ldp x4, x5, [sp, #48]
    ldp x6, x7, [sp, #64]
    ldp x8, x16, [sp, #80]
    ldr x17, [sp, #96]
    ldp x29, x30, [sp]
    add sp, sp, #112
.endm

// Branches if a signal, a cancellation or something to follow up came.
.macro leaves_slowly label
    ldr w10, [x9, #GATE_INTERRUPTED]
    tst w10, #0xffffff
    b.ne \label
.endm

// Both take the function in x16. Its arguments and what is on the stack stay in place.
_gate_call_cancelable_int32:
    orr x16, x16, #GATE_SIGNED_INT32
.globl _gate_call_cancelable
.private_extern _gate_call_cancelable
_gate_call_cancelable:
    mov w17, #1
    load_gate x9, x10
    cbz x9, create
    ldrb w10, [x9, #GATE_CANCELED]
    cbz w10, enter
    push_call
    mov x0, x9
    bl _gate_test_cancel
    pop_call
    b enter

_gate_call_int32:
    orr x16, x16, #GATE_SIGNED_INT32
.globl _gate_call
.private_extern _gate_call
_gate_call:
    mov w17, #0
enter:
    load_gate x9, x10
    cbz x9, create
    ldrb w10, [x9, #GATE_INSIDE]
    cbnz w10, nested
    mov w10, #1
    strb w10, [x9, #GATE_INSIDE]
    stp x0, x1, [x9]
    stp x2, x3, [x9, #16]
    stp x4, x5, [x9, #32]
    stp x6, x7, [x9, #48]
    stp x8, x16, [x9, #64]
    str x30, [x9, #GATE_RETURN]
    strb w17, [x9, #GATE_CANCELABLE]
    strb wzr, [x9, #GATE_RESTARTS]
    // darwin_gate_cancel only ends the wait of a thread that is here already.
    cbz w17, 2f
    ldrb w10, [x9, #GATE_CANCELED]
    cbz w10, 2f
    ldrb w10, [x9, #GATE_CANCEL_DISABLED]
    cbnz w10, 2f
    mov w10, #1
    strb w10, [x9, #GATE_INTERRUPTED + 1]
2:
    ldrb w10, [x9, #GATE_CLOSED]
    cbz w10, 1f
    push_call
    mov x0, x9
    bl _gate_park
    pop_call
1:
    bic x16, x16, #GATE_SIGNED_INT32
    blr x16
    load_gate x9, x10
    ldp x10, x30, [x9, #GATE_FUNCTION]
    // Assembly callers compare all of x0 against the -1 returned by libsystem_kernel before reading errno.
    tst x10, #GATE_SIGNED_INT32
    sxtw x10, w0
    csel x0, x10, x0, ne
    leaves_slowly leave
    ldrb w10, [x9, #GATE_RESTARTS]
    cbnz w10, leave
    strb wzr, [x9, #GATE_CANCELABLE]
    strb wzr, [x9, #GATE_INSIDE]
    leaves_slowly reenter
    ret
reenter:
    mov w10, #1
    strb w10, [x9, #GATE_INSIDE]
    strb wzr, [x9, #GATE_RESTARTS]
    strb wzr, [x9, #GATE_CANCELABLE]
leave:
    sub sp, sp, #128
    stp x29, x30, [sp]
    mov x29, sp
    stp x0, x1, [sp, #16]
    ldp x10, x11, [x9]
    stp x10, x11, [sp, #32]
    ldp x10, x11, [x9, #16]
    stp x10, x11, [sp, #48]
    ldp x10, x11, [x9, #32]
    stp x10, x11, [sp, #64]
    ldp x10, x11, [x9, #48]
    stp x10, x11, [sp, #80]
    ldp x10, x11, [x9, #64]
    stp x10, x11, [sp, #96]
    ldrb w10, [x9, #GATE_CANCELABLE]
    str x10, [sp, #112]
    mov x1, x0
    mov x0, x9
    bl _gate_finish
    cbnz w0, restart
    ldp x0, x1, [sp, #16]
    ldp x29, x30, [sp]
    add sp, sp, #128
    ret
restart:
    ldp x0, x1, [sp, #32]
    ldp x2, x3, [sp, #48]
    ldp x4, x5, [sp, #64]
    ldp x6, x7, [sp, #80]
    ldp x8, x16, [sp, #96]
    ldr x17, [sp, #112]
    ldp x29, x30, [sp]
    add sp, sp, #128
    b enter
create:
    push_call
    bl _gate_create
    pop_call
    cbz w17, enter
    b _gate_call_cancelable
nested:
    brk #0xda7e

#include "entries.inc"

// A signal or a cancellation that comes at an instruction before gate_wait_end continues at gate_wait_interrupted. The
// thread holds nothing up to gate_wait_closed, where it finds out whether it may go on.
.globl _gate_wait
.private_extern _gate_wait
_gate_wait:
    ldr x16, [sp]
    adrp x10, _darwin_gate_key@PAGE
    ldr x10, [x10, _darwin_gate_key@PAGEOFF]
    cbz x10, 1f
    load_gate x9, x10
    cbz x9, 1f
    // Traps leave the carry flag alone.
    cmn xzr, xzr
.globl _gate_wait_begin
.private_extern _gate_wait_begin
_gate_wait_begin:
    ldrh w10, [x9, #GATE_INTERRUPTED]
    cbnz w10, _gate_wait_interrupted
    svc #0x80
.globl _gate_wait_end
.private_extern _gate_wait_end
_gate_wait_end:
    b left
.globl _gate_wait_interrupted
.private_extern _gate_wait_interrupted
_gate_wait_interrupted:
    cmn xzr, xzr
    mov x0, #14
    tbnz w16, #31, left
    cmp xzr, xzr
    mov x0, #4
left:
    load_gate x9, x10
.globl _gate_wait_closed
.private_extern _gate_wait_closed
_gate_wait_closed:
    ldrb w10, [x9, #GATE_CLOSED]
    cbnz w10, park
    b.cs failed
    ret
park:
    mrs x10, nzcv
    stp x29, x30, [sp, #-48]!
    mov x29, sp
    stp x0, x1, [sp, #16]
    str x10, [sp, #32]
    mov x0, x9
    bl _gate_park
    ldr x10, [sp, #32]
    ldp x0, x1, [sp, #16]
    ldp x29, x30, [sp], #48
    msr nzcv, x10
    b.cs failed
    ret
1:
    cmn xzr, xzr
    svc #0x80
    b.cs failed
    ret
failed:
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    str x0, [sp, #16]
    bl ___error
    ldr w1, [sp, #16]
    str w1, [x0]
    mov x0, #-1
    ldp x29, x30, [sp], #32
    ret
