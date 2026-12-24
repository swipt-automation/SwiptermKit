.text
.p2align 2

.macro save_registers
    stp x19, x20, [x0]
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

// int worker_save(jmp_buf)
.globl _worker_save
_worker_save:
    save_registers
    mov w0, #0
    ret

// int worker_setjmp(jmp_buf)
.globl _worker_setjmp
_worker_setjmp:
    save_registers
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    bl _worker_save_mask
    ldp x29, x30, [sp], #16
    mov w0, #0
    ret

// int worker_sigsetjmp(sigjmp_buf, int)
.globl _worker_sigsetjmp
_worker_sigsetjmp:
    str w1, [x0, #192]
    cbz w1, _worker_save
    b _worker_setjmp

// void worker_siglongjmp(sigjmp_buf, int)
.globl _worker_siglongjmp
_worker_siglongjmp:
    ldr w9, [x0, #192]
    cbz w9, _worker_restore

// void worker_longjmp(jmp_buf, int)
.globl _worker_longjmp
_worker_longjmp:
    mov x19, x0
    mov w20, w1
    bl _worker_restore_mask
    mov x0, x19
    mov w1, w20

// void worker_restore(jmp_buf, int)
.globl _worker_restore
_worker_restore:
    ldp x19, x20, [x0]
    ldp x21, x22, [x0, #16]
    ldp x23, x24, [x0, #32]
    ldp x25, x26, [x0, #48]
    ldp x27, x28, [x0, #64]
    ldp x29, x30, [x0, #80]
    ldr x9, [x0, #96]
    ldp d8, d9, [x0, #104]
    ldp d10, d11, [x0, #120]
    ldp d12, d13, [x0, #136]
    ldp d14, d15, [x0, #152]
    mov sp, x9
    cmp w1, #0
    csinc w0, w1, wzr, ne
    ret
