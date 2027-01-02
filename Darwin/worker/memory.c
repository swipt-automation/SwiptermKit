#include "runner/filesystem/vfd.h"
#include "runner/runtime.h"
#include "shared/copy.h"
#include "shared/mach_vm_compat.h"
#include "shared/region.h"
#include "worker/arena.h"
#include "worker/code.h"
#include "worker/control.h"
#include "worker/jit.h"
#include "worker/shim.h"

#include <errno.h>
#include <mach/vm_map.h>
#include <sys/param.h>

enum : vm_prot_t { WRITE_EXECUTE = VM_PROT_WRITE | VM_PROT_EXECUTE };

static uintptr_t page_of(uintptr_t address) {
    return address & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1);
}

static bool any_region(uintptr_t address, size_t size, bool (^matches)(const darwin_region *region)) {
    uintptr_t end = address + size;
    darwin_region region;
    while (address < end && darwin_region_at(address, &region) == KERN_SUCCESS) {
        if (matches(&region)) {
            return true;
        }
        address = region.start + region.size;
    }
    return false;
}

static bool includes_shared(uintptr_t address, size_t size) {
    return any_region(address, size, ^bool(const darwin_region *region) {
        return region->info.share_mode == SM_SHARED || region->info.share_mode == SM_TRUESHARED ||
               region->info.share_mode == SM_SHARED_ALIASED;
    });
}

static bool includes_executable(uintptr_t address, size_t size) {
    return any_region(address, size,
                      ^bool(const darwin_region *region) { return (region->info.protection & VM_PROT_EXECUTE) != 0; });
}

// XNU reports success when it takes VM_PROT_EXECUTE away from a file that is not signed.
static bool cannot_execute(uintptr_t address, size_t size) {
    return any_region(address, size,
                      ^bool(const darwin_region *region) { return !(region->info.protection & VM_PROT_EXECUTE); });
}

// Whether `replace` can map zeros at a range that includes JIT memory.
static bool is_replaceable(uintptr_t address, size_t size) {
    size_t length = DARWIN_PAGE_ROUND(size);
    if (address % DARWIN_PAGE_SIZE || length < size) {
        return false;
    }
    bool jit = false, other = false;
    code_range part;
    for (uintptr_t cursor = address; code_next(&cursor, address + length, &part);) {
        if (part.kind == CODE_FILE) {
            return false;
        }
        jit |= part.kind == CODE_JIT;
        other |= part.kind == CODE_NONE;
    }
    return jit && (!other || arena_data_range(address, length) || arena_file_range(address, length) ||
                   arena_image_range(address, length));
}

// JIT memory stays such memory. Returns an errno value.
static int replace(uintptr_t address, size_t size, vm_prot_t protection, vm_prot_t maximum, vm_inherit_t inheritance,
                   int tag) {
    code_range part;
    for (uintptr_t cursor = address, end = address + DARWIN_PAGE_ROUND(size); code_next(&cursor, end, &part);) {
        if (part.kind == CODE_JIT) {
            if (!jit_replace(part.address, part.size, protection, maximum)) {
                return ENOMEM;
            }
            continue;
        }
        void *mapped;
        int result = darwin_map_host((void *)part.address, part.size, protection, MAP_PRIVATE | MAP_ANON | MAP_FIXED,
                                     tag, 0, &mapped);
        if (result < 0) {
            return -result;
        }
        if (((maximum & VM_PROT_ALL) != VM_PROT_ALL &&
             mach_vm_protect(mach_task_self(), part.address, part.size, true, maximum) != KERN_SUCCESS) ||
            (inheritance != VM_INHERIT_DEFAULT &&
             vm_inherit(mach_task_self(), part.address, part.size, inheritance) != KERN_SUCCESS)) {
            return EINVAL;
        }
    }
    return 0;
}

static bool is_used(uintptr_t address, size_t size) {
    code_range part;
    for (uintptr_t cursor = address; code_next(&cursor, address + size, &part);) {
        if (part.used) {
            return true;
        }
    }
    return false;
}

// Whether something may be mapped at a range that the program chose.
static bool is_free(uintptr_t address, size_t size) {
    uintptr_t start = page_of(address);
    return !arena_has_code(start, DARWIN_PAGE_ROUND(address + size - start));
}

// Memory that a program asks the kernel for must lie in the arena, or a forked child would lack it.

void *darwin_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset) {
    if (flags & MAP_JIT) {
        if ((flags & (MAP_FIXED | MAP_SHARED)) || !(flags & MAP_ANON)) {
            errno = EINVAL;
            return MAP_FAILED;
        }
        return jit_mmap(size, DARWIN_PAGE_SIZE, protection, VM_PROT_ALL, true);
    }
    bool executable = (protection & PROT_EXEC) != 0;
    if (executable && (!(flags & MAP_ANON) || (flags & MAP_SHARED) || (protection & PROT_WRITE))) {
        errno = EACCES;
        return MAP_FAILED;
    }
    if ((flags & (MAP_ANON | MAP_SHARED | MAP_FIXED)) == (MAP_ANON | MAP_FIXED) &&
        (executable ? jit_owns((uintptr_t)address, size) : is_replaceable((uintptr_t)address, size))) {
        int error = replace((uintptr_t)address, size, protection, VM_PROT_ALL, VM_INHERIT_DEFAULT, fd);
        if (error) {
            errno = error;
            return MAP_FAILED;
        }
        return address;
    }
    if (!executable) {
        return arena_mmap(address, size, protection, flags, fd, offset);
    }
    void *result;
    if (flags & MAP_FIXED) {
        result = arena_mmap(address, size, PROT_READ | PROT_WRITE, flags, fd, offset);
        if (result != MAP_FAILED &&
            jit_adopt((uintptr_t)result, DARWIN_PAGE_ROUND(size), protection, VM_PROT_ALL) != 0) {
            arena_munmap(result, size);
            errno = EACCES;
            result = MAP_FAILED;
        }
    } else {
        result = jit_mmap(size, DARWIN_PAGE_SIZE, protection, VM_PROT_ALL, false);
        if (result == MAP_FAILED && size && errno != ENOMEM) {
            errno = EACCES;
        }
    }
    return result;
}
DARWIN_ENTRY(darwin_mmap)

void *darwin_mmap_code(void *address, size_t size, int protection, int flags, int fd, off_t offset) {
    void *result;
    if (shim_result(darwin_reserve_file(address, size, PROT_NONE, flags, &result)) < 0) {
        return MAP_FAILED;
    }
    int error = arena_map_code(result, size, protection, VM_PROT_ALL, fd, offset);
    if (!error && cannot_execute((uintptr_t)result, size)) {
        error = EPERM;
    }
    if (error) {
        arena_munmap(result, size);
        errno = error;
        return MAP_FAILED;
    }
    return result;
}
DARWIN_ENTRY(darwin_mmap_code)

WORKER_CALL_AS(munmap, arena_munmap)

static int shim_madvise(void *address, size_t size, int advice) {
    if (!jit_contains((uintptr_t)address, size)) {
        return madvise(address, size, advice);
    }
    if (advice == MADV_ZERO) {
        jit_clear((uintptr_t)address, size);
    }
    return 0;
}
WORKER_CALL(madvise)
WORKER_CALL_AS(posix_madvise, shim_madvise)

// Whether the kernel would change all of it.
static kern_return_t check_regions(uintptr_t address, size_t size, vm_prot_t protection) {
    uintptr_t end = address + size;
    darwin_region region;
    for (; address < end; address = region.start + region.size) {
        if (darwin_region_at(address, &region) != KERN_SUCCESS) {
            return KERN_INVALID_ADDRESS;
        }
        if (!(protection & VM_PROT_COPY) && (protection & VM_PROT_ALL & ~region.info.max_protection)) {
            return KERN_PROTECTION_FAILURE;
        }
    }
    return KERN_SUCCESS;
}

// Whether the program may make memory executable, as long as jit_available holds.
static bool is_adoptable(const code_range *part, vm_prot_t protection) {
    return !(protection & VM_PROT_WRITE) && !darwin_guest.jit.denies_jit &&
           (arena_contains((const void *)part->address) || arena_file_range(part->address, 1)) &&
           !includes_shared(part->address, part->size);
}

// Finds out about all of the range before any of it changes.
static kern_return_t check(uintptr_t address, uintptr_t end, bool set_maximum, vm_prot_t protection) {
    bool executable = !set_maximum && (protection & VM_PROT_EXECUTE), adopts = false;
    kern_return_t result = KERN_SUCCESS;
    code_range part;
    arena_lock();
    for (uintptr_t cursor = address; result == KERN_SUCCESS && code_part(&cursor, end, &part);) {
        if (part.kind != CODE_NONE) {
            result = code_check(&part, set_maximum, protection);
            if (result == KERN_SUCCESS && part.map_jit && (part.protection & WRITE_EXECUTE) == WRITE_EXECUTE) {
                result = KERN_PROTECTION_FAILURE;
            }
        } else if (executable) {
            adopts = true;
            result = is_adoptable(&part, protection) ? check_regions(part.address, part.size, VM_PROT_READ)
                                                     : KERN_PROTECTION_FAILURE;
        } else if (part.address != address || cursor != end) {
            result = check_regions(part.address, part.size, protection);
        }
    }
    arena_unlock();
    return result == KERN_SUCCESS && adopts && !jit_available() ? KERN_PROTECTION_FAILURE : result;
}

static kern_return_t protect_part(const code_range *part, bool set_maximum, vm_prot_t protection) {
    bool executable = !set_maximum && (protection & VM_PROT_EXECUTE);
    kern_return_t result;
    switch (part->kind) {
    case CODE_NONE:
        if (darwin_vfd_protect(part->address, part->size, set_maximum, protection, &result)) {
            return result;
        }
        if (executable) {
            return jit_adopt(part->address, part->size, protection, VM_PROT_ALL) == 0 ? KERN_SUCCESS
                                                                                      : KERN_PROTECTION_FAILURE;
        }
        arena_lock();
        result = mach_vm_protect(mach_task_self(), part->address, part->size, set_maximum, protection);
        arena_unlock();
        return result;
    case CODE_FILE:
        result = arena_protect_code(part->address, part->size, set_maximum, protection);
        return result == KERN_SUCCESS && executable && cannot_execute(part->address, part->size)
                   ? KERN_PROTECTION_FAILURE
                   : result;
    case CODE_JIT:
        return jit_protect(part->address, part->size, set_maximum, protection);
    }
}

static kern_return_t protect(uintptr_t address, size_t size, bool set_maximum, vm_prot_t protection) {
    uintptr_t cursor = page_of(address), end = DARWIN_PAGE_ROUND(address + size);
    code_range part;
    kern_return_t result = check(cursor, end, set_maximum, protection);
    while (result == KERN_SUCCESS && code_next(&cursor, end, &part)) {
        result = protect_part(&part, set_maximum, protection);
    }
    return result;
}

static int shim_mprotect(void *address, size_t size, int protection) {
    if ((uintptr_t)address % DARWIN_PAGE_SIZE) {
        return shim_fail(EINVAL);
    }
    // XNU allows to read what can be written or executed (bsd/kern/kern_mman.c, mprotect).
    if (protection & (PROT_WRITE | PROT_EXEC)) {
        protection |= PROT_READ;
    }
    switch (protect((uintptr_t)address, size, false, protection)) {
    case KERN_SUCCESS:
        return 0;
    case KERN_PROTECTION_FAILURE:
        return shim_fail(EACCES);
    case KERN_INVALID_ADDRESS:
    case KERN_RESOURCE_SHORTAGE:
        return shim_fail(ENOMEM);
    default:
        return shim_fail(EINVAL);
    }
}
WORKER_CALL(mprotect)

static int shim_pthread_jit_write_protect_supported_np(void) {
    return jit_available();
}
WORKER_CALL(pthread_jit_write_protect_supported_np)

static void shim_pthread_jit_write_protect_np(int) {}
WORKER_CALL(pthread_jit_write_protect_np)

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
    if (fixed && is_replaceable((uintptr_t)wanted, size)) {
        return replace((uintptr_t)wanted, size, VM_PROT_DEFAULT, VM_PROT_ALL, VM_INHERIT_DEFAULT, tag ?: -1)
                   ? KERN_NO_SPACE
                   : KERN_SUCCESS;
    }
    void *result = arena_mmap(wanted, size, VM_PROT_DEFAULT, MAP_PRIVATE | MAP_ANON | fixed, tag ?: -1, 0);
    if (result != MAP_FAILED && result != wanted) {
        arena_munmap(result, size);
        result = MAP_FAILED;
    }
    return result == MAP_FAILED ? KERN_NO_SPACE : KERN_SUCCESS;
}

kern_return_t shim_mach_vm_allocate(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size, int flags) {
    mach_vm_address_t place;
    if (!copyin(address, &place, sizeof(place))) {
        return KERN_MEMORY_ERROR;
    }
    kern_return_t result = allocate(task, &place, size, flags);
    return result != KERN_SUCCESS || copyout(&place, address, sizeof(place)) ? result : KERN_MEMORY_ERROR;
}
WORKER_CALL(mach_vm_allocate)
WORKER_CALL_AS(_kernelrpc_mach_vm_allocate_trap, shim_mach_vm_allocate)

static kern_return_t shim_mach_vm_deallocate(vm_map_t task, mach_vm_address_t address, mach_vm_size_t size) {
    if (task != mach_task_self() || (!arena_contains((void *)address) && !arena_file_range(address, 1))) {
        return mach_vm_deallocate(task, address, size);
    }
    mach_vm_address_t start = address & ~(mach_vm_address_t)(DARWIN_PAGE_SIZE - 1);
    return !size || arena_munmap((void *)start, address + size - start) == 0 ? KERN_SUCCESS : KERN_INVALID_ADDRESS;
}
WORKER_CALL(mach_vm_deallocate)
WORKER_CALL_AS(vm_deallocate, shim_mach_vm_deallocate)
WORKER_CALL_AS(_kernelrpc_mach_vm_deallocate_trap, shim_mach_vm_deallocate)

// Runs `map` with a place in the arena for a mapping whose address the kernel would choose.
static kern_return_t place(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size, mach_vm_offset_t mask,
                           int flags, kern_return_t (^map)(mach_vm_address_t *address, int flags)) {
    if (task != mach_task_self() || !(flags & VM_FLAGS_ANYWHERE)) {
        if (task == mach_task_self() && size) {
            if (!is_free(*address, size)) {
                return KERN_NO_SPACE;
            }
            arena_claim(*address, size);
            if (flags & VM_FLAGS_OVERWRITE) {
                uintptr_t start = page_of(*address);
                kern_return_t result = map(address, flags);
                if (result == KERN_SUCCESS) {
                    darwin_vfd_munmap((void *)start, size);
                }
                return result;
            }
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

// Maps memory of its own that the program may execute, with what `source` contains unless that is 0.
static kern_return_t map_executable(mach_vm_address_t *address, size_t size, mach_vm_offset_t mask, int flags,
                                    uintptr_t source, vm_prot_t protection, vm_prot_t maximum) {
    size_t length = DARWIN_PAGE_ROUND(size);
    uintptr_t target = page_of(*address);
    bool overwrite = (flags & VM_FLAGS_OVERWRITE) != 0;
    if (flags & VM_FLAGS_ANYWHERE) {
        void *mapped = jit_mmap(length, MAX(mask + 1, DARWIN_PAGE_SIZE), protection, maximum, false);
        if (mapped == MAP_FAILED) {
            return errno == ENOMEM ? KERN_NO_SPACE : KERN_PROTECTION_FAILURE;
        }
        target = (uintptr_t)mapped;
    } else if (jit_owns(target, length)) {
        if ((!overwrite && is_used(target, length)) || !jit_replace(target, length, protection, maximum)) {
            return KERN_NO_SPACE;
        }
    } else {
        void *mapped = arena_mmap((void *)target, length, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANON | (overwrite ? MAP_FIXED : 0), -1, 0);
        if (mapped != MAP_FAILED && (uintptr_t)mapped != target) {
            arena_munmap(mapped, length);
            mapped = MAP_FAILED;
        }
        if (mapped == MAP_FAILED) {
            return KERN_NO_SPACE;
        }
        if (jit_adopt(target, length, protection, maximum) != 0) {
            arena_munmap((void *)target, length);
            return KERN_PROTECTION_FAILURE;
        }
    }
    if (source && !jit_copy(target, source, length)) {
        arena_munmap((void *)target, length);
        return KERN_PROTECTION_FAILURE;
    }
    *address = target;
    return KERN_SUCCESS;
}

static kern_return_t map(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size, mach_vm_offset_t mask,
                         int flags, mem_entry_name_port_t object, memory_object_offset_t offset, boolean_t copy,
                         vm_prot_t protection, vm_prot_t maximum, vm_inherit_t inheritance) {
    if (task == mach_task_self() && size) {
        if (protection & VM_PROT_EXECUTE) {
            return MACH_PORT_VALID(object) || (protection & VM_PROT_WRITE)
                       ? KERN_PROTECTION_FAILURE
                       : map_executable(address, size, mask, flags, 0, protection, maximum);
        }
        if (!(flags & VM_FLAGS_ANYWHERE)) {
            if (!MACH_PORT_VALID(object) && (flags & VM_FLAGS_OVERWRITE) && is_replaceable(*address, size)) {
                int tag = (int)((unsigned)flags & VM_FLAGS_ALIAS_MASK);
                return replace(*address, size, protection, maximum, inheritance, tag ?: -1) ? KERN_NO_SPACE
                                                                                            : KERN_SUCCESS;
            }
            if (arena_image_overlaps(*address, size)) {
                worker_taint();
            }
        }
    }
    return place(task, address, size, mask, flags, ^(mach_vm_address_t *target, int placement) {
        return mach_vm_map(task, target, size, 0, placement, object, offset, copy, protection, maximum, inheritance);
    });
}

kern_return_t guest_vm_map(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size, mach_vm_offset_t mask,
                           int flags, mem_entry_name_port_t object, memory_object_offset_t offset, boolean_t copy,
                           vm_prot_t protection, vm_prot_t maximum, vm_inherit_t inheritance) {
    mach_vm_address_t place;
    if (!copyin(address, &place, sizeof(place))) {
        return KERN_MEMORY_ERROR;
    }
    kern_return_t result = map(task, &place, size, mask, flags, object, offset, copy, protection, maximum, inheritance);
    return result != KERN_SUCCESS || copyout(&place, address, sizeof(place)) ? result : KERN_MEMORY_ERROR;
}
DARWIN_ENTRY(guest_vm_map)

static kern_return_t shim__kernelrpc_mach_vm_map_trap(mach_port_name_t task, mach_vm_address_t *address,
                                                      mach_vm_size_t size, mach_vm_offset_t mask, int flags,
                                                      vm_prot_t protection) {
    return guest_vm_map(task, address, size, mask, flags, MACH_PORT_NULL, 0, false, protection, VM_PROT_ALL,
                        VM_INHERIT_DEFAULT);
}
WORKER_CALL(_kernelrpc_mach_vm_map_trap)

typedef struct {
    bool jit;
    bool files;
    // What is neither.
    bool other;
    // What the program gave back.
    bool unused;
    bool executable;
    vm_prot_t protection;
} remap_source;

static remap_source inspect(uintptr_t address, size_t size) {
    remap_source source = {.protection = VM_PROT_READ | VM_PROT_EXECUTE};
    code_range part;
    for (uintptr_t cursor = page_of(address), end = DARWIN_PAGE_ROUND(address + size);
         code_next(&cursor, end, &part);) {
        if (part.kind != CODE_NONE && !part.used) {
            source.unused = true;
        } else if (part.kind == CODE_JIT) {
            source.jit = true;
            source.protection = part.protection;
        } else if (part.kind == CODE_FILE && !part.modified) {
            source.files = true;
        } else {
            source.other = true;
            source.executable |= includes_executable(part.address, part.size);
        }
    }
    return source;
}

// A target in JIT memory stays such memory, unless it gets code from files before anything was written there. Code that
// the caller wants to write to later has to be a copy.
static kern_return_t remap_to_jit(uintptr_t target, size_t size, uintptr_t address, const remap_source *source,
                                  bool chosen, vm_prot_t *protection, vm_prot_t *maximum) {
    const vm_prot_t code = VM_PROT_READ | VM_PROT_EXECUTE;
    size_t length = DARWIN_PAGE_ROUND(size);
    if (source->files && !source->other && (!chosen || !(*maximum & VM_PROT_WRITE)) &&
        jit_map_signed_code(target, address, size)) {
        *maximum &= code;
        kern_return_t result =
            *protection == code ? KERN_SUCCESS : arena_protect_code(target, length, false, *protection);
        return result != KERN_SUCCESS || *maximum == code ? result : arena_protect_code(target, length, true, *maximum);
    }
    return jit_replace(target, size, *protection, *maximum) && jit_copy(target, address, size)
               ? KERN_SUCCESS
               : KERN_PROTECTION_FAILURE;
}

// The caller may have chosen the protection, which is only a result otherwise.
static kern_return_t remap(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size, mach_vm_offset_t mask,
                           int flags, vm_map_t source, mach_vm_address_t source_address, boolean_t copy, bool chosen,
                           vm_prot_t *protection, vm_prot_t *maximum, vm_inherit_t inheritance) {
    bool here = task == mach_task_self() && size, fixed = !(flags & VM_FLAGS_ANYWHERE);
    remap_source kind = {};
    if (here && source == task) {
        kind = inspect(source_address, size);
        if (kind.unused) {
            return KERN_INVALID_ADDRESS;
        }
        if ((kind.jit && (!copy || kind.files || kind.other)) || (kind.executable && !copy)) {
            return KERN_PROTECTION_FAILURE;
        }
        if (!chosen) {
            *protection = kind.jit || kind.files || kind.executable ? kind.protection : VM_PROT_DEFAULT;
            *maximum = VM_PROT_ALL;
        }
        bool to_jit = !kind.jit && fixed && jit_owns(*address, size);
        if (to_jit || kind.jit || (kind.executable && (*maximum & VM_PROT_EXECUTE))) {
            if (chosen && (*protection & WRITE_EXECUTE) == WRITE_EXECUTE) {
                return KERN_PROTECTION_FAILURE;
            }
            if (to_jit && !(flags & VM_FLAGS_OVERWRITE) && is_used(*address, size)) {
                return KERN_NO_SPACE;
            }
            return to_jit ? remap_to_jit(*address, size, page_of(source_address), &kind, chosen, protection, maximum)
                          : map_executable(address, size, mask, flags, page_of(source_address), *protection, *maximum);
        }
    }
    if (here && (kind.files || (fixed && arena_image_overlaps(*address, size)))) {
        worker_taint();
    }
    kern_return_t result = place(task, address, size, mask, flags, ^(mach_vm_address_t *target, int placement) {
        return chosen ? vm_remap_new(task, (vm_address_t *)target, size, 0, placement, source, source_address, copy,
                                     protection, maximum, inheritance)
                      : mach_vm_remap(task, target, size, 0, placement, source, source_address, copy, protection,
                                      maximum, inheritance);
    });
    if (result == KERN_SUCCESS && kind.files) {
        arena_copy_code(source_address, size, *address);
    } else if (result == KERN_SUCCESS && here && (*protection & VM_PROT_EXECUTE)) {
        // Of another task, which nothing here can map again.
        arena_munmap((void *)page_of(*address), size);
        return KERN_PROTECTION_FAILURE;
    }
    return result;
}

kern_return_t guest_vm_remap(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size, mach_vm_offset_t mask,
                             int flags, vm_map_t source, mach_vm_address_t source_address, boolean_t copy,
                             vm_prot_t *protection, vm_prot_t *maximum, vm_inherit_t inheritance) {
    return remap(task, address, size, mask, flags, source, source_address, copy, false, protection, maximum,
                 inheritance);
}
DARWIN_ENTRY(guest_vm_remap)

static kern_return_t shim_mach_vm_remap_new(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size,
                                            mach_vm_offset_t mask, int flags, vm_map_t source,
                                            mach_vm_address_t source_address, boolean_t copy, vm_prot_t *protection,
                                            vm_prot_t *maximum, vm_inherit_t inheritance) {
    mach_vm_address_t place;
    vm_prot_t current, highest;
    if (!copyin(address, &place, sizeof(place)) || !copyin(protection, &current, sizeof(current)) ||
        !copyin(maximum, &highest, sizeof(highest))) {
        return KERN_MEMORY_ERROR;
    }
    if ((highest & ~VM_PROT_ALL) || (current & ~highest)) {
        return KERN_INVALID_ARGUMENT;
    }
    kern_return_t result =
        remap(task, &place, size, mask, flags, source, source_address, copy, true, &current, &highest, inheritance);
    return result != KERN_SUCCESS ||
                   (copyout(&place, address, sizeof(place)) && copyout(&current, protection, sizeof(current)) &&
                    copyout(&highest, maximum, sizeof(highest)))
               ? result
               : KERN_MEMORY_ERROR;
}
WORKER_CALL(mach_vm_remap_new)
WORKER_CALL_AS(vm_remap_new, shim_mach_vm_remap_new)

static kern_return_t shim_mach_vm_protect(vm_map_t task, mach_vm_address_t address, mach_vm_size_t size,
                                          boolean_t set_maximum, vm_prot_t new_protection) {
    return task == mach_task_self() ? protect(address, size, set_maximum, new_protection)
                                    : mach_vm_protect(task, address, size, set_maximum, new_protection);
}
WORKER_CALL(mach_vm_protect)
WORKER_CALL_AS(vm_protect, shim_mach_vm_protect)
WORKER_CALL_AS(_kernelrpc_mach_vm_protect_trap, shim_mach_vm_protect)
