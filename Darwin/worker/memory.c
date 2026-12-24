#include "shared/mach_vm_compat.h"
#include "worker/arena.h"
#include "worker/control.h"
#include "worker/shim.h"

#include <mach/vm_map.h>

// Memory that a program asks the kernel for must lie in the arena, or a forked child would lack it.

WORKER_SHIM_AS(munmap, arena_munmap)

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
    if (task != mach_task_self() || !arena_contains((void *)address)) {
        return mach_vm_deallocate(task, address, size);
    }
    mach_vm_address_t start = address & ~(mach_vm_address_t)(DARWIN_PAGE_SIZE - 1);
    return !size || arena_munmap((void *)start, address + size - start) == 0 ? KERN_SUCCESS : KERN_INVALID_ADDRESS;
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
    if (task == mach_task_self() && size) {
        if (!(flags & VM_FLAGS_ANYWHERE) && arena_image_overlaps(*address, (size_t)size)) {
            worker_taint();
        }
        if ((protection & VM_PROT_EXECUTE) &&
            ((flags & VM_FLAGS_ANYWHERE) || arena_data_overlaps(*address, (size_t)size))) {
            worker_taint();
        }
    }
    return place(task, address, size, mask, flags, ^(mach_vm_address_t *target, int placement) {
        return mach_vm_map(task, target, size, 0, placement, object, offset, copy, protection, maximum, inheritance);
    });
}
WORKER_SHIM(mach_vm_map)
WORKER_SHIM_AS(vm_map, shim_mach_vm_map)

static kern_return_t shim_mach_vm_remap(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size,
                                        mach_vm_offset_t mask, int flags, vm_map_t source,
                                        mach_vm_address_t source_address, boolean_t copy, vm_prot_t *protection,
                                        vm_prot_t *maximum, vm_inherit_t inheritance) {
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
    if (task == mach_task_self() && size) {
        bool wants_exec = (new_protection & VM_PROT_EXECUTE) != 0;
        if (wants_exec && arena_data_overlaps(address, (size_t)size)) {
            worker_taint();
        } else if (arena_image_overlaps(address, (size_t)size) &&
                   (wants_exec || arena_image_overlaps_exec(address, (size_t)size))) {
            worker_taint();
        }
    }
    return mach_vm_protect(task, address, size, set_maximum, new_protection);
}
WORKER_SHIM(mach_vm_protect)
WORKER_SHIM_AS(vm_protect, shim_mach_vm_protect)
