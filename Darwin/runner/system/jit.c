#include "runner/system/jit.h"

#include "runner/shim.h"
#include "runner/state.h"

#include <mach/mach.h>
#include <pthread.h>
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
    vm_address_t start = address;
    vm_size_t size;
    natural_t depth = 0;
    vm_region_submap_short_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
    if (vm_region_recurse_64(mach_task_self(), &start, &size, &depth, (vm_region_recurse_info_t)&info, &count) !=
            KERN_SUCCESS ||
        start > address || info.user_tag != JIT_TAG) {
        return false;
    }
    *protection = info.protection;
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
#ifdef DARWIN_WORKER
    if ((wanted & PROT_EXEC) != 0 && arena_data_overlaps((uintptr_t)page, DARWIN_PAGE_SIZE)) {
        worker_taint();
    }
#endif
    return true;
}

#ifdef DARWIN_WORKER
#define mmap arena_mmap
#endif

static void *shim_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset) {
    if ((flags & MAP_JIT) != 0) {
#ifdef DARWIN_WORKER
        worker_taint();
#endif
        flags &= ~MAP_JIT;
        fd = VM_MAKE_TAG(JIT_TAG);
        if ((protection & WRITE_EXECUTE) == WRITE_EXECUTE) {
            protection &= ~PROT_EXEC;
        }
    }
    return mmap(address, size, protection, flags, fd, offset);
}
DARWIN_SHIM(mmap)

static int shim_mprotect(void *address, size_t size, int protection) {
    int current;
#ifdef DARWIN_WORKER
    bool wants_exec = (protection & PROT_EXEC) != 0;
#endif
    if ((protection & WRITE_EXECUTE) == WRITE_EXECUTE && jit_protection((uintptr_t)address, &current)) {
        protection &= ~PROT_EXEC;
    }
#ifdef DARWIN_WORKER
    if (size > 0) {
        uintptr_t start = (uintptr_t)address;
        if (wants_exec && arena_data_overlaps(start, size)) {
            worker_taint();
        } else if (arena_image_overlaps(start, size) && (wants_exec || arena_image_overlaps_exec(start, size))) {
            worker_taint();
        }
    }
#endif
    return mprotect(address, size, protection);
}
DARWIN_SHIM(mprotect)

static int shim_pthread_jit_write_protect_supported_np(void) {
    return 1;
}
DARWIN_SHIM(pthread_jit_write_protect_supported_np)

static void shim_pthread_jit_write_protect_np(int enabled) {
    (void)enabled;
}
DARWIN_SHIM(pthread_jit_write_protect_np)
