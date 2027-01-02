#include "runner/system/jit.h"

#include "runner/filesystem/vfd.h"
#include "runner/shim.h"
#include "runner/state.h"
#include "shared/mach_vm_compat.h"
#include "shared/region.h"

#include <mach/mach.h>
#include <sys/mman.h>

// iOS rejects MAP_JIT even with dynamic-codesigning and drops PROT_EXEC from mappings that are also writable, but
// dirty anonymous pages can move between writable and executable.

enum {
    JIT_TAG = VM_MEMORY_JAVASCRIPT_JIT_EXECUTABLE_ALLOCATOR,
    WRITE_EXECUTE = PROT_WRITE | PROT_EXEC,
    INSTRUCTION_ABORT = 0x20,
    DATA_ABORT = 0x24,
    DATA_ABORT_WRITE = 1 << 6,
};

static bool jit_protection(uintptr_t address, int *protection) {
    darwin_region region;
    if (darwin_region_at(address, &region) != KERN_SUCCESS || region.info.user_tag != JIT_TAG) {
        return false;
    }
    *protection = region.info.protection;
    return true;
}

bool darwin_jit_fault(const ucontext_t *context) {
    const _STRUCT_ARM_EXCEPTION_STATE64 *exception = &context->uc_mcontext->__es;
    unsigned class = exception->__esr >> 26;
    uintptr_t address;
    int wanted;
    if (class == INSTRUCTION_ABORT) {
        address = context->uc_mcontext->__ss.__pc;
        wanted = PROT_READ | PROT_EXEC;
    } else if (class == DATA_ABORT && (exception->__esr & DATA_ABORT_WRITE) != 0) {
        address = exception->__far;
        wanted = PROT_READ | PROT_WRITE;
    } else {
        return false;
    }
    int protection;
    if (!jit_protection(address, &protection)) {
        return false;
    }
    if (protection == wanted) {
        return true;
    }
    void *page = (void *)(address & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1));
    if (protection != (wanted ^ WRITE_EXECUTE) || mprotect(page, DARWIN_PAGE_SIZE, wanted) != 0) {
        return false;
    }
    return true;
}

void *darwin_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset) {
    if ((flags & MAP_ANON) == 0 && fd >= 0 && darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_mmap(address, size, protection, flags, fd, offset);
    }
    if ((flags & MAP_JIT) != 0) {
        flags &= ~MAP_JIT;
        fd = VM_MAKE_TAG(JIT_TAG);
        if ((protection & WRITE_EXECUTE) == WRITE_EXECUTE) {
            protection &= ~PROT_EXEC;
        }
    }
    return darwin_vfd_map_host(address, size, protection, flags, fd, offset);
}
DARWIN_ENTRY(darwin_mmap)

void *darwin_mmap_code(void *address, size_t size, int protection, int flags, int fd, off_t offset) {
    return darwin_vfd_map_host(address, size, protection, MAP_PRIVATE | (flags & MAP_FIXED), fd, offset);
}
DARWIN_ENTRY(darwin_mmap_code)

static int shim_mprotect(void *address, size_t size, int protection) {
    int current;
    if ((protection & WRITE_EXECUTE) == WRITE_EXECUTE && jit_protection((uintptr_t)address, &current)) {
        protection &= ~PROT_EXEC;
    }
    kern_return_t result;
    if ((uintptr_t)address % DARWIN_PAGE_SIZE == 0 &&
        darwin_vfd_protect((uintptr_t)address, size, false, protection, &result)) {
        return result == KERN_SUCCESS ? 0 : shim_fail(result == KERN_PROTECTION_FAILURE ? EACCES : ENOMEM);
    }
    return mprotect(address, size, protection);
}
DARWIN_CALL(mprotect)

static kern_return_t shim_mach_vm_protect(vm_map_t task, mach_vm_address_t address, mach_vm_size_t size,
                                          boolean_t set_maximum, vm_prot_t protection) {
    kern_return_t result;
    if (task == mach_task_self() && darwin_vfd_protect(address, size, set_maximum, protection, &result)) {
        return result;
    }
    return mach_vm_protect(task, address, size, set_maximum, protection);
}
DARWIN_CALL(mach_vm_protect)
DARWIN_CALL_AS(vm_protect, shim_mach_vm_protect)
DARWIN_CALL_AS(_kernelrpc_mach_vm_protect_trap, shim_mach_vm_protect)

static int shim_pthread_jit_write_protect_supported_np(void) {
    return 1;
}
DARWIN_CALL(pthread_jit_write_protect_supported_np)

static void shim_pthread_jit_write_protect_np(int enabled) {
    (void)enabled;
}
DARWIN_CALL(pthread_jit_write_protect_np)
