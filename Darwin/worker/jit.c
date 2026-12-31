#include "worker/jit.h"

#include "runner/runtime.h"
#include "shared/hold.h"
#include "shared/log.h"
#include "shared/mach_vm_compat.h"
#include "worker/arena.h"
#include "worker/control.h"
#include "worker/process.h"
#include "worker/shim.h"

#include <dispatch/dispatch.h>
#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <unistd.h>

// The TXM of iOS 26 runs code in memory without a signature once a debugger wrote to each of its pages while they were
// executable. Such a mapping stays as it is for the life of the process, so writes go through a second mapping of its
// pages, and what a program unmaps is kept for its next request. Signed code that a program maps there stays as well,
// and its pages cannot be used again.

enum : size_t {
    SHARED_SIZE = 1 << 20,
    STUBS = 64,
    STUB_WORDS = 8,
    PAGES = ARENA_SIZE_EXTENDED / DARWIN_PAGE_SIZE,
    BLOCK_PAGES = (1 << 20) / DARWIN_PAGE_SIZE,
    BLOCKS = PAGES / BLOCK_PAGES,
};

typedef struct {
    uintptr_t address;
    size_t size;
} range;

static_assert(STUBS * STUB_WORDS * sizeof(uint32_t) <= DARWIN_PAGE_SIZE);

typedef struct {
    range range;
    uintptr_t alias;
} window;

extern void jit_perform(uint64_t registers[32], const void *vectors, const void *stub);
// Has the debugger that is attached prepare the memory, or detach when both ranges are empty, and returns zero once it
// did (libcoredevice, debugserver/session.go).
extern uint64_t jit_request(struct mach_vm_range first, struct mach_vm_range second);

static struct {
    os_unfair_lock lock;
    // The first one serves small requests, and its first page holds the stubs.
    window *windows;
    size_t window_capacity;
    size_t window_count;
    _Atomic bool pressure;
    // Set once the broker knows that the program needs a debugger.
    bool used;
    // Blocks that the program wrote to since it mapped them.
    uint64_t written[(BLOCKS + 63) / 64];
    uint64_t prepared[PAGES / 64];
    uint64_t signed_code[PAGES / 64];
    const uint32_t *stubs;
    uint32_t stub_instructions[STUBS];
} jit = {.lock = OS_UNFAIR_LOCK_INIT};

// MARK: - Pages

static size_t page_of(uintptr_t address) {
    return (address - arena_data) / DARWIN_PAGE_SIZE;
}

static uintptr_t address_of(size_t page) {
    return arena_data + page * DARWIN_PAGE_SIZE;
}

static bool is_set(const uint64_t *pages, size_t page) {
    return pages[page / 64] >> (page % 64) & 1;
}

static void set(uint64_t *pages, range range, bool value) {
    for (size_t page = page_of(range.address); page < page_of(range.address + range.size); ++page) {
        uint64_t bit = 1ull << (page % 64);
        pages[page / 64] = value ? pages[page / 64] | bit : pages[page / 64] & ~bit;
    }
}

static void set_written(size_t first, size_t end, bool value) {
    for (size_t block = first / BLOCK_PAGES; block <= (end - 1) / BLOCK_PAGES; ++block) {
        uint64_t bit = 1ull << (block % 64);
        jit.written[block / 64] = value ? jit.written[block / 64] | bit : jit.written[block / 64] & ~bit;
    }
}

// The pages around `page` that one jit_mmap returned.
static void find_mapping(size_t page, size_t *first, size_t *end) {
    *first = page;
    *end = page + 1;
    while (*first && !is_set(worker_control->jit_starts, *first) && is_set(worker_control->jit_pages, *first - 1)) {
        --*first;
    }
    while (*end < PAGES && is_set(worker_control->jit_pages, *end) && !is_set(worker_control->jit_starts, *end)) {
        ++*end;
    }
}

static bool needs_preparation(size_t page) {
    return is_set(worker_control->jit_pages, page) && !is_set(jit.prepared, page) && !is_set(jit.signed_code, page);
}

bool jit_contains(uintptr_t address, size_t size) {
    if (!worker_control->jit_shared || !size || !arena_data_range(address, size)) {
        return false;
    }
    for (size_t page = page_of(address); page <= page_of(address + size - 1); ++page) {
        if (!is_set(worker_control->jit_pages, page)) {
            return false;
        }
    }
    return true;
}

bool jit_is_prepared(uintptr_t address) {
    if (!arena_data_range(address, 1)) {
        return false;
    }
    size_t page = page_of(address);
    return is_set(jit.prepared, page) || is_set(jit.signed_code, page);
}

bool jit_is_used(void) {
    if (!worker_control->jit_shared) {
        return false;
    }
    size_t stubs = page_of(worker_control->jit_shared);
    for (size_t index = 0; index < PAGES / 64; ++index) {
        uint64_t used = worker_control->jit_pages[index] & (jit.prepared[index] | jit.signed_code[index]);
        if (index == stubs / 64) {
            used &= ~(1ull << (stubs % 64));
        }
        if (used) {
            return true;
        }
    }
    return false;
}

static window *window_of(uintptr_t address) {
    for (size_t index = 0; index < jit.window_count; ++index) {
        if (address - jit.windows[index].range.address < jit.windows[index].range.size) {
            return &jit.windows[index];
        }
    }
    return nullptr;
}

static uintptr_t alias_of(uintptr_t address) {
    const window *window = window_of(address);
    return window->alias + (address - window->range.address);
}

static window *add_window(range range) {
    if (jit.window_count == jit.window_capacity) {
        size_t capacity = jit.window_capacity ? jit.window_capacity * 2 : 1;
        window *windows = realloc(jit.windows, capacity * sizeof(*windows));
        if (!windows) {
            return nullptr;
        }
        jit.windows = windows;
        jit.window_capacity = capacity;
    }
    void *alias = mmap(nullptr, range.size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (alias == MAP_FAILED) {
        return nullptr;
    }
    window *window = &jit.windows[jit.window_count++];
    window->range = range;
    window->alias = (uintptr_t)alias;
    return window;
}

static window *reserve_window(size_t size) {
    void *address = arena_mmap_aligned(size, DARWIN_PAGE_SIZE, PROT_NONE, 0);
    if (address == MAP_FAILED) {
        return nullptr;
    }
    window *window = add_window((range){(uintptr_t)address, size});
    if (!window) {
        arena_munmap(address, size);
    }
    return window;
}

static bool reserve_shared(void) {
    if (jit.window_count) {
        return true;
    }
    if (!jit_listen()) {
        return false;
    }
    const window *shared = worker_control->jit_shared ? add_window((range){worker_control->jit_shared, SHARED_SIZE})
                                                      : reserve_window(SHARED_SIZE);
    if (shared) {
        set(worker_control->jit_pages, (range){shared->range.address, DARWIN_PAGE_SIZE}, true);
        worker_control->jit_shared = shared->range.address;
        dispatch_source_t pressure = dispatch_source_create(
            DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
            DISPATCH_MEMORYPRESSURE_NORMAL | DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
            dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
        dispatch_source_set_event_handler(pressure, ^{
            jit.pressure = (dispatch_source_get_data(pressure) &
                            (DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL)) != 0;
        });
        dispatch_activate(pressure);
    }
    return shared != nullptr;
}

static uintptr_t find_unused(size_t size) {
    for (size_t index = 0; index < jit.window_count; ++index) {
        const range *range = &jit.windows[index].range;
        size_t unused = 0;
        for (size_t page = page_of(range->address); page < page_of(range->address + range->size); ++page) {
            bool used = is_set(worker_control->jit_pages, page) || is_set(jit.signed_code, page);
            unused = used ? 0 : unused + DARWIN_PAGE_SIZE;
            if (unused == size) {
                return address_of(page + 1) - size;
            }
        }
    }
    return 0;
}

// MARK: - Preparation

static int map_alias(range range) {
    mach_vm_address_t alias = alias_of(range.address);
    vm_prot_t protection, maximum;
    if (mach_vm_remap(mach_task_self(), &alias, range.size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                      range.address, false, &protection, &maximum, VM_INHERIT_NONE) != KERN_SUCCESS) {
        return ENOMEM;
    }
    if (mprotect((void *)alias, range.size, PROT_READ | PROT_WRITE) != 0) {
        return errno;
    }
    mlock((void *)alias, range.size);
    for (size_t offset = 0; offset < range.size; offset += DARWIN_PAGE_SIZE) {
        *(uint8_t *)(alias + offset) = 0;
    }
    return 0;
}

static bool is_traced(void) {
    struct kinfo_proc process;
    size_t size = sizeof(process);
    return sysctl((int[]){CTL_KERN, KERN_PROC, KERN_PROC_PID, (getpid)()}, 4, &process, &size, nullptr, 0) == 0 &&
           (process.kp_proc.p_flag & P_TRACED);
}

static int need_debugger(char *message, size_t capacity) {
    if (jit.used) {
        return 0;
    }
    int error = darwin_client_use_jit(worker_process.broker, is_traced(), message, capacity);
    if (error) {
        return error;
    }
    jit.used = is_traced();
    return jit.used ? 0 : EPERM;
}

// The memory that the child of a fork inherited is copied to `inherited` first, which is as long as `memory`.
static bool prepare_mappings(struct mach_vm_range *memory, size_t count, mach_vm_address_t *inherited) {
    char message[256] = {};
    int error = need_debugger(message, sizeof(message));
    size_t mapped = 0;
    for (; !error && mapped < count; ++mapped) {
        void *address = (void *)memory[mapped].min_address;
        size_t size = memory[mapped].max_address - memory[mapped].min_address;
        vm_prot_t protection, maximum;
        if (inherited &&
            mach_vm_remap(mach_task_self(), &inherited[mapped], size, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                          (mach_vm_address_t)address, true, &protection, &maximum, VM_INHERIT_NONE) != KERN_SUCCESS) {
            error = ENOMEM;
        } else if (mmap(address, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) ==
                       MAP_FAILED ||
                   mprotect(address, size, PROT_READ | PROT_EXEC) != 0) {
            error = errno;
        }
    }
    for (size_t i = 0; !error && i < count; i += 2) {
        const struct mach_vm_range second = i + 1 < count ? memory[i + 1] : (struct mach_vm_range){};
        if (jit_request(memory[i], second)) {
            error = EIO;
        }
    }
    for (size_t i = 0; i < mapped; ++i) {
        range part = {memory[i].min_address, memory[i].max_address - memory[i].min_address};
        if (!error) {
            error = map_alias(part);
        }
        if (error) {
            mmap((void *)part.address, part.size, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        } else {
            set(jit.prepared, part, true);
        }
        if (inherited && inherited[i]) {
            if (!error) {
                memcpy((void *)alias_of(part.address), (const void *)inherited[i], part.size);
                sys_icache_invalidate((void *)part.address, part.size);
            }
            mach_vm_deallocate(mach_task_self(), inherited[i], part.size);
        }
    }
    if (error) {
        darwin_log("JIT: %s\n", *message ? message : strerror(error));
    }
    return !error;
}

static window *window_for_page(size_t page) {
    window *window = window_of(address_of(page));
    if (window) {
        return window;
    }
    // A forked child inherits the guest mappings but has its own aliases.
    size_t first, end;
    find_mapping(page, &first, &end);
    return add_window((range){address_of(first), (end - first) * DARWIN_PAGE_SIZE});
}

static size_t missing_ranges(size_t first, size_t end, struct mach_vm_range *memory) {
    size_t count = 0;
    for (size_t page = first; page < end;) {
        if (!needs_preparation(page)) {
            ++page;
            continue;
        }
        size_t start = page++;
        while (page < end && needs_preparation(page) && !is_set(worker_control->jit_starts, page)) {
            ++page;
        }
        if (memory) {
            memory[count] = (struct mach_vm_range){address_of(start), address_of(page)};
        }
        ++count;
    }
    return count;
}

static bool prepare_pages(size_t first, size_t end) {
    if (!reserve_shared()) {
        return false;
    }
    size_t stubs = page_of(jit.windows[0].range.address);
    bool apart = !jit.stubs && (stubs < first || stubs >= end);
    size_t count = apart + missing_ranges(first, end, nullptr);
    if (!count) {
        return true;
    }
    size_t bytes = count * sizeof(struct mach_vm_range);
    struct mach_vm_range local[2];
    struct mach_vm_range *memory =
        bytes <= sizeof(local) ? local : mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (memory == MAP_FAILED) {
        return false;
    }
    if (apart) {
        memory[0] = (struct mach_vm_range){address_of(stubs), address_of(stubs + 1)};
    }
    missing_ranges(first, end, memory + apart);
    bool ready = true;
    for (size_t i = 0; worker_control->fork_generation && ready && i < count; ++i) {
        ready = window_for_page(page_of(memory[i].min_address)) != nullptr;
    }
    ready = ready && prepare_mappings(memory, count, nullptr);
    if (ready) {
        jit.stubs = (const uint32_t *)jit.windows[0].range.address;
    }
    if (memory != local) {
        munmap(memory, bytes);
    }
    return ready;
}

// Each request stops the whole process, so one for a block next to others that the program filled asks for as many
// more.
static bool prepare(size_t first, size_t end) {
    if (!jit.pressure) {
        size_t lowest, highest;
        find_mapping(first, &lowest, &highest);
        size_t block = first / BLOCK_PAGES, below = 0, above = 0;
        while (below < block && (block - below) * BLOCK_PAGES > lowest && is_set(jit.written, block - below - 1)) {
            ++below;
        }
        while ((block + above + 1) * BLOCK_PAGES < highest && is_set(jit.written, block + above + 1)) {
            ++above;
        }
        first = block * BLOCK_PAGES;
        end = MIN(roundup(end, BLOCK_PAGES), PAGES);
        if (below) {
            end = MAX(end, MIN(end + below * BLOCK_PAGES, highest));
        } else if (above && first > lowest) {
            first -= MIN(above * BLOCK_PAGES, first - lowest);
        }
    }
    return prepare_pages(first, end);
}

// MARK: - Mappings

void jit_lock(void) {
    darwin_unfair_lock(&jit.lock);
}

void jit_unlock(void) {
    darwin_unfair_unlock(&jit.lock);
}

// A handler that a signal starts meanwhile might write to such memory.
static void enter(sigset_t *mask) {
    signals_block_async(mask);
    jit_lock();
}

static void leave(const sigset_t *mask) {
    jit_unlock();
    signals_unblock_async(mask);
}

bool jit_available(void) {
    return darwin_client_jit_available(worker_process.broker);
}

void jit_detach(void) {
    // A thread that is suspended may hold the lock. The broker asks again.
    if (!darwin_unfair_trylock(&jit.lock)) {
        return;
    }
    if (!jit.used) {
        // It fails when another thread has something else for the debugger.
        while (is_traced() && jit_request((struct mach_vm_range){}, (struct mach_vm_range){})) {
            sched_yield();
        }
        // The process continues shortly before the debugger is gone, and must not take it for one that serves requests.
        while (is_traced()) {
            usleep(1000);
        }
    }
    jit_unlock();
}

void *jit_mmap(size_t size) {
    size_t length = DARWIN_PAGE_ROUND(size);
    if (!size || length < size) {
        errno = size ? ENOMEM : EINVAL;
        return MAP_FAILED;
    }
    if (darwin_guest.jit.denies_jit) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    if (!jit_available()) {
        errno = EPERM;
        return MAP_FAILED;
    }
    sigset_t mask;
    enter(&mask);
    uintptr_t address = 0;
    if (reserve_shared()) {
        worker_taint();
        address = find_unused(length);
        if (!address) {
            const window *window = reserve_window(MAX(length, SHARED_SIZE));
            address = window ? window->range.address : 0;
        }
    }
    if (address) {
        set(worker_control->jit_pages, (range){address, length}, true);
        set(worker_control->jit_starts, (range){address, DARWIN_PAGE_SIZE}, true);
    }
    leave(&mask);
    if (!address) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    return (void *)address;
}

static void clear(uintptr_t address, size_t size) {
    for (size_t page = page_of(address); page <= page_of(address + size - 1); ++page) {
        if (is_set(jit.prepared, page)) {
            memset((void *)alias_of(address_of(page)), 0, DARWIN_PAGE_SIZE);
        }
    }
}

void jit_clear(uintptr_t address, size_t size) {
    sigset_t mask;
    enter(&mask);
    clear(address, size);
    leave(&mask);
}

void jit_munmap(uintptr_t address, size_t size) {
    sigset_t mask;
    enter(&mask);
    clear(address, size);
    size_t length = DARWIN_PAGE_ROUND(size);
    set(worker_control->jit_pages, (range){address, length}, false);
    set(worker_control->jit_starts, (range){address, length}, false);
    set_written(page_of(address), page_of(address + length), false);
    if (is_set(worker_control->jit_pages, page_of(address + length))) {
        set(worker_control->jit_starts, (range){address + length, DARWIN_PAGE_SIZE}, true);
    }
    leave(&mask);
}

bool jit_map_signed_code(uintptr_t address, uintptr_t source, size_t size) {
    range range = {address, DARWIN_PAGE_ROUND(size)};
    if ((address | source) % DARWIN_PAGE_SIZE) {
        return false;
    }
    sigset_t mask;
    enter(&mask);
    bool mapped = true;
    for (size_t page = page_of(address); mapped && page < page_of(address + range.size); ++page) {
        mapped = !is_set(jit.prepared, page) && !is_set(jit.signed_code, page);
    }
    if (mapped) {
        mach_vm_address_t target = address;
        vm_prot_t protection, maximum;
        mapped = mach_vm_remap(mach_task_self(), &target, range.size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                               mach_task_self(), source, false, &protection, &maximum, VM_INHERIT_NONE) == KERN_SUCCESS;
        if (mapped && !(protection & VM_PROT_EXECUTE)) {
            mmap((void *)address, range.size, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
            mapped = false;
        }
        set(jit.signed_code, range, mapped);
    }
    leave(&mask);
    return mapped;
}

// The kernel ends a process that fails to execute a page without an exception or a signal (iOS 27.2.1 24B156), so no
// fault can stand in for this.
bool jit_inherit(const struct mach_vm_range *memory, size_t count) {
    sigset_t mask;
    enter(&mask);
    size_t parts = 0, stubs = 0;
    for (size_t i = 0; i < count; ++i) {
        stubs += worker_control->jit_shared - memory[i].min_address < memory[i].max_address - memory[i].min_address;
        parts += missing_ranges(page_of(memory[i].min_address), page_of(memory[i].max_address), nullptr);
    }
    if (parts == stubs) {
        // The program itself has none.
        parts = 0;
    }
    bool ready = !parts || reserve_shared();
    if (ready && parts) {
        size_t bytes = parts * (sizeof(struct mach_vm_range) + sizeof(mach_vm_address_t));
        struct mach_vm_range *missing = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        ready = missing != MAP_FAILED;
        if (ready) {
            size_t found = 0;
            for (size_t i = 0; i < count; ++i) {
                found +=
                    missing_ranges(page_of(memory[i].min_address), page_of(memory[i].max_address), missing + found);
            }
            for (size_t i = 0; ready && i < parts; ++i) {
                ready = window_for_page(page_of(missing[i].min_address)) != nullptr;
            }
            ready = ready && prepare_mappings(missing, parts, (mach_vm_address_t *)(missing + parts));
            munmap(missing, bytes);
        }
        if (ready && is_set(jit.prepared, page_of(jit.windows[0].range.address))) {
            jit.stubs = (const uint32_t *)jit.windows[0].range.address;
        }
    }
    leave(&mask);
    return ready;
}

bool jit_write(uintptr_t address, const void *source, size_t size) {
    sigset_t mask;
    enter(&mask);
    bool ready = true;
    for (size_t page = page_of(address); ready && page <= page_of(address + size - 1); ++page) {
        ready = !is_set(jit.signed_code, page);
    }
    size_t first = page_of(address), end = page_of(address + size - 1) + 1;
    if (ready) {
        set_written(first, end, true);
        ready = prepare(first, end);
    }
    if (ready) {
        size_t copied = 0;
        while (copied < size) {
            const window *window = window_of(address + copied);
            size_t length = MIN(size - copied, window->range.address + window->range.size - (address + copied));
            memcpy((void *)alias_of(address + copied), (const uint8_t *)source + copied, length);
            copied += length;
        }
        sys_icache_invalidate((void *)address, size);
    }
    leave(&mask);
    return ready;
}

// MARK: - Faults

static bool is_exclusive(uint32_t op) {
    bool pair = op & 1 << 21;
    return (op & 0x3f800000) == 0x08000000 && (!pair || op >> 31);
}

// Runs the instruction with an address in the second mapping instead.
static bool store(uintptr_t address, arm_thread_state64_t *state, thread_t thread, const void *vectors) {
    uint32_t op = *(const uint32_t *)state->__pc;
    unsigned shift;
    if ((op & 0xffffffe0) == 0xd50b7420) {
        // DC ZVA
        shift = 0;
    } else if ((op & 0x0a000000) == 0x08000000 && !is_exclusive(op)) {
        shift = 5;
    } else {
        return false;
    }
    bool vector = shift && (op & (1u << 26));
    arm_neon_state64_t neon;
    if (vector && !vectors) {
        mach_msg_type_number_t count = ARM_NEON_STATE64_COUNT;
        if (thread_get_state(thread, ARM_NEON_STATE64, (thread_state_t)&neon, &count) != KERN_SUCCESS) {
            return false;
        }
        vectors = neon.__v;
    }

    size_t width = 1;
    if ((op & 0x3a000000) == 0x28000000) {
        width = 8u << (vector ? op >> 30 : op >> 31);
    } else if ((op & 0x3e000000) == 0x0c000000) {
        // Advanced SIMD structure stores.
        if (op & (1 << 24)) {
            unsigned count = 1 + ((op >> 21) & 1) + ((op >> 12) & 2);
            unsigned scale = (op >> 14) & 3;
            width = count << (scale == 2 && (op & (1 << 10)) ? 3 : scale);
        } else {
            unsigned registers = (unsigned[]){4, 0, 4, 0, 3, 0, 3, 1, 2, 0, 2, 0, 0, 0, 0, 0}[(op >> 12) & 15];
            width = registers << (3 + ((op >> 30) & 1));
        }
    } else if (shift) {
        width = vector && (op & (1 << 23)) ? 16 : 1u << (op >> 30);
    }
    size_t page = page_of(address), end = page_of(address + width - 1) + 1;
    if (!width || (end > page + 1 && (!jit_contains(address, width) || is_set(jit.signed_code, end - 1)))) {
        return false;
    }
    set_written(page, end, true);
    if (!is_set(jit.prepared, page) || !is_set(jit.prepared, end - 1)) {
        if ((thread && !is_traced()) || !prepare(page, end)) {
            return false;
        }
    }
    uint64_t used = 0;
    for (unsigned field = 0; field < 4; ++field) {
        // CASP names the first of two registers.
        used |= 3ull << (op >> (const unsigned[]){0, 5, 10, 16}[field] & 31);
    }
    unsigned scratch = (unsigned)__builtin_ctzll(~used);
    unsigned base = op >> shift & 31;
    uint64_t registers[32];
    memcpy(registers, state->__x, sizeof(state->__x));
    registers[29] = state->__fp;
    registers[30] = state->__lr;
    uint64_t saved = registers[scratch];
    uint64_t original = base == 31 ? state->__sp : registers[base];
    uint64_t distance = alias_of(address) - address;
    registers[scratch] = original + distance;

    uint32_t instruction = (op & ~(31u << shift)) | scratch << shift;
    size_t index = (instruction * 0x9e3779b1u >> 16) % STUBS;
    const uint32_t *stub = jit.stubs + index * STUB_WORDS;
    if (jit.stub_instructions[index] != instruction) {
        const uint32_t code[] = {
            0xf94043f0, // ldr x16, [sp, #128]
            instruction,
            0xf9007bfe, // str x30, [sp, #240]
            0xf9407ffe, // ldr x30, [sp, #248]
            0xd65f03c0, // ret
        };
        memcpy((void *)alias_of((uintptr_t)stub), code, sizeof(code));
        sys_icache_invalidate((void *)stub, sizeof(code));
        jit.stub_instructions[index] = instruction;
    }
    __builtin_arm_isb(15);
    jit_perform(registers, vectors, stub);

    uint64_t moved = registers[scratch] - distance;
    registers[scratch] = saved;
    memcpy(state->__x, registers, sizeof(state->__x));
    state->__fp = registers[29];
    state->__lr = registers[30];
    if (moved != original) {
        if (base == 31) {
            state->__sp = moved;
        } else if (base == 30) {
            state->__lr = moved;
        } else if (base == 29) {
            state->__fp = moved;
        } else {
            state->__x[base] = moved;
        }
    }
    state->__pc += 4;
    return true;
}

bool jit_access(uintptr_t address, uint32_t syndrome, arm_thread_state64_t *state, thread_t thread,
                const void *vectors) {
    enum {
        INSTRUCTION_ABORT = 0x20,
        DATA_ABORT = 0x24,
        DATA_ABORT_WRITE = 1 << 6,
        STATUS_TYPE = 0x3c,
        TRANSLATION_FAULT = 0x04,
        PERMISSION_FAULT = 0x0c,
    };

    uint32_t class = syndrome >> 26, type = syndrome & STATUS_TYPE;
    if ((class != INSTRUCTION_ABORT && class != DATA_ABORT) ||
        (type != TRANSLATION_FAULT && type != PERMISSION_FAULT)) {
        return false;
    }
    sigset_t mask;
    // XNU sends a process-wide SIGSTOP to the first eligible thread (bsd/kern/kern_sig.c, get_signalthread).
    // That thread cannot stop for debugserver until we reply to its Mach exception.
    if (thread) {
        if (!darwin_unfair_trylock(&jit.lock)) {
            return false;
        }
    } else {
        enter(&mask);
    }
    bool handled = false;
    size_t page = page_of(address);
    if (jit_contains(address, 1) && !is_set(jit.signed_code, page)) {
        if (class == DATA_ABORT && (syndrome & DATA_ABORT_WRITE)) {
            handled = store(address, state, thread, vectors);
        } else if (is_set(jit.prepared, page)) {
            // Another thread prepared the page after the fault.
            handled = true;
        } else if (class == DATA_ABORT) {
            handled = mprotect((void *)address_of(page), DARWIN_PAGE_SIZE, PROT_READ) == 0;
        }
    }
    if (thread) {
        jit_unlock();
    } else {
        leave(&mask);
    }
    return handled;
}

bool jit_handle_fault(uintptr_t address, ucontext_t *context) {
    if (!jit_contains(address, 1)) {
        return false;
    }
    mcontext_t machine = context->uc_mcontext;
    return jit_access(address, machine->__es.__esr, &machine->__ss, MACH_PORT_NULL, machine->__ns.__v);
}
