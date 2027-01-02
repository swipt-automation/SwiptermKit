// A fault in here returns a copy_fault to the caller, so nothing in between touches the stack or x30. The stores have
// forms that the runtime can direct to another mapping of the memory for code.

.text
.p2align 4

.macro finish
    mov x0, #0
    mov x1, #0
    ret
.endm

.globl _copy_begin
.private_extern _copy_begin
_copy_begin:

.globl _copy_bytes
.private_extern _copy_bytes
_copy_bytes:
    subs x2, x2, #32
    b.lo 2f
1:
    ldp q0, q1, [x0], #32
    stp q0, q1, [x1], #32
    subs x2, x2, #32
    b.hs 1b
2:
    tbz x2, #4, 3f
    ldr q0, [x0], #16
    str q0, [x1], #16
3:
    tbz x2, #3, 4f
    ldr x8, [x0], #8
    str x8, [x1], #8
4:
    tbz x2, #2, 5f
    ldr w8, [x0], #4
    str w8, [x1], #4
5:
    tbz x2, #1, 6f
    ldrh w8, [x0], #2
    strh w8, [x1], #2
6:
    tbz x2, #0, 7f
    ldrb w8, [x0]
    strb w8, [x1]
7:
    finish

.globl _copy_zeros
.private_extern _copy_zeros
_copy_zeros:
    subs x1, x1, #16
    b.lo 2f
1:
    stp xzr, xzr, [x0], #16
    subs x1, x1, #16
    b.hs 1b
2:
    adds x1, x1, #16
    b.eq 4f
3:
    strb wzr, [x0], #1
    subs x1, x1, #1
    b.ne 3b
4:
    finish

.globl _copy_string
.private_extern _copy_string
_copy_string:
    cbz x2, 2f
1:
    ldrb w8, [x0], #1
    strb w8, [x1], #1
    cbz w8, 2f
    subs x2, x2, #1
    b.ne 1b
2:
    finish

.globl _copy_acquire
.private_extern _copy_acquire
_copy_acquire:
    cbz w2, 1f
    cmp w2, #2
    b.lo 2f
    b.eq 3f
    ldar x8, [x0]
    b 4f
1:
    ldarb w8, [x0]
    b 4f
2:
    ldarh w8, [x0]
    b 4f
3:
    ldar w8, [x0]
4:
    str x8, [x1]
    finish

.globl _copy_release
.private_extern _copy_release
_copy_release:
    cbz w2, 1f
    cmp w2, #2
    b.lo 2f
    b.eq 3f
    stlr x0, [x1]
    finish
1:
    stlrb w0, [x1]
    finish
2:
    stlrh w0, [x1]
    finish
3:
    stlr w0, [x1]
    finish

.globl _copy_end
.private_extern _copy_end
_copy_end:
