#include "darwin_internal.h"

#include <errno.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct darwin_mapping {
    uintptr_t base;
    size_t size;
    darwin_process **members;
    uint32_t member_count;
    struct darwin_mapping *next;
} darwin_mapping;

static bool mapping_has(const darwin_mapping *mapping, const darwin_process *process) {
    for (uint32_t index = 0; index < mapping->member_count; ++index) {
        if (mapping->members[index] == process) {
            return true;
        }
    }
    return false;
}

static void mapping_join(darwin_mapping *mapping, darwin_process *process) {
    mapping->members = realloc(mapping->members, (mapping->member_count + 1) * sizeof(darwin_process *));
    mapping->members[mapping->member_count++] = process;
}

static darwin_mapping *mapping_create_locked(darwin_domain *domain, uintptr_t base, size_t size,
                                             darwin_process *const *members, uint32_t member_count) {
    darwin_mapping *mapping = calloc(1, sizeof(*mapping));
    mapping->base = base;
    mapping->size = size;
    mapping->members = malloc((member_count == 0 ? 1 : member_count) * sizeof(darwin_process *));
    memcpy(mapping->members, members, member_count * sizeof(darwin_process *));
    mapping->member_count = member_count;
    mapping->next = domain->mappings;
    domain->mappings = mapping;
    return mapping;
}

// Splits the mapping that contains `address` so that one ends there.
static void mappings_cut_locked(darwin_domain *domain, uintptr_t address) {
    for (darwin_mapping *mapping = domain->mappings; mapping != nullptr; mapping = mapping->next) {
        if (address > mapping->base && address < mapping->base + mapping->size) {
            mapping_create_locked(domain, address, mapping->base + mapping->size - address, mapping->members,
                                  mapping->member_count);
            mapping->size = address - mapping->base;
            return;
        }
    }
}

// Drops `process` from the mappings in [base, base + size) and unmaps those that no member maps any longer.
static bool mappings_drop_locked(darwin_domain *domain, darwin_process *process, uintptr_t base, size_t size) {
    uintptr_t end = base + size;
    mappings_cut_locked(domain, base);
    mappings_cut_locked(domain, end);
    bool found = false;
    for (darwin_mapping *mapping = domain->mappings; mapping != nullptr; mapping = mapping->next) {
        if (mapping->base < base || mapping->base + mapping->size > end || !mapping_has(mapping, process)) {
            continue;
        }
        for (uint32_t index = 0; index < mapping->member_count; ++index) {
            if (mapping->members[index] == process) {
                mapping->members[index] = mapping->members[--mapping->member_count];
                break;
            }
        }
        found = true;
    }
    for (darwin_mapping **link = &domain->mappings; *link != nullptr;) {
        darwin_mapping *mapping = *link;
        if (mapping->member_count > 0) {
            link = &mapping->next;
            continue;
        }
        munmap((void *)mapping->base, mapping->size);
        *link = mapping->next;
        free(mapping->members);
        free(mapping);
    }
    return found;
}

// The shared mapping of `process` that contains the whole range, or nullptr.
static darwin_mapping *mapping_containing_locked(darwin_domain *domain, darwin_process *process, uintptr_t base,
                                                 size_t size) {
    for (darwin_mapping *mapping = domain->mappings; mapping != nullptr; mapping = mapping->next) {
        if (base >= mapping->base && base + size <= mapping->base + mapping->size && mapping_has(mapping, process)) {
            return mapping;
        }
    }
    return nullptr;
}

void darwin_mappings_fork_locked(darwin_domain *domain, darwin_process *parent, darwin_process *child) {
    for (darwin_mapping *mapping = domain->mappings; mapping != nullptr; mapping = mapping->next) {
        if (mapping_has(mapping, parent)) {
            mapping_join(mapping, child);
        }
    }
}

void darwin_mappings_leave_locked(darwin_domain *domain, darwin_process *process) {
    mappings_drop_locked(domain, process, 0, UINTPTR_MAX);
}

void darwin_mappings_visit_locked(darwin_domain *domain, darwin_process *process,
                                  void (*visit)(void *context, uintptr_t base, size_t size), void *context) {
    for (darwin_mapping *mapping = domain->mappings; mapping != nullptr; mapping = mapping->next) {
        if (mapping_has(mapping, process)) {
            visit(context, mapping->base, mapping->size);
        }
    }
}

typedef enum {
    RANGE_NONE,
    RANGE_PRIVATE,
    RANGE_SHARED,
} range_kind;

// Classifies a page-aligned range of the current process. Shared ranges must lie in one mapping.
static range_kind range_classify(void *address, size_t size) {
    darwin_process *process = darwin_process_current();
    darwin_domain *domain = process->domain;
    pthread_mutex_lock(&domain->lock);
    bool shared = mapping_containing_locked(domain, process, (uintptr_t)address, size) != nullptr;
    pthread_mutex_unlock(&domain->lock);
    if (shared) {
        return RANGE_SHARED;
    }
    return darwin_pages_owned(domain, address, size) ? RANGE_PRIVATE : RANGE_NONE;
}

static bool range_valid(void *address, size_t size) {
    if (((uintptr_t)address & (DARWIN_PAGE_SIZE - 1)) != 0 || size == 0 || (uintptr_t)address + size < size) {
        errno = EINVAL;
        return false;
    }
    return true;
}

// Fills fresh private pages: zeroes, then the file contents from `offset`.
static bool private_fill(uint8_t *pages, size_t rounded, size_t size, darwin_file *file, off_t offset) {
    if (mmap(pages, rounded, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) == MAP_FAILED) {
        return false;
    }
    size_t done = 0;
    while (file != nullptr && done < size) {
        ssize_t count = pread(file->fd, pages + done, size - done, offset + (off_t)done);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0) {
            return false;
        }
        if (count == 0) {
            break;
        }
        done += (size_t)count;
    }
    return true;
}

void *shim_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset) {
    if (size == 0 || (offset & (DARWIN_PAGE_SIZE - 1)) != 0 || (flags & (MAP_SHARED | MAP_PRIVATE)) == 0) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    darwin_process *process = darwin_process_current();
    darwin_domain *domain = process->domain;
    size_t rounded = DARWIN_PAGE_ROUND(size);
    bool shared = (flags & MAP_SHARED) != 0;
    bool fixed = (flags & MAP_FIXED) != 0;
    int host_protection = protection & (PROT_READ | PROT_WRITE);
    darwin_file *file = nullptr;
    if ((flags & MAP_ANON) == 0) {
        file = darwin_fd_borrow(process, fd);
        if (file == nullptr) {
            return MAP_FAILED;
        }
        if (file->fd < 0) {
            darwin_file_put(file);
            errno = ENODEV;
            return MAP_FAILED;
        }
    }
    void *result = MAP_FAILED;
    if (fixed && !range_valid(address, rounded)) {
        result = MAP_FAILED;
    } else if (shared) {
        int host_flags = MAP_SHARED | (file == nullptr ? MAP_ANON : 0) | (fixed ? MAP_FIXED : 0);
        int host_fd = file == nullptr ? -1 : file->fd;
        pthread_mutex_lock(&domain->lock);
        if (fixed && mapping_containing_locked(domain, process, (uintptr_t)address, rounded) == nullptr) {
            errno = EINVAL;
        } else {
            result = mmap(fixed ? address : nullptr, rounded, host_protection, host_flags, host_fd, offset);
            if (result != MAP_FAILED && !fixed) {
                mapping_create_locked(domain, (uintptr_t)result, rounded, &process, 1);
            }
        }
        pthread_mutex_unlock(&domain->lock);
    } else {
        uint8_t *pages = fixed ? address : darwin_pages_alloc(domain, rounded);
        if (pages == nullptr) {
            errno = ENOMEM;
        } else if (fixed && !darwin_pages_owned(domain, pages, rounded)) {
            errno = EINVAL;
        } else if (!private_fill(pages, rounded, size, file, offset)) {
            int error = errno;
            if (!fixed) {
                darwin_pages_free(domain, pages, rounded);
            }
            errno = error;
        } else {
            if (host_protection != (PROT_READ | PROT_WRITE)) {
                mprotect(pages, rounded, host_protection);
            }
            result = pages;
        }
    }
    if (file != nullptr) {
        darwin_file_put(file);
    }
    if (result != MAP_FAILED) {
        darwin_exec_register((uintptr_t)result, rounded, (protection & PROT_EXEC) != 0 || (flags & MAP_JIT) != 0);
    }
    return result;
}
DARWIN_SHIM(mmap)

int shim_munmap(void *address, size_t size) {
    if (!range_valid(address, size)) {
        return -1;
    }
    size_t rounded = DARWIN_PAGE_ROUND(size);
    darwin_process *process = darwin_process_current();
    darwin_domain *domain = process->domain;
    pthread_mutex_lock(&domain->lock);
    bool shared = mappings_drop_locked(domain, process, (uintptr_t)address, rounded);
    pthread_mutex_unlock(&domain->lock);
    if (darwin_heap_contains(domain, address)) {
        darwin_pages_free(domain, address, rounded);
    } else if (!shared) {
        errno = EINVAL;
        return -1;
    }
    darwin_exec_register((uintptr_t)address, rounded, false);
    return 0;
}
DARWIN_SHIM(munmap)

int shim_mprotect(void *address, size_t size, int protection) {
    if (!range_valid(address, size)) {
        return -1;
    }
    // Executable memory is only memory the interpreter runs code from.
    if ((protection & PROT_EXEC) != 0 && !darwin_interpreting) {
        errno = EACCES;
        return -1;
    }
    size_t rounded = DARWIN_PAGE_ROUND(size);
    if (range_classify(address, rounded) == RANGE_NONE) {
        errno = ENOMEM;
        return -1;
    }
    if (mprotect(address, rounded, protection & (PROT_READ | PROT_WRITE)) != 0) {
        return -1;
    }
    darwin_exec_register((uintptr_t)address, rounded, (protection & PROT_EXEC) != 0);
    return 0;
}
DARWIN_SHIM(mprotect)

int shim_msync(void *address, size_t size, int flags) {
    if (!range_valid(address, size)) {
        return -1;
    }
    size_t rounded = DARWIN_PAGE_ROUND(size);
    switch (range_classify(address, rounded)) {
    case RANGE_SHARED:
        return msync(address, rounded, flags);
    case RANGE_PRIVATE:
        return 0;
    case RANGE_NONE:
        break;
    }
    errno = ENOMEM;
    return -1;
}
DARWIN_SHIM(msync)

int shim_madvise(void *address, size_t size, int advice) {
    if (!range_valid(address, size)) {
        return -1;
    }
    size_t rounded = DARWIN_PAGE_ROUND(size);
    if (range_classify(address, rounded) == RANGE_NONE) {
        errno = ENOMEM;
        return -1;
    }
    return madvise(address, rounded, advice);
}
DARWIN_SHIM(madvise)

int shim_posix_madvise(void *address, size_t size, int advice) {
    return shim_madvise(address, size, advice) == 0 ? 0 : errno;
}
DARWIN_SHIM(posix_madvise)

int shim_mlock(const void *address, size_t size) {
    (void)address;
    (void)size;
    return 0;
}
DARWIN_SHIM(mlock)

int shim_munlock(const void *address, size_t size) {
    (void)address;
    (void)size;
    return 0;
}
DARWIN_SHIM(munlock)

int shim_mlockall(int flags) {
    (void)flags;
    return 0;
}
DARWIN_SHIM(mlockall)

int shim_munlockall(void) {
    return 0;
}
DARWIN_SHIM(munlockall)

int shim_minherit(void *address, size_t size, int inheritance) {
    (void)address;
    (void)size;
    (void)inheritance;
    return 0;
}
DARWIN_SHIM(minherit)

kern_return_t shim_vm_inherit(vm_map_t task, vm_address_t address, vm_size_t size, vm_inherit_t inheritance) {
    (void)task;
    (void)address;
    (void)size;
    (void)inheritance;
    return KERN_SUCCESS;
}
DARWIN_SHIM(vm_inherit)

// MARK: - Mach virtual memory

// Places `rounded` bytes of a mach_vm_map or mach_vm_remap call: at the owned pages at `*address` for VM_FLAGS_FIXED,
// otherwise at new pages aligned to `mask`.
static kern_return_t pages_place(darwin_domain *domain, mach_vm_address_t *address, size_t rounded,
                                 mach_vm_offset_t mask, int flags) {
    if ((flags & VM_FLAGS_ANYWHERE) == 0) {
        uint8_t *pages = (uint8_t *)*address;
        return range_valid(pages, rounded) && darwin_pages_owned(domain, pages, rounded) ? KERN_SUCCESS : KERN_NO_SPACE;
    }
    size_t alignment = (size_t)mask + 1 > DARWIN_PAGE_SIZE ? (size_t)mask + 1 : DARWIN_PAGE_SIZE;
    size_t padding = alignment - DARWIN_PAGE_SIZE;
    uint8_t *block = darwin_pages_alloc(domain, rounded + padding);
    if (block == nullptr) {
        return KERN_NO_SPACE;
    }
    uint8_t *pages = (uint8_t *)(((uintptr_t)block + alignment - 1) & ~(uintptr_t)(alignment - 1));
    if (pages > block) {
        darwin_pages_free(domain, block, (size_t)(pages - block));
    }
    if (block + rounded + padding > pages + rounded) {
        darwin_pages_free(domain, pages + rounded, (size_t)(block + rounded + padding - (pages + rounded)));
    }
    *address = (mach_vm_address_t)pages;
    return KERN_SUCCESS;
}

// Anonymous memory only, allocated like private mmap(2) memory. Executable protections are unavailable.
kern_return_t shim_mach_vm_map(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size, mach_vm_offset_t mask,
                               int flags, mem_entry_name_port_t object, memory_object_offset_t offset, boolean_t copy,
                               vm_prot_t current, vm_prot_t maximum, vm_inherit_t inheritance) {
    (void)task;
    (void)offset;
    (void)copy;
    (void)maximum;
    (void)inheritance;
    if (object != MEMORY_OBJECT_NULL || size == 0) {
        return KERN_INVALID_ARGUMENT;
    }
    if ((current & VM_PROT_EXECUTE) != 0 && !darwin_interpreting) {
        return KERN_PROTECTION_FAILURE;
    }
    darwin_domain *domain = darwin_domain_current();
    size_t rounded = DARWIN_PAGE_ROUND(size);
    kern_return_t result = pages_place(domain, address, rounded, mask, flags);
    if (result != KERN_SUCCESS) {
        return result;
    }
    uint8_t *pages = (uint8_t *)*address;
    if (mmap(pages, rounded, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) == MAP_FAILED) {
        if ((flags & VM_FLAGS_ANYWHERE) != 0) {
            darwin_pages_free(domain, pages, rounded);
        }
        return KERN_RESOURCE_SHORTAGE;
    }
    int protection = current & (VM_PROT_READ | VM_PROT_WRITE);
    if (protection != (PROT_READ | PROT_WRITE)) {
        mprotect(pages, rounded, protection);
    }
    darwin_exec_register((uintptr_t)pages, rounded, (current & VM_PROT_EXECUTE) != 0);
    return KERN_SUCCESS;
}
DARWIN_SHIM(mach_vm_map)

// Copies of memory of the task only: the copy is taken at once instead of on write. Shared remappings are unavailable.
kern_return_t shim_mach_vm_remap(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size,
                                 mach_vm_offset_t mask, int flags, vm_map_t source_task, mach_vm_address_t source,
                                 boolean_t copy, vm_prot_t *current, vm_prot_t *maximum, vm_inherit_t inheritance) {
    (void)task;
    (void)source_task;
    (void)inheritance;
    if (!copy || size == 0) {
        return KERN_INVALID_ARGUMENT;
    }
    uintptr_t base = source & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1);
    size_t rounded = DARWIN_PAGE_ROUND(source + size - base);
    darwin_domain *domain = darwin_domain_current();
    kern_return_t result = pages_place(domain, address, rounded, mask, flags);
    if (result != KERN_SUCCESS) {
        return result;
    }
    uint8_t *pages = (uint8_t *)*address;
    mprotect(pages, rounded, PROT_READ | PROT_WRITE);
    memmove(pages, (const void *)base, rounded);
    *address = (mach_vm_address_t)pages + (source - base);
    *current = VM_PROT_READ | VM_PROT_WRITE;
    *maximum = VM_PROT_READ | VM_PROT_WRITE;
    return KERN_SUCCESS;
}
DARWIN_SHIM(mach_vm_remap)

// Maximum protections are not tracked, and executable protections are unavailable.
kern_return_t shim_mach_vm_protect(vm_map_t task, mach_vm_address_t address, mach_vm_size_t size,
                                   boolean_t set_maximum, vm_prot_t protection) {
    (void)task;
    if (set_maximum) {
        return KERN_SUCCESS;
    }
    if ((protection & VM_PROT_EXECUTE) != 0 && !darwin_interpreting) {
        return KERN_PROTECTION_FAILURE;
    }
    void *pages = (void *)address;
    size_t rounded = DARWIN_PAGE_ROUND(size);
    if (!range_valid(pages, rounded) || range_classify(pages, rounded) == RANGE_NONE) {
        return KERN_INVALID_ADDRESS;
    }
    if (mprotect(pages, rounded, protection & (VM_PROT_READ | VM_PROT_WRITE)) != 0) {
        return KERN_PROTECTION_FAILURE;
    }
    darwin_exec_register((uintptr_t)pages, rounded, (protection & VM_PROT_EXECUTE) != 0);
    return KERN_SUCCESS;
}
DARWIN_SHIM(mach_vm_protect)

// Code that guests write into memory they mapped executable runs in the interpreter, which drops what it decoded there.
void shim_sys_icache_invalidate(void *start, size_t length) {
    darwin_interp_invalidate((uintptr_t)start, length);
}
DARWIN_SHIM(sys_icache_invalidate)
