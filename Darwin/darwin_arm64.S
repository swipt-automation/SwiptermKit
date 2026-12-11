#if defined(__APPLE__) && defined(__aarch64__)

#include "../VMM/cpu/cpu_fast_layout.h"

// darwin_interp: the vcpu at 0, the top of the interpreter stack at 8.
#define INTERP_CPU 0
#define INTERP_STACK_TOP 8
#define CPU_X(n) ((n) * 8)
#define DARWIN_ENTRY_STUBS 4096
#define DARWIN_THUNKS 32768
#define DARWIN_ROUTES 2048

.text

// darwin_context: x19-x28 at 0, fp at 80, lr at 88, sp at 96, d8-d15 at 104.

.p2align 2
.globl _darwin_context_resume
_darwin_context_resume:
    ldp x19, x20, [x0, #0]
    ldp x21, x22, [x0, #16]
    ldp x23, x24, [x0, #32]
    ldp x25, x26, [x0, #48]
    ldp x27, x28, [x0, #64]
    ldp x29, x30, [x0, #80]
    ldr x2, [x0, #96]
    ldp d8, d9, [x0, #104]
    ldp d10, d11, [x0, #120]
    ldp d12, d13, [x0, #136]
    ldp d14, d15, [x0, #152]
    mov sp, x2
    mov x0, x1
    ret

.p2align 2
.globl _darwin_fork_entry
_darwin_fork_entry:
    sub sp, sp, #176
    stp x19, x20, [sp, #0]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    add x9, sp, #176
    str x9, [sp, #96]
    stp d8, d9, [sp, #104]
    stp d10, d11, [sp, #120]
    stp d12, d13, [sp, #136]
    stp d14, d15, [sp, #152]
    add x29, sp, #80
    mov x0, sp
    bl _darwin_fork_impl
    ldp x29, x30, [sp, #80]
    add sp, sp, #176
    ret

.p2align 2
.globl _darwin_enter_guest
_darwin_enter_guest:
    mov sp, x5
    mov x16, x0
    mov x0, x1
    mov x1, x2
    mov x2, x3
    mov x3, x4
    mov x29, #0
    mov x30, #0
    br x16

.p2align 2
.globl _darwin_call_switched
_darwin_call_switched:
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    // The callee-saved registers stay on the old stack, where collectors that scan suspended threads find them.
    stp x27, x28, [sp, #-16]!
    stp x25, x26, [sp, #-16]!
    stp x23, x24, [sp, #-16]!
    stp x21, x22, [sp, #-16]!
    stp x19, x20, [sp, #-16]!
    mov x9, sp
    mov sp, x2
    // The old stack pointer next to DARWIN_SWITCH_MARK.
    movz x10, #0x5753
    movk x10, #0x4843, lsl #16
    movk x10, #0x5354, lsl #32
    movk x10, #0x4857, lsl #48
    stp x9, x10, [sp, #-16]!
    mov x16, x0
    mov x0, x1
    blr x16
    ldr x9, [sp]
    add sp, x9, #80
    ldp x29, x30, [sp], #16
    ret

// darwin_host_call and darwin_guest_call: the return addresses of their calls are what the runtime signal handler finds
// in the frames of a host system call to know that the thread waits there for guest code.
.p2align 2
.globl _darwin_host_call
_darwin_host_call:
    .cfi_startproc
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    .cfi_def_cfa w29, 16
    .cfi_offset w30, -8
    .cfi_offset w29, -16
    mov x16, x0
    mov x0, x1
    blr x16
    .cfi_endproc
// A separate unwind entry, as no global label can be inside one; the frame is the same.
.globl _darwin_host_call_return
_darwin_host_call_return:
    .cfi_startproc
    .cfi_def_cfa w29, 16
    .cfi_offset w30, -8
    .cfi_offset w29, -16
    ldp x29, x30, [sp], #16
    ret
    .cfi_endproc

// Calls the function in x0 with the arguments in x1 to x7 moved down by one register.
.p2align 2
.globl _darwin_guest_call
_darwin_guest_call:
    .cfi_startproc
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    .cfi_def_cfa w29, 16
    .cfi_offset w30, -8
    .cfi_offset w29, -16
    mov x16, x0
    mov x0, x1
    mov x1, x2
    mov x2, x3
    mov x3, x4
    mov x4, x5
    mov x5, x6
    mov x6, x7
    blr x16
    .cfi_endproc
.globl _darwin_guest_call_return
_darwin_guest_call_return:
    .cfi_startproc
    .cfi_def_cfa w29, 16
    .cfi_offset w30, -8
    .cfi_offset w29, -16
    ldp x29, x30, [sp], #16
    ret
    .cfi_endproc

// Where threads that the runtime hooked return from the system call they waited in (attend_locked in
// darwin_thread.c): one entry per hook slot, which a call that the kernel restarts enters one instruction early. The
// entry saves every register, as the call left them, to a darwin_async_frame below the red zone of the code that made
// the call, and darwin_wait_returned resumes that code with all of them (or ends the thread).
.set WAIT_FRAME_SIZE, 800
.set WAIT_FRAME_SPAN, 128 + WAIT_FRAME_SIZE

// Each entry calls the common code, whose return address tells darwin_wait_returned the slot and the way in.
.p2align 6
.globl _darwin_wait_hooks
_darwin_wait_hooks:
.rept 512
    .balign 64
    b 1f
    sub sp, sp, #WAIT_FRAME_SPAN
    stp x0, x1, [sp, #0]
    str x30, [sp, #240]
    bl Lwait_hooked
1:
    sub sp, sp, #WAIT_FRAME_SPAN
    stp x0, x1, [sp, #0]
    str x30, [sp, #240]
    bl Lwait_hooked
.endr

Lwait_hooked:
    mov x0, x30
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x19, [sp, #144]
    stp x20, x21, [sp, #160]
    stp x22, x23, [sp, #176]
    stp x24, x25, [sp, #192]
    stp x26, x27, [sp, #208]
    stp x28, x29, [sp, #224]
    add x9, sp, #WAIT_FRAME_SPAN
    str x9, [sp, #248]
    mrs x9, nzcv
    str w9, [sp, #264]
    str wzr, [sp, #268]
    stp q0, q1, [sp, #272]
    stp q2, q3, [sp, #304]
    stp q4, q5, [sp, #336]
    stp q6, q7, [sp, #368]
    stp q8, q9, [sp, #400]
    stp q10, q11, [sp, #432]
    stp q12, q13, [sp, #464]
    stp q14, q15, [sp, #496]
    stp q16, q17, [sp, #528]
    stp q18, q19, [sp, #560]
    stp q20, q21, [sp, #592]
    stp q22, q23, [sp, #624]
    stp q24, q25, [sp, #656]
    stp q26, q27, [sp, #688]
    stp q28, q29, [sp, #720]
    stp q30, q31, [sp, #752]
    mrs x9, fpsr
    str w9, [sp, #784]
    mrs x9, fpcr
    str w9, [sp, #788]
    mov x1, sp
    add x29, sp, #232
    bl _darwin_wait_returned
    brk #1

// Resumes the code a darwin_async_frame (x0) holds, with every register but x17, which the jump takes. Only for
// threads that cannot take the runtime signal.
.p2align 2
.globl _darwin_wait_resume
_darwin_wait_resume:
    mov x17, x0
    ldp q0, q1, [x17, #272]
    ldp q2, q3, [x17, #304]
    ldp q4, q5, [x17, #336]
    ldp q6, q7, [x17, #368]
    ldp q8, q9, [x17, #400]
    ldp q10, q11, [x17, #432]
    ldp q12, q13, [x17, #464]
    ldp q14, q15, [x17, #496]
    ldp q16, q17, [x17, #528]
    ldp q18, q19, [x17, #560]
    ldp q20, q21, [x17, #592]
    ldp q22, q23, [x17, #624]
    ldp q24, q25, [x17, #656]
    ldp q26, q27, [x17, #688]
    ldp q28, q29, [x17, #720]
    ldp q30, q31, [x17, #752]
    ldr w16, [x17, #784]
    msr fpsr, x16
    ldr w16, [x17, #788]
    msr fpcr, x16
    ldr w16, [x17, #264]
    msr nzcv, x16
    ldp x0, x1, [x17, #0]
    ldp x2, x3, [x17, #16]
    ldp x4, x5, [x17, #32]
    ldp x6, x7, [x17, #48]
    ldp x8, x9, [x17, #64]
    ldp x10, x11, [x17, #80]
    ldp x12, x13, [x17, #96]
    ldp x14, x15, [x17, #112]
    ldp x18, x19, [x17, #144]
    ldp x20, x21, [x17, #160]
    ldp x22, x23, [x17, #176]
    ldp x24, x25, [x17, #192]
    ldp x26, x27, [x17, #208]
    ldp x28, x29, [x17, #224]
    ldr x30, [x17, #240]
    ldr x16, [x17, #248]
    mov sp, x16
    ldr x16, [x17, #128]
    ldr x17, [x17, #256]
    br x17

// Thread-local variable accessor installed in TLV descriptors. Returns the variable address in x0 and preserves
// every other register, as compiled TLV accesses expect.
.p2align 2
.globl _darwin_tlv_get_addr
_darwin_tlv_get_addr:
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    sub sp, sp, #656
    stp x1, x2, [sp, #0]
    stp x3, x4, [sp, #16]
    stp x5, x6, [sp, #32]
    stp x7, x8, [sp, #48]
    stp x9, x10, [sp, #64]
    stp x11, x12, [sp, #80]
    stp x13, x14, [sp, #96]
    stp x15, x16, [sp, #112]
    str x17, [sp, #128]
    stp q0, q1, [sp, #144]
    stp q2, q3, [sp, #176]
    stp q4, q5, [sp, #208]
    stp q6, q7, [sp, #240]
    stp q8, q9, [sp, #272]
    stp q10, q11, [sp, #304]
    stp q12, q13, [sp, #336]
    stp q14, q15, [sp, #368]
    stp q16, q17, [sp, #400]
    stp q18, q19, [sp, #432]
    stp q20, q21, [sp, #464]
    stp q22, q23, [sp, #496]
    stp q24, q25, [sp, #528]
    stp q26, q27, [sp, #560]
    stp q28, q29, [sp, #592]
    stp q30, q31, [sp, #624]
    ldr x1, [x29, #8]
    bl _darwin_tlv_address
    ldp x1, x2, [sp, #0]
    ldp x3, x4, [sp, #16]
    ldp x5, x6, [sp, #32]
    ldp x7, x8, [sp, #48]
    ldp x9, x10, [sp, #64]
    ldp x11, x12, [sp, #80]
    ldp x13, x14, [sp, #96]
    ldp x15, x16, [sp, #112]
    ldr x17, [sp, #128]
    ldp q0, q1, [sp, #144]
    ldp q2, q3, [sp, #176]
    ldp q4, q5, [sp, #208]
    ldp q6, q7, [sp, #240]
    ldp q8, q9, [sp, #272]
    ldp q10, q11, [sp, #304]
    ldp q12, q13, [sp, #336]
    ldp q14, q15, [sp, #368]
    ldp q16, q17, [sp, #400]
    ldp q18, q19, [sp, #432]
    ldp q20, q21, [sp, #464]
    ldp q22, q23, [sp, #496]
    ldp q24, q25, [sp, #528]
    ldp q26, q27, [sp, #560]
    ldp q28, q29, [sp, #592]
    ldp q30, q31, [sp, #624]
    add sp, sp, #656
    ldp x29, x30, [sp], #16
    ret

// Entered from the runtime signal handler with sp and x0 at a darwin_async_frame and lr at the interrupted pc.
.p2align 2
.globl _darwin_async_entry
_darwin_async_entry:
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    bl _darwin_async_deliver
    brk #1

// Guest jmp_buf: x19-x28 at 0, fp at 80, lr at 88, sp at 96, d8-d15 at 104; the signal mask follows at 168.
.macro SAVE_JMP_REGISTERS
    stp x19, x20, [x0, #0]
    stp x21, x22, [x0, #16]
    stp x23, x24, [x0, #32]
    stp x25, x26, [x0, #48]
    stp x27, x28, [x0, #64]
    stp x29, x30, [x0, #80]
    mov x9, sp
    str x9, [x0, #96]
    stp d8, d9, [x0, #104]
    stp d10, d11, [x0, #120]
    stp d12, d13, [x0, #136]
    stp d14, d15, [x0, #152]
.endm

.p2align 2
.globl _darwin_setjmp
_darwin_setjmp:
    SAVE_JMP_REGISTERS
    mov w1, #1
    b _darwin_jmp_save

.p2align 2
.globl _darwin__setjmp
_darwin__setjmp:
    SAVE_JMP_REGISTERS
    mov w1, #0
    b _darwin_jmp_save

.p2align 2
.globl _darwin_sigsetjmp
_darwin_sigsetjmp:
    SAVE_JMP_REGISTERS
    b _darwin_jmp_save

.p2align 2
.globl _darwin_longjmp
_darwin_longjmp:
    mov x19, x0
    mov x20, x1
    bl _darwin_jmp_restore
    cmp w20, #0
    csinc w0, w20, wzr, ne
    ldp x21, x22, [x19, #16]
    ldp x23, x24, [x19, #32]
    ldp x25, x26, [x19, #48]
    ldp x27, x28, [x19, #64]
    ldp x29, x30, [x19, #80]
    ldr x9, [x19, #96]
    ldp d8, d9, [x19, #104]
    ldp d10, d11, [x19, #120]
    ldp d12, d13, [x19, #136]
    ldp d14, d15, [x19, #152]
    ldp x19, x20, [x19, #0]
    mov sp, x9
    ret

// Entered from an entry stub with x16 at the stub's target function. Guest code calls
// runtime functions through entry stubs, so that a host thread of no process (a GCD worker, a host library callback)
// is adopted into the process it does the work of for the length of the call. Only x16 and x17 may be changed on the
// way to the target.
.p2align 2
.globl _darwin_shim_entry
_darwin_shim_entry:
    str x0, [sp, #-16]!
    mrs x17, tpidrro_el0
    and x17, x17, #~7
    adrp x0, _darwin_thread_key_slot@PAGE
    ldr x0, [x0, _darwin_thread_key_slot@PAGEOFF]
    ldr x17, [x17, x0, lsl #3]
    ldr x0, [sp], #16
    cbz x17, 1f
    ldr x16, [x16]
    br x16
1:
    // Saves the argument registers below the caller's stack, which the target still needs for arguments passed there.
    sub sp, sp, #224
    stp x0, x1, [sp, #0]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x16, [sp, #64]
    stp x29, x30, [sp, #80]
    stp q0, q1, [sp, #96]
    stp q2, q3, [sp, #128]
    stp q4, q5, [sp, #160]
    stp q6, q7, [sp, #192]
    add x29, sp, #80
    mov x0, x30
    ldr x1, [sp, #80]
    bl _darwin_adopt_enter
    mov x17, x0
    ldp x0, x1, [sp, #0]
    ldp x2, x3, [sp, #16]
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x16, [sp, #64]
    ldp x29, x30, [sp, #80]
    ldp q0, q1, [sp, #96]
    ldp q2, q3, [sp, #128]
    ldp q4, q5, [sp, #160]
    ldp q6, q7, [sp, #192]
    add sp, sp, #224
    ldr x16, [x16]
    cbz x17, 2f
    adr x30, Lshim_return
2:
    br x16

// The return address of an adopted call: releases the adoption and returns to the guest caller.
.p2align 2
Lshim_return:
    sub sp, sp, #160
    stp x0, x1, [sp, #0]
    stp x2, x3, [sp, #16]
    stp x29, x30, [sp, #32]
    str x8, [sp, #48]
    stp q0, q1, [sp, #64]
    stp q2, q3, [sp, #96]
    add x29, sp, #32
    bl _darwin_adopt_leave
    mov x30, x0
    ldp x0, x1, [sp, #0]
    ldp x2, x3, [sp, #16]
    ldr x29, [sp, #32]
    ldr x8, [sp, #48]
    ldp q0, q1, [sp, #64]
    ldp q2, q3, [sp, #96]
    add sp, sp, #160
    ret

// DispatchQueue.init(label:qos:attributes:autoreleaseFrequency:target:) of libswiftDispatch for guests. The label is
// in x0 and x1, the resilient qos, attributes and frequency are passed by address in x2 to x4, and the target in x5. A
// nil target becomes the root queue of the process, passed owned as initializer arguments are.
.p2align 2
.globl _darwin_overlay_queue_init
_darwin_overlay_queue_init:
    cbnz x5, 1f
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    sub sp, sp, #48
    stp x0, x1, [sp, #0]
    stp x2, x3, [sp, #16]
    stp x4, x8, [sp, #32]
    bl _darwin_overlay_default_target
    mov x5, x0
    ldp x0, x1, [sp, #0]
    ldp x2, x3, [sp, #16]
    ldp x4, x8, [sp, #32]
    add sp, sp, #48
    ldp x29, x30, [sp], #16
1:
    adrp x16, _darwin_overlay_queue_init_original@PAGE
    ldr x16, [x16, _darwin_overlay_queue_init_original@PAGEOFF]
    br x16

// swift_task_create for guests: the initial serial executor among the task options (x1) that is the host main queue
// becomes the main queue of the process before the original runs with the arguments in x0 to x4.
.p2align 2
.globl _darwin_guest_task_create
_darwin_guest_task_create:
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    sub sp, sp, #48
    stp x0, x1, [sp, #0]
    stp x2, x3, [sp, #16]
    stp x4, x8, [sp, #32]
    mov x0, x1
    bl _darwin_task_options_for_guest
    ldp x0, x1, [sp, #0]
    ldp x2, x3, [sp, #16]
    ldp x4, x8, [sp, #32]
    add sp, sp, #48
    ldp x29, x30, [sp], #16
    adrp x16, _darwin_task_create_original@PAGE
    ldr x16, [x16, _darwin_task_create_original@PAGEOFF]
    br x16

// swift_task_switch for guests, an async function with its context in x22 and the resume function in x0: a switch to
// the host main executor (the executor in x1 and x2) switches to the main executor of the process the resume function
// belongs to.
.p2align 2
.globl _darwin_guest_task_switch
_darwin_guest_task_switch:
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    sub sp, sp, #48
    stp x0, x8, [sp, #0]
    mov x3, x0
    mov x0, x1
    mov x1, x2
    mov x2, x3
    bl _darwin_executor_for_guest
    mov x2, x1
    mov x1, x0
    ldp x0, x8, [sp, #0]
    add sp, sp, #48
    ldp x29, x30, [sp], #16
    adrp x16, _darwin_task_switch_original@PAGE
    ldr x16, [x16, _darwin_task_switch_original@PAGEOFF]
    br x16

// MARK: - Interpreter

// Loads the darwin_interp of the current host thread into \dst, using \tmp; zero when the thread has none yet.
.macro INTERP_LOAD dst, tmp
    mrs \dst, tpidrro_el0
    and \dst, \dst, #~7
    adrp \tmp, _darwin_interp_key_slot@PAGE
    ldr \tmp, [\tmp, _darwin_interp_key_slot@PAGEOFF]
    ldr \dst, [\dst, \tmp, lsl #3]
.endm

.macro STORE_V cpu, tmp
    add \tmp, \cpu, #CPU_V
    stp q0, q1, [\tmp, #0]
    stp q2, q3, [\tmp, #32]
    stp q4, q5, [\tmp, #64]
    stp q6, q7, [\tmp, #96]
    stp q8, q9, [\tmp, #128]
    stp q10, q11, [\tmp, #160]
    stp q12, q13, [\tmp, #192]
    stp q14, q15, [\tmp, #224]
    stp q16, q17, [\tmp, #256]
    stp q18, q19, [\tmp, #288]
    stp q20, q21, [\tmp, #320]
    stp q22, q23, [\tmp, #352]
    stp q24, q25, [\tmp, #384]
    stp q26, q27, [\tmp, #416]
    stp q28, q29, [\tmp, #448]
    stp q30, q31, [\tmp, #480]
.endm

.macro LOAD_V cpu, tmp
    add \tmp, \cpu, #CPU_V
    ldp q0, q1, [\tmp, #0]
    ldp q2, q3, [\tmp, #32]
    ldp q4, q5, [\tmp, #64]
    ldp q6, q7, [\tmp, #96]
    ldp q8, q9, [\tmp, #128]
    ldp q10, q11, [\tmp, #160]
    ldp q12, q13, [\tmp, #192]
    ldp q14, q15, [\tmp, #224]
    ldp q16, q17, [\tmp, #256]
    ldp q18, q19, [\tmp, #288]
    ldp q20, q21, [\tmp, #320]
    ldp q22, q23, [\tmp, #352]
    ldp q24, q25, [\tmp, #384]
    ldp q26, q27, [\tmp, #416]
    ldp q28, q29, [\tmp, #448]
    ldp q30, q31, [\tmp, #480]
.endm

// Keeps every register but x16, x17 and the flags across a call of darwin_interp_current, below sp, which only the
// caller's own frames lie above. Leaves the darwin_interp in x17.
.macro INTERP_CREATE
    sub sp, sp, #672
    stp x0, x1, [sp, #0]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x30, [sp, #128]
    mrs x0, nzcv
    stp x0, x29, [sp, #144]
    stp q0, q1, [sp, #160]
    stp q2, q3, [sp, #192]
    stp q4, q5, [sp, #224]
    stp q6, q7, [sp, #256]
    stp q8, q9, [sp, #288]
    stp q10, q11, [sp, #320]
    stp q12, q13, [sp, #352]
    stp q14, q15, [sp, #384]
    stp q16, q17, [sp, #416]
    stp q18, q19, [sp, #448]
    stp q20, q21, [sp, #480]
    stp q22, q23, [sp, #512]
    stp q24, q25, [sp, #544]
    stp q26, q27, [sp, #576]
    stp q28, q29, [sp, #608]
    stp q30, q31, [sp, #640]
    bl _darwin_interp_current
    mov x17, x0
    ldp x0, x29, [sp, #144]
    msr nzcv, x0
    ldp x0, x1, [sp, #0]
    ldp x2, x3, [sp, #16]
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x9, [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldp x16, x30, [sp, #128]
    ldp q0, q1, [sp, #160]
    ldp q2, q3, [sp, #192]
    ldp q4, q5, [sp, #224]
    ldp q6, q7, [sp, #256]
    ldp q8, q9, [sp, #288]
    ldp q10, q11, [sp, #320]
    ldp q12, q13, [sp, #352]
    ldp q14, q15, [sp, #384]
    ldp q16, q17, [sp, #416]
    ldp q18, q19, [sp, #448]
    ldp q20, q21, [sp, #480]
    ldp q22, q23, [sp, #512]
    ldp q24, q25, [sp, #544]
    ldp q26, q27, [sp, #576]
    ldp q28, q29, [sp, #608]
    ldp q30, q31, [sp, #640]
    add sp, sp, #672
.endm

// Host code calls the guest function at x16 (a thunk loaded it): the registers become the guest state and the
// interpreter runs from x16, until the guest code returns to the host caller in x30.
.p2align 2
.globl _darwin_interp_enter
_darwin_interp_enter:
    INTERP_LOAD x17, x9
    cbnz x17, 1f
    INTERP_CREATE
1:
    ldr x17, [x17, #INTERP_CPU]
    stp x0, x1, [x17, #CPU_X(0)]
    stp x2, x3, [x17, #CPU_X(2)]
    stp x4, x5, [x17, #CPU_X(4)]
    stp x6, x7, [x17, #CPU_X(6)]
    stp x8, x9, [x17, #CPU_X(8)]
    stp x10, x11, [x17, #CPU_X(10)]
    stp x12, x13, [x17, #CPU_X(12)]
    stp x14, x15, [x17, #CPU_X(14)]
    stp x18, x19, [x17, #CPU_X(18)]
    stp x20, x21, [x17, #CPU_X(20)]
    stp x22, x23, [x17, #CPU_X(22)]
    stp x24, x25, [x17, #CPU_X(24)]
    stp x26, x27, [x17, #CPU_X(26)]
    stp x28, x29, [x17, #CPU_X(28)]
    str x30, [x17, #CPU_X(30)]
    str x16, [x17, #CPU_PC]
    mov x0, sp
    str x0, [x17, #CPU_SP]
    mrs x0, nzcv
    str w0, [x17, #CPU_NZCV]
    STORE_V x17, x0
    INTERP_LOAD x0, x9
    b _darwin_interp_launch

// The return address of native calls that interpreted code makes is the instruction after the nop: x29 points at the
// call's frame record in the thread's shadow area, {guest x29, guest return address, guest sp}, which unwinders and
// frame walkers follow back into the guest frames. The callee's results and callee-saved registers become the guest
// state again.
.p2align 2
.globl _darwin_interp_return_frame
_darwin_interp_return_frame:
    .cfi_startproc
    // CFA = [x29 + 16]; x29 at [x29]; x30 at [x29 + 8].
    .cfi_escape 0x0f, 0x03, 0x8d, 0x10, 0x06
    .cfi_escape 0x10, 0x1d, 0x02, 0x8d, 0x00
    .cfi_escape 0x10, 0x1e, 0x02, 0x8d, 0x08
    nop
    INTERP_LOAD x17, x16
    cbnz x17, 1f
    INTERP_CREATE
1:
    ldr x16, [x17, #INTERP_CPU]
    stp x0, x1, [x16, #CPU_X(0)]
    stp x2, x3, [x16, #CPU_X(2)]
    stp x4, x5, [x16, #CPU_X(4)]
    stp x6, x7, [x16, #CPU_X(6)]
    stp x8, x9, [x16, #CPU_X(8)]
    stp x10, x11, [x16, #CPU_X(10)]
    stp x12, x13, [x16, #CPU_X(12)]
    stp x14, x15, [x16, #CPU_X(14)]
    stp x18, x19, [x16, #CPU_X(18)]
    stp x20, x21, [x16, #CPU_X(20)]
    stp x22, x23, [x16, #CPU_X(22)]
    stp x24, x25, [x16, #CPU_X(24)]
    stp x26, x27, [x16, #CPU_X(26)]
    str x28, [x16, #CPU_X(28)]
    mrs x0, nzcv
    str w0, [x16, #CPU_NZCV]
    STORE_V x16, x0
    ldp x0, x1, [x29]
    ldr x2, [x29, #16]
    stp x0, x1, [x16, #CPU_X(29)]
    str x1, [x16, #CPU_PC]
    str x2, [x16, #CPU_SP]
    mov x0, x17
    mov x1, x29
    ldr x9, [x17, #INTERP_STACK_TOP]
    mov sp, x9
    mov x29, #0
    mov x30, #0
    b _darwin_interp_returned
    .cfi_endproc

// darwin_interp_launch(interp): runs the interpreter on its own stack from the guest state in its vcpu.
.p2align 2
.globl _darwin_interp_launch
_darwin_interp_launch:
    ldr x9, [x0, #INTERP_STACK_TOP]
    mov sp, x9
    mov x29, #0
    mov x30, #0
    b _darwin_interp_run

// darwin_interp_transfer(cpu, target, fp, lr): continues the guest state of `cpu` natively at `target`, with x29
// and x30 as given.
.p2align 2
.globl _darwin_interp_transfer
_darwin_interp_transfer:
    mov x16, x1
    mov x29, x2
    mov x30, x3
    ldr x9, [x0, #CPU_SP]
    mov sp, x9
    ldr w9, [x0, #CPU_NZCV]
    msr nzcv, x9
    LOAD_V x0, x9
    ldp x19, x20, [x0, #CPU_X(19)]
    ldp x21, x22, [x0, #CPU_X(21)]
    ldp x23, x24, [x0, #CPU_X(23)]
    ldp x25, x26, [x0, #CPU_X(25)]
    ldp x27, x28, [x0, #CPU_X(27)]
    ldr x17, [x0, #CPU_X(17)]
    ldp x2, x3, [x0, #CPU_X(2)]
    ldp x4, x5, [x0, #CPU_X(4)]
    ldp x6, x7, [x0, #CPU_X(6)]
    ldp x8, x9, [x0, #CPU_X(8)]
    ldp x10, x11, [x0, #CPU_X(10)]
    ldp x12, x13, [x0, #CPU_X(12)]
    ldp x14, x15, [x0, #CPU_X(14)]
    ldp x0, x1, [x0, #CPU_X(0)]
    br x16

// darwin_interp_call(sp, function, argument, lr, fp): calls `function` with `argument` on the stack at `sp`, as if
// from `lr` with the frame `fp`. `function` does not return.
.p2align 2
.globl _darwin_interp_call
_darwin_interp_call:
    mov sp, x0
    mov x16, x1
    mov x0, x2
    mov x30, x3
    mov x29, x4
    br x16

// Thunks: host code calls guest function i through thunk i, which enters the interpreter at darwin_thunk_targets[i].
.p2align 3
.globl _darwin_thunks
_darwin_thunks:
.set thunk_index, 0
.rept DARWIN_THUNKS
    movz x16, #thunk_index
    b Lthunk_common
.set thunk_index, thunk_index + 1
.endr
Lthunk_common:
    adrp x17, _darwin_thunk_targets@PAGE
    add x17, x17, _darwin_thunk_targets@PAGEOFF
    ldr x16, [x17, x16, lsl #3]
    b _darwin_interp_enter

// Entry stubs: guest code calls runtime function i through stub i, which enters darwin_shim_entry with x16 at
// darwin_entry_targets[i].
.p2align 3
.globl _darwin_entry_stubs
_darwin_entry_stubs:
.set entry_index, 0
.rept DARWIN_ENTRY_STUBS
    movz x16, #entry_index
    b Lentry_common
.set entry_index, entry_index + 1
.endr
Lentry_common:
    adrp x17, _darwin_entry_targets@PAGE
    add x17, x17, _darwin_entry_targets@PAGEOFF
    add x16, x17, x16, lsl #3
    b _darwin_shim_entry

// Routes: libobjc calls routed method i through route stub i, which goes to darwin_route_originals[i] on a thread of no
// process and otherwise to what darwin_route_target picks for the caller, with the arguments of the message intact.
.p2align 3
.globl _darwin_route_stubs
_darwin_route_stubs:
.set route_index, 0
.rept DARWIN_ROUTES
    movz x16, #route_index
    b Lroute_common
.set route_index, route_index + 1
.endr
Lroute_common:
    str x0, [sp, #-16]!
    mrs x17, tpidrro_el0
    and x17, x17, #~7
    adrp x0, _darwin_thread_key_slot@PAGE
    ldr x0, [x0, _darwin_thread_key_slot@PAGEOFF]
    ldr x17, [x17, x0, lsl #3]
    ldr x0, [sp], #16
    cbnz x17, 1f
    adrp x17, _darwin_route_originals@PAGE
    add x17, x17, _darwin_route_originals@PAGEOFF
    ldr x16, [x17, x16, lsl #3]
    br x16
1:
    sub sp, sp, #224
    stp x0, x1, [sp, #0]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    str x8, [sp, #64]
    stp x29, x30, [sp, #80]
    stp q0, q1, [sp, #96]
    stp q2, q3, [sp, #128]
    stp q4, q5, [sp, #160]
    stp q6, q7, [sp, #192]
    add x29, sp, #80
    mov x0, x16
    mov x1, x30
    bl _darwin_route_target
    mov x16, x0
    ldp x0, x1, [sp, #0]
    ldp x2, x3, [sp, #16]
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldr x8, [sp, #64]
    ldp x29, x30, [sp, #80]
    ldp q0, q1, [sp, #96]
    ldp q2, q3, [sp, #128]
    ldp q4, q5, [sp, #160]
    ldp q6, q7, [sp, #192]
    add sp, sp, #224
    br x16

.subsections_via_symbols

#endif
