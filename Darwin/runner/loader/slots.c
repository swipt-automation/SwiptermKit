#include "runner/loader/slots.h"

#include "shared/hold.h"
#include "shared/mach_vm_compat.h"

#include <copyfile.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif

extern const void *_dyld_get_shared_cache_range(size_t *size);

enum : uintptr_t { ADDRESS_MASK = 0x00007fffffffffffULL };

enum : size_t {
    TABLE_GAP = 8,
    CALL_SEARCH = 0x10000,
};

typedef struct {
    uintptr_t start;
    uintptr_t end;
} addr_range;

typedef struct {
    const uintptr_t *start;
    const uintptr_t *end;
    bool is_auth;
} slot_range;

static pthread_mutex_t slots_lock;
static pthread_once_t lock_once = PTHREAD_ONCE_INIT;
static darwin_slot_change *changes;
static size_t change_count;
static uintptr_t cache_start, cache_end;
static addr_range *rx_regions;
static size_t rx_region_count;
static addr_range *data_regions;
static size_t data_region_count;
static slot_range *ranges;
static size_t range_count;
static size_t last_range;

static void init_lock(void) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&slots_lock, &attr);
    pthread_mutexattr_destroy(&attr);
}

static uintptr_t strip_ptr(uintptr_t value) {
#if __has_feature(ptrauth_calls)
    return (uintptr_t)ptrauth_strip((void *)value, ptrauth_key_asia);
#else
    return value & ADDRESS_MASK;
#endif
}

static uintptr_t sign_slot(uintptr_t replacement, const uintptr_t *slot, bool is_auth) {
#if __has_feature(ptrauth_calls)
    void *raw = ptrauth_strip((void *)replacement, ptrauth_key_asia);
    return is_auth ? (uintptr_t)ptrauth_sign_unauthenticated(raw, ptrauth_key_asia, slot) : (uintptr_t)raw;
#else
    (void)slot;
    (void)is_auth;
    return replacement;
#endif
}

static int compare(const void *left, const void *right) {
    uintptr_t a = ((const darwin_slot_change *)left)->function;
    uintptr_t b = ((const darwin_slot_change *)right)->function;
    return a < b ? -1 : a > b;
}

static bool in_cache(uintptr_t address) {
    return address >= cache_start && address < cache_end;
}

static void append_region(addr_range **list, size_t *count, uintptr_t start, uintptr_t end) {
    if (*count > 0 && (*list)[*count - 1].end == start) {
        (*list)[*count - 1].end = end;
        return;
    }
    addr_range *grown = reallocf(*list, (*count + 1) * sizeof(**list));
    if (grown == nullptr) {
        *list = nullptr;
        *count = 0;
        return;
    }
    *list = grown;
    (*list)[(*count)++] = (addr_range){.start = start, .end = end};
}

static bool query_region(uintptr_t target, uintptr_t *start_out, uintptr_t *end_out, vm_prot_t *prot_out) {
    vm_address_t addr = (vm_address_t)target;
    vm_size_t size = 0;
    natural_t depth = 0;
    for (;;) {
        vm_region_submap_short_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
        kern_return_t kr =
            vm_region_recurse_64(mach_task_self(), &addr, &size, &depth, (vm_region_info_t)&info, &count);
        if (kr != KERN_SUCCESS || size == 0 || addr > (vm_address_t)target) {
            return false;
        }
        if (info.is_submap) {
            ++depth;
            continue;
        }
        if (start_out != nullptr) {
            *start_out = (uintptr_t)addr;
        }
        if (end_out != nullptr) {
            *end_out = (uintptr_t)(addr + size);
        }
        if (prot_out != nullptr) {
            *prot_out = info.protection;
        }
        return true;
    }
}

static void scan_cache_regions(void) {
    vm_address_t addr = cache_start;
    natural_t depth = 0;
    while (addr < cache_end) {
        vm_size_t size = 0;
        vm_region_submap_short_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
        kern_return_t kr =
            vm_region_recurse_64(mach_task_self(), &addr, &size, &depth, (vm_region_info_t)&info, &count);
        if (kr != KERN_SUCCESS || size == 0 || addr >= cache_end) {
            break;
        }
        if (info.is_submap) {
            ++depth;
            continue;
        }
        uintptr_t start = MAX((uintptr_t)addr, cache_start);
        uintptr_t end = MIN((uintptr_t)(addr + size), cache_end);
        if (start < end && (info.protection & VM_PROT_READ) != 0) {
            if ((info.protection & VM_PROT_EXECUTE) != 0) {
                append_region(&rx_regions, &rx_region_count, start, end);
            } else {
                append_region(&data_regions, &data_region_count, start, end);
            }
        }
        if (addr + size <= addr) {
            break;
        }
        addr += size;
    }
}

static const addr_range *find_region(const addr_range *list, size_t count, uintptr_t address) {
    size_t low = 0, high = count;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (address < list[mid].start) {
            high = mid;
        } else if (address >= list[mid].end) {
            low = mid + 1;
        } else {
            return &list[mid];
        }
    }
    return nullptr;
}

static const darwin_slot_change *change_of(uintptr_t value) {
    if (change_count == 0) {
        return nullptr;
    }
    darwin_slot_change key = {.function = strip_ptr(value)};
    return key.function < changes[0].function || key.function > changes[change_count - 1].function
               ? nullptr
               : bsearch(&key, changes, change_count, sizeof(*changes), compare);
}

static int64_t signed_field(uint32_t value, unsigned shift, unsigned width) {
    return (int64_t)((uint64_t)value << (64 - shift - width)) >> (64 - width);
}

static const uintptr_t *slot_of_stub(const uint32_t *code, size_t remaining, bool *is_auth) {
    if (remaining < 3 || (code[0] & 0x9f000000) != 0x90000000) {
        return nullptr;
    }
    int64_t pages = signed_field(code[0], 5, 19) * 4 + ((code[0] >> 29) & 3);
    uintptr_t address = ((uintptr_t)code & ~(uintptr_t)0xfff) + (uintptr_t)(pages * 0x1000);
    uint32_t base = code[0] & 0x1f;
    uint32_t load = code[1];
    uint32_t branch = code[2];
    if ((load & 0xffc003ff) == (0x91000000 | base << 5 | base)) {
        if (remaining < 4) {
            return nullptr;
        }
        address += (load >> 10) & 0xfff;
        load = code[2];
        branch = code[3];
    }
    address += ((load >> 10) & 0xfff) * sizeof(uintptr_t);
    if ((load & 0xffc003e0) != (0xf9400000 | base << 5) || (address % sizeof(uintptr_t)) != 0 ||
        find_region(data_regions, data_region_count, address) == nullptr) {
        return nullptr;
    }
    if (is_auth != nullptr) {
        bool is_br = (branch & 0xfffffc1f) == 0xd61f0000;
        bool is_braa = (branch & 0xfffffc00) == 0xd71f0800;
        bool is_braaz = (branch & 0xfffffc1f) == 0xd61f081f;
        if (!is_br && !is_braa && !is_braaz) {
            return nullptr;
        }
        *is_auth = is_braa;
    }
    return (const uintptr_t *)address;
}

static const uintptr_t *slot_of_call(const uint32_t *code, const uint32_t *text, const uint32_t *end, bool *is_auth) {
    if ((*code & 0x7c000000) != 0x14000000) {
        return nullptr;
    }
    const uint32_t *stub = code + signed_field(*code, 0, 26);
    if (stub >= text && stub < end) {
        return nullptr;
    }
    const addr_range *rx = find_region(rx_regions, rx_region_count, (uintptr_t)stub);
    if (rx == nullptr) {
        return nullptr;
    }
    return slot_of_stub(stub, (rx->end - (uintptr_t)stub) / sizeof(*stub), is_auth);
}

static bool page_is_writable(uintptr_t page) {
    vm_prot_t prot = 0;
    return query_region(page, nullptr, nullptr, &prot) && (prot & VM_PROT_WRITE) != 0;
}

static void change_page(uintptr_t page, const slot_range *slots) {
    const uintptr_t *start = MAX((const uintptr_t *)page, slots->start);
    const uintptr_t *end = MIN((const uintptr_t *)(page + vm_page_size), slots->end);
    bool needed = false;
    for (const uintptr_t *slot = start; slot < end; ++slot) {
        if (change_of(*slot) != nullptr) {
            needed = true;
            break;
        }
    }
    if (!needed) {
        return;
    }
    if (page_is_writable(page)) {
        for (const uintptr_t *slot = start; slot < end; ++slot) {
            const darwin_slot_change *change = change_of(*slot);
            if (change != nullptr) {
                *(uintptr_t *)slot = sign_slot(change->replacement, slot, slots->is_auth);
            }
        }
        return;
    }
    mach_vm_address_t copy = 0;
    if (mach_vm_allocate(mach_task_self(), &copy, vm_page_size, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) {
        return;
    }
    memcpy((void *)copy, (const void *)page, vm_page_size);
    for (const uintptr_t *slot = start; slot < end; ++slot) {
        const darwin_slot_change *change = change_of(*slot);
        if (change != nullptr) {
            *(uintptr_t *)(copy + ((uintptr_t)slot - page)) = sign_slot(change->replacement, slot, slots->is_auth);
        }
    }
    mach_vm_protect(mach_task_self(), copy, vm_page_size, false, VM_PROT_READ);
    mach_vm_address_t target = page;
    vm_prot_t current = 0, maximum = 0;
    // A17 Pro+ TPRO rejects vm_protect(VM_PROT_COPY) on shared-cache GOT pages.
    kern_return_t kr = mach_vm_remap(mach_task_self(), &target, vm_page_size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                     mach_task_self(), copy, false, &current, &maximum, VM_INHERIT_COPY);
    mach_vm_deallocate(mach_task_self(), copy, vm_page_size);
    if (kr == KERN_SUCCESS) {
        return;
    }
    if (mach_vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) !=
        KERN_SUCCESS) {
        return;
    }
    for (const uintptr_t *slot = start; slot < end; ++slot) {
        const darwin_slot_change *change = change_of(*slot);
        if (change != nullptr) {
            *(uintptr_t *)slot = sign_slot(change->replacement, slot, slots->is_auth);
        }
    }
    mach_vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ);
}

static void change_slots(const slot_range *slots) {
    for (uintptr_t page = (uintptr_t)slots->start & ~(vm_page_size - 1); page < (uintptr_t)slots->end;
         page += vm_page_size) {
        change_page(page, slots);
    }
}

static bool range_covered(const uintptr_t *start, const uintptr_t *end) {
    if (last_range < range_count && start >= ranges[last_range].start && end <= ranges[last_range].end) {
        return true;
    }
    for (size_t i = 0; i < range_count; ++i) {
        if (start >= ranges[i].start && end <= ranges[i].end) {
            last_range = i;
            return true;
        }
    }
    return false;
}

static void add_range(const uintptr_t *start, const uintptr_t *end, bool is_auth) {
    if (start >= end || range_covered(start, end)) {
        return;
    }
    slot_range found = {.start = start, .end = end, .is_auth = is_auth};
    change_slots(&found);
    slot_range *grown = reallocf(ranges, (range_count + 1) * sizeof(*ranges));
    if (grown == nullptr) {
        ranges = nullptr;
        range_count = 0;
        return;
    }
    ranges = grown;
    ranges[range_count++] = found;
}

static const uintptr_t *bounded_edge(const uintptr_t *slot, const uintptr_t *low, const uintptr_t *high,
                                     ptrdiff_t step) {
    const uintptr_t *edge = slot;
    for (size_t gap = 0; gap < TABLE_GAP; ++gap) {
        const uintptr_t *next = slot + step;
        if (next < low || next >= high) {
            break;
        }
        slot = next;
        if (in_cache(strip_ptr(*slot))) {
            edge = slot;
            gap = 0;
        }
    }
    return edge;
}

static void add_region_table(const uintptr_t *slot, bool is_auth) {
    if (range_covered(slot, slot + 1)) {
        return;
    }
    uintptr_t start = 0, end = 0;
    vm_prot_t prot = 0;
    if (!query_region((uintptr_t)slot, &start, &end, &prot) || (prot & VM_PROT_READ) == 0 ||
        (prot & VM_PROT_EXECUTE) != 0) {
        return;
    }
    const uintptr_t *low = (const uintptr_t *)MAX(start, cache_start);
    const uintptr_t *high = (const uintptr_t *)MIN(end, cache_end);
    add_range(bounded_edge(slot, low, high, -1), bounded_edge(slot, low, high, 1) + 1, is_auth);
}

static void library_added(const struct mach_header *header, intptr_t slide) {
    (void)slide;
    darwin_mutex_lock(&slots_lock);
    if (!in_cache((uintptr_t)header)) {
        darwin_mutex_unlock(&slots_lock);
        return;
    }
    const struct mach_header_64 *mh = (const void *)header;

    static const struct {
        const char *segment;
        const char *section;
        bool is_auth;
    } got_sections[] = {
        {"__AUTH_CONST", "__auth_got", true},
        {"__DATA_CONST", "__got", false},
        {"__DATA", "__la_symbol_ptr", false},
    };

    for (size_t i = 0; i < sizeof(got_sections) / sizeof(got_sections[0]); ++i) {
        unsigned long size = 0;
        const uint8_t *data = getsectiondata(mh, got_sections[i].segment, got_sections[i].section, &size);
        if (data != nullptr && size >= sizeof(uintptr_t)) {
            add_range((const uintptr_t *)data, (const uintptr_t *)(data + size), got_sections[i].is_auth);
        }
    }
    static const char *const stub_sections[] = {"__auth_stubs", "__stubs"};
    for (size_t i = 0; i < sizeof(stub_sections) / sizeof(stub_sections[0]); ++i) {
        unsigned long size = 0;
        const uint32_t *stubs = (const void *)getsectiondata(mh, "__TEXT", stub_sections[i], &size);
        if (stubs == nullptr || size < 12) {
            continue;
        }
        size_t words = size / sizeof(*stubs);
        for (size_t w = 0; w + 3 <= words; ++w) {
            bool is_auth = false;
            const uintptr_t *slot = slot_of_stub(&stubs[w], words - w, &is_auth);
            if (slot != nullptr && change_of(*slot) != nullptr) {
                add_range(slot, slot + 1, is_auth);
            }
        }
    }
    unsigned long size = 0;
    const uint32_t *text = (const void *)getsectiondata(mh, "__TEXT", "__text", &size);
    if (text != nullptr && size >= sizeof(*text)) {
        const uint32_t *end = text + size / sizeof(*text);
        for (const uint32_t *code = text; code < MIN(end, text + CALL_SEARCH); ++code) {
            bool is_auth = false;
            const uintptr_t *slot = slot_of_call(code, text, end, &is_auth);
            if (slot != nullptr && !range_covered(slot, slot + 1)) {
                add_region_table(slot, is_auth);
            }
        }
    }
    darwin_mutex_unlock(&slots_lock);
}

static void change_addresses_in(const void *function) {
    Dl_info library;
    unsigned long size = 0;
    if (dladdr(function, &library) == 0) {
        return;
    }
    const uint32_t *text = (const void *)getsectiondata(library.dli_fbase, "__TEXT", "__text", &size);
    if (text == nullptr || size < 12) {
        return;
    }
    const uint32_t *end = text + size / sizeof(*text);
    for (const uint32_t *code = text; code + 3 <= end; ++code) {
        const uintptr_t *slot = slot_of_stub(code, (size_t)(end - code), nullptr);
        if (slot != nullptr && change_of(*slot) != nullptr) {
            add_range(slot, slot + 1, false);
        }
    }
}

void darwin_slots_change(const darwin_slot_change *wanted, size_t count) {
    darwin_once(&lock_once, init_lock);
    darwin_mutex_lock(&slots_lock);
    bool first = change_count == 0;
    darwin_slot_change *grown = reallocf(changes, (change_count + count) * sizeof(*changes));
    if (grown == nullptr) {
        changes = nullptr;
        change_count = 0;
        darwin_mutex_unlock(&slots_lock);
        return;
    }
    changes = grown;
    for (size_t i = 0; i < count; ++i) {
        changes[change_count + i] = (darwin_slot_change){
            .function = strip_ptr(wanted[i].function),
            .replacement = wanted[i].replacement,
        };
    }
    change_count += count;
    qsort(changes, change_count, sizeof(*changes), compare);
    for (size_t i = 0; i < range_count; ++i) {
        change_slots(&ranges[i]);
    }
    if (first) {
        size_t size = 0;
        cache_start = (uintptr_t)_dyld_get_shared_cache_range(&size);
        cache_end = cache_start + size;
        scan_cache_regions();
        _dyld_register_func_for_add_image(library_added);
        change_addresses_in(copyfile);
    }
    darwin_mutex_unlock(&slots_lock);
}
