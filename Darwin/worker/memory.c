#include "shared/mach_vm_compat.h"
#include "worker/arena.h"
#include "worker/control.h"
#include "worker/jit.h"
#include "worker/shim.h"

#include <mach/vm_map.h>

typedef vm_region_submap_short_info_data_64_t region_info;

static bool any_region(uintptr_t address, size_t size, bool (^matches)(const region_info *info)) {
    uintptr_t end = address + size;
    while (address < end) {
        vm_address_t start = address;
        vm_size_t length;
        natural_t depth = UINT32_MAX;
        region_info info;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
        if (vm_region_recurse_64(mach_task_self(), &start, &length, &depth, (vm_region_recurse_info_t)&info, &count) !=
                KERN_SUCCESS ||
            start > address) {
            return false;
        }
        if (matches(&info)) {
            return true;
        }
        address = start + length;
    }
    return false;
}

static bool includes_anonymous(uintptr_t address, size_t size) {
    return any_region(address, size, ^bool(const region_info *info) { return !info->external_pager; });
}

// XNU reports success when it takes VM_PROT_EXECUTE away from a file that is not signed. Anonymous memory may even keep
// it, and running that kills the process.
static bool cannot_execute(uintptr_t address, size_t size) {
    return any_region(address, size, ^bool(const region_info *info) {
        return !info->external_pager || !(info->protection & VM_PROT_EXECUTE);
    });
}

static void taint_protection(uintptr_t address, size_t size, bool executable) {
    if ((executable && arena_data_overlaps(address, size)) ||
        (arena_image_overlaps(address, size) && (executable || arena_image_overlaps_exec(address, size)))) {
        worker_taint();
    }
}

// Memory that a program asks the kernel for must lie in the arena, or a forked child would lack it.

static void *shim_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset) {
    bool executable = (protection & PROT_EXEC) != 0;
    if (flags & MAP_JIT) {
        if ((flags & (MAP_FIXED | MAP_SHARED)) || !(flags & MAP_ANON)) {
            errno = EINVAL;
            return MAP_FAILED;
        }
        return jit_mmap(size);
    }
    if ((flags & MAP_FIXED) && (flags & MAP_ANON) && jit_contains((uintptr_t)address, size)) {
        jit_clear((uintptr_t)address, size);
        return address;
    }
    if (executable && (flags & MAP_ANON)) {
        errno = EACCES;
        return MAP_FAILED;
    }
    void *result = arena_mmap(address, size, protection, flags, fd, offset);
    if (result != MAP_FAILED && executable && cannot_execute((uintptr_t)result, size)) {
        arena_munmap(result, size);
        errno = EACCES;
        return MAP_FAILED;
    }
    return result;
}
WORKER_SHIM(mmap)

static int shim_munmap(void *address, size_t size) {
    if ((uintptr_t)address % DARWIN_PAGE_SIZE == 0 && jit_contains((uintptr_t)address, size)) {
        jit_munmap((uintptr_t)address, size);
        return 0;
    }
    return arena_munmap(address, size);
}
WORKER_SHIM(munmap)

static int shim_madvise(void *address, size_t size, int advice) {
    if (!jit_contains((uintptr_t)address, size)) {
        return madvise(address, size, advice);
    }
    if (advice == MADV_ZERO) {
        jit_clear((uintptr_t)address, size);
    }
    return 0;
}
WORKER_SHIM(madvise)
WORKER_SHIM_AS(posix_madvise, shim_madvise)

static int shim_mprotect(void *address, size_t size, int protection) {
    uintptr_t start = (uintptr_t)address;
    bool executable = (protection & PROT_EXEC) != 0;
    if (jit_contains(start, size)) {
        return 0;
    }
    if (executable && includes_anonymous(start, size)) {
        return shim_fail(EACCES);
    }
    taint_protection(start, size, executable);
    if (mprotect(address, size, protection) != 0) {
        return -1;
    }
    return executable && cannot_execute(start, size) ? shim_fail(EACCES) : 0;
}
WORKER_SHIM(mprotect)

static int shim_pthread_jit_write_protect_supported_np(void) {
    return jit_available();
}
WORKER_SHIM(pthread_jit_write_protect_supported_np)

static void shim_pthread_jit_write_protect_np(int) {}
WORKER_SHIM(pthread_jit_write_protect_np)

static kern_return_t allocate(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size, int flags) {
    if (task != mach_task_self()) {
        return mach_vm_allocate(task, address, size, flags);
    }
    if (!size) {
        *address = 0;
        return KERN_SUCCESS;
    }
    // The tag has the same place among the flags of vm_allocate and in the descriptor that mmap(2) takes.
    int tag = (int)((unsigned)flags & VM_FLAGS_ALIAS_MASK);
    if (flags & VM_FLAGS_ANYWHERE) {
        void *result = arena_mmap(nullptr, size, VM_PROT_DEFAULT, MAP_PRIVATE | MAP_ANON, tag ?: -1, 0);
        *address = (mach_vm_address_t)result;
        return result == MAP_FAILED ? KERN_NO_SPACE : KERN_SUCCESS;
    }
    void *wanted = (void *)(*address & ~(mach_vm_address_t)(DARWIN_PAGE_SIZE - 1));
    int fixed = flags & VM_FLAGS_OVERWRITE ? MAP_FIXED : 0;
    void *result = arena_mmap(wanted, size, VM_PROT_DEFAULT, MAP_PRIVATE | MAP_ANON | fixed, tag ?: -1, 0);
    if (result != MAP_FAILED && result != wanted) {
        arena_munmap(result, size);
        result = MAP_FAILED;
    }
    return result == MAP_FAILED ? KERN_NO_SPACE : KERN_SUCCESS;
}

static kern_return_t shim_mach_vm_allocate(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size, int flags) {
    return allocate(task, address, size, flags);
}
WORKER_SHIM(mach_vm_allocate)
WORKER_SHIM_AS(vm_allocate, shim_mach_vm_allocate)

static kern_return_t shim_mach_vm_deallocate(vm_map_t task, mach_vm_address_t address, mach_vm_size_t size) {
    if (task != mach_task_self() || (!arena_contains((void *)address) && !arena_file_range(address, 1))) {
        return mach_vm_deallocate(task, address, size);
    }
    mach_vm_address_t start = address & ~(mach_vm_address_t)(DARWIN_PAGE_SIZE - 1);
    return !size || shim_munmap((void *)start, address + size - start) == 0 ? KERN_SUCCESS : KERN_INVALID_ADDRESS;
}
WORKER_SHIM(mach_vm_deallocate)
WORKER_SHIM_AS(vm_deallocate, shim_mach_vm_deallocate)

// Runs `map` with a place in the arena for a mapping whose address the kernel would choose.
static kern_return_t place(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size, mach_vm_offset_t mask,
                           int flags, kern_return_t (^map)(mach_vm_address_t *address, int flags)) {
    if (task != mach_task_self() || !(flags & VM_FLAGS_ANYWHERE)) {
        if (task == mach_task_self() && size) {
            arena_claim(*address, size);
        }
        return map(address, flags);
    }
    size_t alignment = (mask + 1) > DARWIN_PAGE_SIZE ? mask + 1 : DARWIN_PAGE_SIZE;
    void *reserved = arena_mmap_aligned(size, alignment, PROT_NONE, 0);
    if (reserved == MAP_FAILED) {
        return KERN_NO_SPACE;
    }
    mach_vm_address_t target = (mach_vm_address_t)reserved;
    kern_return_t result = map(&target, (flags & ~VM_FLAGS_ANYWHERE) | VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE);
    if (result != KERN_SUCCESS) {
        arena_munmap(reserved, size);
    } else {
        *address = target;
    }
    return result;
}

static kern_return_t shim_mach_vm_map(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size,
                                      mach_vm_offset_t mask, int flags, mem_entry_name_port_t object,
                                      memory_object_offset_t offset, boolean_t copy, vm_prot_t protection,
                                      vm_prot_t maximum, vm_inherit_t inheritance) {
    bool executable = task == mach_task_self() && (protection & VM_PROT_EXECUTE);
    if (executable && !MACH_PORT_VALID(object)) {
        return KERN_PROTECTION_FAILURE;
    }
    if (task == mach_task_self() && size) {
        if (!(flags & VM_FLAGS_ANYWHERE) && arena_image_overlaps(*address, (size_t)size)) {
            worker_taint();
        }
        if (executable && ((flags & VM_FLAGS_ANYWHERE) || arena_data_overlaps(*address, (size_t)size))) {
            worker_taint();
        }
    }
    kern_return_t result = place(task, address, size, mask, flags, ^(mach_vm_address_t *target, int placement) {
        return mach_vm_map(task, target, size, 0, placement, object, offset, copy, protection, maximum, inheritance);
    });
    if (result == KERN_SUCCESS && executable && cannot_execute(*address, (size_t)size)) {
        shim_mach_vm_deallocate(task, *address, size);
        return KERN_PROTECTION_FAILURE;
    }
    return result;
}
WORKER_SHIM(mach_vm_map)
WORKER_SHIM_AS(vm_map, shim_mach_vm_map)

static kern_return_t shim_mach_vm_remap(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size,
                                        mach_vm_offset_t mask, int flags, vm_map_t source,
                                        mach_vm_address_t source_address, boolean_t copy, vm_prot_t *protection,
                                        vm_prot_t *maximum, vm_inherit_t inheritance) {
    if (task == mach_task_self() && source == task && !(flags & VM_FLAGS_ANYWHERE) && jit_contains(*address, size)) {
        *protection = *maximum = VM_PROT_READ | VM_PROT_EXECUTE;
        bool ready = !cannot_execute(source_address, size) && jit_map_signed_code(*address, source_address, size);
        return ready || jit_write(*address, (const void *)source_address, size) ? KERN_SUCCESS
                                                                                : KERN_PROTECTION_FAILURE;
    }
    if (task == mach_task_self() && size && !(flags & VM_FLAGS_ANYWHERE) &&
        arena_image_overlaps(*address, (size_t)size)) {
        worker_taint();
    }
    kern_return_t result = place(task, address, size, mask, flags, ^(mach_vm_address_t *target, int placement) {
        return mach_vm_remap(task, target, size, 0, placement, source, source_address, copy, protection, maximum,
                             inheritance);
    });
    if (result == KERN_SUCCESS && task == mach_task_self() && size && protection && (*protection & VM_PROT_EXECUTE) &&
        arena_data_overlaps(*address, (size_t)size)) {
        worker_taint();
    }
    return result;
}
WORKER_SHIM(mach_vm_remap)
WORKER_SHIM_AS(vm_remap, shim_mach_vm_remap)

static kern_return_t shim_mach_vm_protect(vm_map_t task, mach_vm_address_t address, mach_vm_size_t size,
                                          boolean_t set_maximum, vm_prot_t new_protection) {
    if (task != mach_task_self()) {
        return mach_vm_protect(task, address, size, set_maximum, new_protection);
    }
    if (jit_contains(address, size)) {
        return KERN_SUCCESS;
    }
    bool executable = !set_maximum && (new_protection & VM_PROT_EXECUTE);
    if (executable && includes_anonymous(address, (size_t)size)) {
        return KERN_PROTECTION_FAILURE;
    }
    taint_protection(address, (size_t)size, executable);
    kern_return_t result = mach_vm_protect(task, address, size, set_maximum, new_protection);
    return result == KERN_SUCCESS && executable && cannot_execute(address, (size_t)size) ? KERN_PROTECTION_FAILURE
                                                                                         : result;
}
WORKER_SHIM(mach_vm_protect)
WORKER_SHIM_AS(vm_protect, shim_mach_vm_protect)
