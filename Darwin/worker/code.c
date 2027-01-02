#include "worker/code.h"

#include "shared/allocation.h"
#include "shared/gate.h"
#include "shared/region.h"
#include "worker/arena.h"

#include <string.h>
#include <sys/param.h>

static code_range *ranges;
static size_t range_count;
static size_t range_capacity;

code_range *code_end(void) {
    return ranges + range_count;
}

code_range *code_find(uint64_t address) {
    size_t low = 0, high = range_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (ranges[middle].address + ranges[middle].size <= address) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return ranges + low;
}

bool code_overlaps(uint64_t address, uint64_t size) {
    const code_range *range = code_find(address);
    return range < code_end() && range->address < address + size;
}

static void insert(size_t index, code_range range) {
    if (range_count == range_capacity) {
        range_capacity = MAX(range_capacity * 2, 64);
        ranges = process_realloc(ranges, range_capacity * sizeof(*ranges));
        if (!ranges) {
            __builtin_trap();
        }
    }
    memmove(ranges + index + 1, ranges + index, (range_count - index) * sizeof(*ranges));
    ranges[index] = range;
    ++range_count;
}

static void erase(code_range *first, code_range *end) {
    for (code_range *range = first; range < end; ++range) {
        if (range->port) {
            mach_port_deallocate(mach_task_self(), range->port);
        }
    }
    memmove(first, end, (size_t)(code_end() - end) * sizeof(*first));
    range_count -= (size_t)(end - first);
}

static bool continues(const code_range *left, const code_range *right) {
    return left->address + left->size == right->address && left->kind == right->kind && left->used == right->used &&
           left->protection == right->protection && left->max_protection == right->max_protection &&
           left->map_jit == right->map_jit && left->port == right->port &&
           (!left->port || left->offset + (int64_t)left->size == right->offset) && left->modified == right->modified &&
           !right->start && left->prepared == right->prepared;
}

void code_add(code_range range) {
    insert((size_t)(code_find(range.address) - ranges), range);
    code_join(range.address, range.size);
}

static void split(uint64_t address) {
    code_range *range = code_find(address);
    if (range == code_end() || range->address >= address) {
        return;
    }
    code_range rest = *range;
    range->size = address - range->address;
    rest.address = address;
    rest.size -= range->size;
    rest.start = false;
    if (rest.port) {
        rest.offset += (int64_t)range->size;
        mach_port_mod_refs(mach_task_self(), rest.port, MACH_PORT_RIGHT_SEND, 1);
    }
    insert((size_t)(range + 1 - ranges), rest);
}

code_range *code_split(uint64_t address, uint64_t size) {
    split(address);
    split(address + size);
    return code_find(address);
}

void code_join(uint64_t address, uint64_t size) {
    code_range *range = code_find(address);
    if (range > ranges) {
        --range;
    }
    while (range + 1 < code_end() && range->address < address + size) {
        if (continues(range, range + 1)) {
            range->size += range[1].size;
            erase(range + 1, range + 2);
        } else {
            ++range;
        }
    }
}

void code_remove(uint64_t address, uint64_t size) {
    code_range *first = code_split(address, size);
    erase(first, code_find(address + size));
}

void code_copy(uint64_t source, uint64_t size, uint64_t target) {
    uint64_t end = source + size;
    while (source < end) {
        const code_range *range = code_find(source);
        if (range == code_end() || range->address >= end) {
            return;
        }
        uint64_t first = MAX(range->address, source), limit = MIN(range->address + range->size, end);
        if (range->used) {
            code_range copy = *range;
            copy.address = target + (first - (end - size));
            copy.size = limit - first;
            copy.offset += (int64_t)(first - range->address);
            darwin_region region;
            if (darwin_region_at(copy.address, &region) == KERN_SUCCESS) {
                copy.protection = region.info.protection & VM_PROT_ALL;
                copy.max_protection = region.info.max_protection & VM_PROT_ALL;
            }
            copy.modified |= (copy.protection & VM_PROT_WRITE) != 0;
            if (copy.port) {
                mach_port_mod_refs(mach_task_self(), copy.port, MACH_PORT_RIGHT_SEND, 1);
            }
            code_add(copy);
        }
        source = limit;
    }
}

void code_release(uint64_t address, uint64_t size) {
    uint64_t end = address + size;
    if (!code_overlaps(address, size)) {
        return;
    }
    code_range *range = code_split(address, size);
    for (; range < code_end() && range->address < end; ++range) {
        range->used = false;
    }
    if (range < code_end() && range->address == end && range->kind == CODE_JIT) {
        range->start = true;
    }
    code_join(address, size);
}

kern_return_t code_check(const code_range *part, bool set_maximum, vm_prot_t protection) {
    const vm_prot_t write_execute = VM_PROT_WRITE | VM_PROT_EXECUTE;
    if (!part->used) {
        return KERN_INVALID_ADDRESS;
    }
    // XNU maps a copy for VM_PROT_COPY, which may do anything (osfmk/vm/vm_map.c, vm_map_protect).
    bool copy = part->kind == CODE_FILE && !set_maximum && (protection & VM_PROT_COPY);
    if (!copy && (protection & VM_PROT_ALL & ~part->max_protection)) {
        return KERN_PROTECTION_FAILURE;
    }
    if (set_maximum || !(protection & VM_PROT_EXECUTE)) {
        return KERN_SUCCESS;
    }
    bool both = (protection & write_execute) == write_execute;
    // The mapping stays one of the file for the kernel, which does not execute what the program wrote there.
    bool allowed = part->kind == CODE_FILE ? !both && !part->modified : !both || part->map_jit;
    return allowed ? KERN_SUCCESS : KERN_PROTECTION_FAILURE;
}

bool code_part(uintptr_t *cursor, uintptr_t end, code_range *part) {
    uintptr_t address = *cursor;
    if (address >= end) {
        return false;
    }
    const code_range *range = code_find(address);
    if (range == code_end() || range->address >= end) {
        *part = (code_range){.address = address, .size = end - address};
    } else if (range->address > address) {
        *part = (code_range){.address = address, .size = range->address - address};
    } else {
        uint64_t skipped = address - range->address;
        *part = *range;
        part->address = address;
        part->size = MIN(range->size - skipped, end - address);
        part->offset += (int64_t)skipped;
        part->start &= !skipped;
    }
    *cursor = part->address + part->size;
    return true;
}

bool code_next(uintptr_t *cursor, uintptr_t end, code_range *part) {
    arena_lock();
    bool found = code_part(cursor, end, part);
    arena_unlock();
    return found;
}
DARWIN_ENTRY(code_next)
