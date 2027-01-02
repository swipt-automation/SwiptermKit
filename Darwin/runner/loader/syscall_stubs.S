#include "runner/loader/syscall_hooks.h"
#include "shared/gate.h"

.text
.p2align 4
.globl _darwin_syscall_hook_stubs
.private_extern _darwin_syscall_hook_stubs
_darwin_syscall_hook_stubs:
.set hook_index, 0
.rept DARWIN_SYSCALL_HOOK_SLOTS
    movz x16, #hook_index
    b _darwin_syscall_hook_entry
    nop
    nop
.set hook_index, hook_index + 1
.endr

.p2align 2
.globl _darwin_syscall_hook_entry
.private_extern _darwin_syscall_hook_entry
_darwin_syscall_hook_entry:
    adrp x11, _darwin_syscall_slots@PAGE
    add x11, x11, _darwin_syscall_slots@PAGEOFF
    add x11, x11, x16, lsl #SYSCALL_SLOT_SHIFT

    adrp x10, _darwin_syscall_hooks_active@PAGE
    add x10, x10, _darwin_syscall_hooks_active@PAGEOFF
    ldarb w10, [x10]
    cbz w10, Lhook_raw

    adrp x10, _darwin_gate_key@PAGE
    ldr x10, [x10, _darwin_gate_key@PAGEOFF]
    cbz x10, Lhook_raw
    mrs x9, TPIDRRO_EL0
    and x9, x9, #0xfffffffffffffff8
    ldr x9, [x9, x10, lsl #3]
    cbz x9, Lhook_handler

    ldrb w10, [x9, #GATE_INSIDE]
    cbnz w10, Lhook_raw
    ldrb w10, [x9, #GATE_SERVES]
    cbnz w10, Lhook_raw
    ldr w10, [x9, #GATE_HOST_BYPASS]
    cbnz w10, Lhook_raw

Lhook_handler:
    ldr x17, [x11, #SYSCALL_SLOT_HANDLER]
    cbz x17, Lhook_raw
#if defined(__arm64e__)
    braaz x17
#else
    br x17
#endif

Lhook_raw:
    ldr x17, [x11, #SYSCALL_SLOT_TRAMPOLINE]
    cbnz x17, Lhook_trampoline
    ldr w16, [x11, #SYSCALL_SLOT_NUMBER]
    ldr w10, [x11, #SYSCALL_SLOT_CANCELABLE]
    cbnz w10, Lhook_raw_cancelable
    svc #0x80
    b.lo Lhook_raw_ok
    b _cerror_nocancel
Lhook_raw_cancelable:
    svc #0x80
    b.lo Lhook_raw_ok
    b _cerror
Lhook_raw_ok:
    ret

Lhook_trampoline:
#if defined(__arm64e__)
    braaz x17
#else
    br x17
#endif

// Mach trap -14 (_kernelrpc_mach_vm_protect_trap) in our own __TEXT so changing protection on libsystem_kernel pages
// never removes execute permission from the trap stub currently running.
.p2align 2
.globl _darwin_raw_mach_vm_protect
.private_extern _darwin_raw_mach_vm_protect
_darwin_raw_mach_vm_protect:
    movn x16, #13
    svc #0x80
    ret

// Dedicated 16 KiB page for relocated non-kernel trampolines, isolated from all executable code above.
.p2align 14
.globl _darwin_syscall_trampolines
.private_extern _darwin_syscall_trampolines
_darwin_syscall_trampolines:
    .fill 4096, 4, 0xd503201f

.subsections_via_symbols
