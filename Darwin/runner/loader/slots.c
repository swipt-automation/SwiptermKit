#include "runner/loader/slots.h"

#include "shared/log.h"
#include "shared/mach_vm_compat.h"
#include "shared/region.h"

#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_error.h>
#include <string.h>
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif

extern const void *_dyld_get_shared_cache_range(size_t *size);

static uintptr_t sign(uintptr_t function, uintptr_t address, const darwin_host_slot *slot) {
#if __has_feature(ptrauth_calls)
    void *code = ptrauth_strip((void *)function, ptrauth_key_asia);
    if (!slot->authenticated) {
        return (uintptr_t)code;
    }
    ptrauth_extra_data_t discriminator = !slot->address_diversity ? slot->discriminator
                                         : slot->discriminator == 0
                                             ? address
                                             : ptrauth_blend_discriminator((void *)address, slot->discriminator);
    return (uintptr_t)ptrauth_sign_unauthenticated(code, ptrauth_key_asia, discriminator);
#else
    (void)address;
    (void)slot;
    return function;
#endif
}

int darwin_slots_change(const darwin_host_table *table, uint32_t first, uint32_t last,
                        const uintptr_t replacements[DARWIN_HOST_FUNCTIONS], char **error_message) {
    if (first == last) {
        return 0;
    }
    size_t size;
    const uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&size);
    const darwin_host_page *pages = darwin_host_table_pages(table);
    const darwin_host_slot *slots = darwin_host_table_slots(table);
    const mach_port_t task = mach_task_self();
    mach_vm_address_t copies = 0;
    size = (size_t)(last - first) * DARWIN_PAGE_SIZE;
    kern_return_t result = mach_vm_allocate(task, &copies, size, VM_FLAGS_ANYWHERE);
    if (result != KERN_SUCCESS) {
        darwin_set_error(error_message, "allocate %zu bytes for pages of the dyld shared cache: %s", size,
                         mach_error_string(result));
        return ENOMEM;
    }
    int error = 0;
    for (uint32_t i = first; i < last && error == 0; ++i) {
        const uintptr_t page = cache + (uintptr_t)pages[i].number * DARWIN_PAGE_SIZE;
        void (^change)(uintptr_t) = ^(uintptr_t target) {
            for (uint32_t j = pages[i].first_slot; j < pages[i + 1].first_slot; ++j) {
                const uintptr_t replacement = replacements[slots[j].function];
                const size_t offset = slots[j].offset * sizeof(uintptr_t);
                if (replacement != 0) {
                    *(uintptr_t *)(target + offset) = sign(replacement, page + offset, &slots[j]);
                }
            }
        };
        darwin_region region;
        if (darwin_region_at(page, &region) != KERN_SUCCESS || (region.info.protection & VM_PROT_READ) == 0) {
            darwin_set_error(error_message, "change page %#x of the dyld shared cache: not mapped", pages[i].number);
            error = EFAULT;
            continue;
        }
        if ((region.info.protection & VM_PROT_WRITE) != 0) {
            change(page);
            continue;
        }
        const mach_vm_address_t copy = copies + (mach_vm_address_t)(i - first) * DARWIN_PAGE_SIZE;
        memcpy((void *)copy, (const void *)page, DARWIN_PAGE_SIZE);
        change((uintptr_t)copy);
        mach_vm_protect(task, copy, DARWIN_PAGE_SIZE, false, VM_PROT_READ);
        mach_vm_address_t target = page;
        vm_prot_t current = 0, maximum = 0;
        // A17 Pro+ TPRO rejects vm_protect(VM_PROT_COPY) on shared-cache GOT pages.
        if (mach_vm_remap(task, &target, DARWIN_PAGE_SIZE, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, task, copy, false,
                          &current, &maximum, VM_INHERIT_COPY) == KERN_SUCCESS) {
            continue;
        }
        result = mach_vm_protect(task, page, DARWIN_PAGE_SIZE, false, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
        if (result != KERN_SUCCESS) {
            darwin_set_error(error_message, "change page %#x of the dyld shared cache: %s", pages[i].number,
                             mach_error_string(result));
            error = EACCES;
            continue;
        }
        change(page);
        mach_vm_protect(task, page, DARWIN_PAGE_SIZE, false, VM_PROT_READ);
    }
    mach_vm_deallocate(task, copies, size);
    return error;
}
