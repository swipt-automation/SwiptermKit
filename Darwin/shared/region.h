#pragma once

#include <mach/mach.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uintptr_t start;
    size_t size;
    vm_region_submap_short_info_data_64_t info;
} darwin_region;

static inline kern_return_t darwin_region_at(uintptr_t address, darwin_region *region) {
    vm_address_t start = address;
    vm_size_t size;
    natural_t depth = UINT32_MAX;
    mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
    kern_return_t result =
        vm_region_recurse_64(mach_task_self(), &start, &size, &depth, (vm_region_recurse_info_t)&region->info, &count);
    if (result != KERN_SUCCESS) {
        return result;
    }
    if (start > address) {
        return KERN_INVALID_ADDRESS;
    }
    region->start = start;
    region->size = size;
    return KERN_SUCCESS;
}
