#include "worker/jit.h"

#include "runner/runtime.h"
#include "shared/allocation.h"
#include "shared/copy.h"
#include "shared/lock.h"
#include "shared/log.h"
#include "shared/mach_vm_compat.h"
#include "shared/wait.h"
#include "worker/arena.h"
#include "worker/code.h"
#include "worker/control.h"
#include "worker/process.h"
#include "worker/shim.h"

#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <unistd.h>

// The TXM of iOS 26 runs code in memory without a signature once a debugger wrote to each of its pages while they were
// executable. Such a mapping stays as it is for the life of the process, so writes go through a second mapping of its
// pages, and what a program unmaps is kept for its next request.

enum : size_t {
    SHARED_SIZE = 1 << 20,
    STUBS = 64,
    STUB_WORDS = 8,
    BLOCK_SIZE = 1 << 20,
    BLOCKS = ARENA_SIZE_EXTENDED / BLOCK_SIZE,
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
    // Serves small requests, and its first page holds the stubs.
    _Atomic uintptr_t shared;
    window *windows;
    size_t window_capacity;
    size_t window_count;
    // Set once the broker knows that the program needs a debugger.
    bool used;
    // Set when nothing receives the faults of such pages.
    bool disabled;
    // Blocks that the program wrote to since it mapped them.
    uint64_t written[BLOCKS / 64];
    const uint32_t *stubs;
    uint32_t stub_instructions[STUBS];
} jit = {.lock = OS_UNFAIR_LOCK_INIT};

_Atomic bool jit_pressure;
DARWIN_UNGATED(jit_pressure)

// MARK: - Pages

static uintptr_t page_of(uintptr_t address) {
    return address & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1);
}

static uintptr_t block_of(uintptr_t address) {
    return address & ~(uintptr_t)(BLOCK_SIZE - 1);
}

static bool is_written(uintptr_t address) {
    size_t block = (address - arena_base) / BLOCK_SIZE;
    return arena_contains((const void *)address) && (jit.written[block / 64] >> (block % 64) & 1);
}

static void set_written(uintptr_t first, uintptr_t end, bool value) {
    for (uintptr_t address = block_of(first); address < end; address += BLOCK_SIZE) {
        if (arena_contains((const void *)address)) {
            size_t block = (address - arena_base) / BLOCK_SIZE;
            uint64_t bit = 1ull << (block % 64);
            jit.written[block / 64] = value ? jit.written[block / 64] | bit : jit.written[block / 64] & ~bit;
        }
    }
}

static bool covers(uintptr_t address, size_t size, bool (^matches)(const code_range *part)) {
    code_range part;
    for (uintptr_t cursor = address, end = address + size; code_next(&cursor, end, &part);) {
        if (part.kind != CODE_JIT || !matches(&part)) {
            return false;
        }
    }
    return size != 0;
}

bool jit_contains(uintptr_t address, size_t size) {
    return covers(address, size, ^bool(const code_range *part) { return part->used; });
}
DARWIN_ENTRY(jit_contains)

bool jit_owns(uintptr_t address, size_t size) {
    return address % DARWIN_PAGE_SIZE == 0 && covers(address, size, ^bool(const code_range *) { return true; });
}

static bool is_prepared(uintptr_t first, uintptr_t end) {
    return covers(first, end - first, ^bool(const code_range *part) { return part->prepared; });
}

// The pages around `address` that belong to one mapping of the program.
static range find_mapping(uintptr_t address) {
    arena_lock();
    const code_range *first = code_find(address), *last = first;
    while (!first->start) {
        --first;
    }
    while (last + 1 < code_end() && last[1].address == last->address + last->size && last[1].kind == CODE_JIT &&
           last[1].used && !last[1].start) {
        ++last;
    }
    range mapping = {first->address, last->address + last->size - first->address};
    arena_unlock();
    return mapping;
}

bool jit_is_used(void) {
    code_range part;
    for (uintptr_t cursor = 0; code_next(&cursor, UINTPTR_MAX, &part);) {
        if (part.kind == CODE_JIT && part.used && part.prepared) {
            return true;
        }
    }
    return false;
}

bool jit_is_reserved(void) {
    return jit.shared != 0;
}
DARWIN_ENTRY(jit_is_reserved)

// Has the kernel allow what the table says, except for writes, which jit_access makes. It ends a process that executes
// what is not prepared. Needs arena_lock.
static bool synchronize(uintptr_t address, size_t size) {
    code_range part;
    for (uintptr_t cursor = address; code_part(&cursor, address + size, &part);) {
        int protection = part.protection & (part.prepared ? PROT_READ | PROT_EXEC : PROT_READ);
        if (part.kind == CODE_JIT && part.used && mprotect((void *)part.address, part.size, protection) != 0) {
            return false;
        }
    }
    return true;
}

// Makes the memory one mapping of the program, or as many as it was before.
static bool take(uintptr_t address, size_t size, vm_prot_t protection, vm_prot_t maximum, bool map_jit, bool whole) {
    arena_lock();
    code_range *code = code_split(address, size);
    for (; code < code_end() && code->address < address + size; ++code) {
        code->used = true;
        code->protection = protection & VM_PROT_ALL;
        code->max_protection = (protection | maximum) & VM_PROT_ALL;
        code->map_jit = map_jit;
        code->start = code->address == address || (!whole && code->start);
    }
    if (code < code_end() && code->address == address + size && code->kind == CODE_JIT && code->used) {
        code->start = true;
    }
    code_join(address, size);
    bool taken = synchronize(address, size);
    arena_unlock();
    return taken;
}

static bool set_prepared(range range) {
    arena_lock();
    code_range *code = code_split(range.address, range.size);
    for (; code < code_end() && code->address < range.address + range.size; ++code) {
        code->prepared = true;
    }
    code_join(range.address, range.size);
    bool synchronized = synchronize(range.address, range.size);
    arena_unlock();
    return synchronized;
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
        window *windows = process_realloc(jit.windows, capacity * sizeof(*windows));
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

static window *reserve_window(size_t size, size_t alignment) {
    void *address = arena_mmap_aligned(size, alignment, PROT_NONE, 0);
    if (address == MAP_FAILED) {
        return nullptr;
    }
    window *window = add_window((range){(uintptr_t)address, size});
    if (!window) {
        arena_munmap(address, size);
        return nullptr;
    }
    arena_lock();
    code_add((code_range){.address = (uintptr_t)address, .size = size, .kind = CODE_JIT, .start = true});
    arena_unlock();
    return window;
}

static bool reserve_shared(void) {
    if (jit.disabled) {
        return false;
    }
    if (!jit.shared) {
        const window *shared = reserve_window(SHARED_SIZE, DARWIN_PAGE_SIZE);
        if (!shared) {
            return false;
        }
        jit.shared = shared->range.address;
        // For jit_listen.
        darwin_gate_follow_up();
    }
    return true;
}

static uintptr_t find_unused(size_t size, size_t alignment) {
    for (size_t index = 0; index < jit.window_count; ++index) {
        const range *range = &jit.windows[index].range;
        uintptr_t cursor = range->address + (range->address == jit.shared ? DARWIN_PAGE_SIZE : 0), start = cursor;
        code_range part;
        while (code_next(&cursor, range->address + range->size, &part)) {
            if (part.kind != CODE_JIT || part.used) {
                start = cursor;
                continue;
            }
            uintptr_t aligned = roundup(start, alignment);
            if (aligned < cursor && size <= cursor - aligned) {
                return aligned;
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

static bool succeeded(int error, const char *message) {
    if (error) {
        char description[DARWIN_ERROR_MAX];
        strerror_r(error, description, sizeof(description));
        darwin_log("JIT: %s\n", *message ? message : description);
    }
    return !error;
}

static bool need_debugger(void) {
    if (jit.used) {
        return true;
    }
    char message[256] = {};
    int error = darwin_client_use_jit(worker_process.broker, is_traced(), message, sizeof(message));
    if (!error) {
        jit.used = is_traced();
        error = jit.used ? 0 : EPERM;
    }
    return succeeded(error, message);
}

// Has the process execute the memory, in windows. What `contents` lists instead is what the memory contains until then,
// which moves there first and back when this fails.
static int prepare_mappings(struct mach_vm_range *memory, size_t count, mach_vm_address_t *contents) {
    int error = 0;
    size_t mapped = 0;
    for (; !error && mapped < count; ++mapped) {
        void *address = (void *)memory[mapped].min_address;
        size_t size = memory[mapped].max_address - memory[mapped].min_address;
        vm_prot_t protection, maximum;
        if (contents &&
            mach_vm_remap(mach_task_self(), &contents[mapped], size, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                          (mach_vm_address_t)address, true, &protection, &maximum, VM_INHERIT_NONE) != KERN_SUCCESS) {
            error = ENOMEM;
            break;
        }
        if (mmap(address, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED ||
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
        if (!error) {
            if (contents) {
                memcpy((void *)alias_of(part.address), (const void *)contents[i], part.size);
                sys_icache_invalidate((void *)part.address, part.size);
            }
            error = set_prepared(part) ? 0 : EACCES;
        } else if (contents) {
            mach_vm_address_t address = part.address;
            vm_prot_t protection, maximum;
            mach_vm_remap(mach_task_self(), &address, part.size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                          mach_task_self(), contents[i], true, &protection, &maximum, VM_INHERIT_COPY);
        } else {
            mmap((void *)part.address, part.size, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        }
        if (contents) {
            mach_vm_deallocate(mach_task_self(), contents[i], part.size);
        }
    }
    return error;
}

// The child of a fork gets the mappings of its parent without a window.
static bool ensure_window(uintptr_t address) {
    return window_of(address) || add_window(find_mapping(address));
}

// Lists what the program has there and cannot execute yet.
static size_t missing_ranges(uintptr_t first, uintptr_t end, struct mach_vm_range *memory) {
    size_t count = 0;
    uintptr_t previous = 0;
    code_range part;
    for (uintptr_t cursor = first; code_next(&cursor, end, &part);) {
        if (part.kind != CODE_JIT || !part.used || part.prepared) {
            continue;
        }
        if (!count || part.address != previous || part.start) {
            if (memory) {
                memory[count].min_address = part.address;
            }
            ++count;
        }
        previous = cursor;
        if (memory) {
            memory[count - 1].max_address = cursor;
        }
    }
    return count;
}

// Also prepares the stubs, even with nothing else.
static bool prepare_pages(uintptr_t first, uintptr_t end) {
    if (!reserve_shared()) {
        return false;
    }
    bool stubs = !jit.stubs;
    size_t count = stubs + missing_ranges(first, end, nullptr);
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
    if (stubs) {
        memory[0] = (struct mach_vm_range){jit.shared, jit.shared + DARWIN_PAGE_SIZE};
    }
    missing_ranges(first, end, memory + stubs);
    bool ready = need_debugger();
    for (size_t i = stubs; ready && i < count; ++i) {
        ready = ensure_window(memory[i].min_address);
    }
    ready = ready && succeeded(prepare_mappings(memory, count, nullptr), "");
    if (ready) {
        jit.stubs = (const uint32_t *)jit.shared;
    }
    if (memory != local) {
        munmap(memory, bytes);
    }
    return ready;
}

// Each request stops the whole process, so one for a block next to others that the program filled asks for as many
// more.
static bool prepare(uintptr_t first, uintptr_t end) {
    if (!jit_pressure && arena_contains((const void *)first)) {
        range mapping = find_mapping(first);
        uintptr_t lowest = mapping.address, highest = mapping.address + mapping.size;
        uintptr_t block = block_of(first), below = block, above = block + BLOCK_SIZE;
        while (below > lowest && is_written(below - 1)) {
            below -= BLOCK_SIZE;
        }
        while (above < highest && is_written(above)) {
            above += BLOCK_SIZE;
        }
        first = block;
        end = roundup(end, BLOCK_SIZE);
        if (below < block) {
            end = MAX(end, MIN(end + (block - below), highest));
        } else if (above > block + BLOCK_SIZE && first > lowest) {
            first -= MIN(above - block - BLOCK_SIZE, first - lowest);
        }
    }
    return prepare_pages(first, end);
}

// MARK: - Mappings

void jit_lock(void) {
    os_unfair_lock_lock(&jit.lock);
}

void jit_unlock(void) {
    os_unfair_lock_unlock(&jit.lock);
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

static void detach(void) {
    // It fails when another thread has something else for the debugger.
    while (is_traced() && jit_request((struct mach_vm_range){}, (struct mach_vm_range){})) {
        darwin_yield();
    }
    // The process continues shortly before the debugger is gone, and must not take it for one that serves requests.
    while (is_traced()) {
        thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1);
    }
}

void jit_detach(void) {
    jit_lock();
    if (!jit.used) {
        detach();
    }
    jit_unlock();
}

void jit_disable(void) {
    worker_taint();
    sigset_t mask;
    enter(&mask);
    jit.disabled = true;
    detach();
    jit.used = false;
    leave(&mask);
}
DARWIN_ENTRY(jit_disable)

static void clear(uintptr_t address, size_t size) {
    code_range part;
    for (uintptr_t cursor = address; code_next(&cursor, address + size, &part);) {
        if (part.prepared) {
            memset((void *)alias_of(part.address), 0, part.size);
        }
    }
}

void *jit_mmap(size_t size, size_t alignment, vm_prot_t protection, vm_prot_t maximum, bool map_jit) {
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
        address = find_unused(length, alignment);
        if (!address) {
            const window *window = reserve_window(MAX(length, SHARED_SIZE), alignment);
            address = window ? window->range.address : 0;
        }
    }
    if (address && !take(address, length, protection, maximum, map_jit, true)) {
        arena_munmap((void *)address, length);
        address = 0;
    }
    if (address) {
        set_written(address, address + length, false);
        clear(address, length);
    }
    leave(&mask);
    if (!address) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    return (void *)address;
}

void jit_clear(uintptr_t address, size_t size) {
    sigset_t mask;
    enter(&mask);
    clear(address, size);
    leave(&mask);
}

bool jit_replace(uintptr_t address, size_t size, vm_prot_t protection, vm_prot_t maximum) {
    size_t length = DARWIN_PAGE_ROUND(size);
    sigset_t mask;
    enter(&mask);
    bool taken = take(address, length, protection, maximum, false, false);
    clear(address, length);
    leave(&mask);
    return taken;
}

kern_return_t jit_protect(uintptr_t address, size_t size, bool set_maximum, vm_prot_t protection) {
    const vm_prot_t write_execute = VM_PROT_WRITE | VM_PROT_EXECUTE;
    protection &= VM_PROT_ALL;
    kern_return_t result = KERN_SUCCESS;
    sigset_t mask;
    enter(&mask);
    arena_lock();
    code_range part;
    for (uintptr_t cursor = address; result == KERN_SUCCESS && code_part(&cursor, address + size, &part);) {
        result = code_check(&part, set_maximum, protection);
        // XNU keeps such an entry as it is (osfmk/vm/vm_map.c, vm_map_protect).
        if (result == KERN_SUCCESS && part.map_jit && (part.protection & write_execute) == write_execute) {
            result = KERN_PROTECTION_FAILURE;
        }
    }
    if (result == KERN_SUCCESS) {
        code_range *code = code_split(address, size);
        for (; code < code_end() && code->address < address + size; ++code) {
            if (set_maximum) {
                code->max_protection = (uint8_t)protection;
                code->protection &= code->max_protection;
            } else {
                code->protection = (uint8_t)protection;
            }
        }
        code_join(address, size);
        result = synchronize(address, size) ? KERN_SUCCESS : KERN_PROTECTION_FAILURE;
    }
    arena_unlock();
    leave(&mask);
    return result;
}

static bool can_read(uintptr_t address, size_t size) {
    for (size_t offset = 0; offset < size; offset += DARWIN_PAGE_SIZE) {
        if (!copyin((const void *)(address + offset), &(uint8_t){}, 1)) {
            return false;
        }
    }
    return true;
}

int jit_adopt(uintptr_t address, size_t size, vm_prot_t protection, vm_prot_t maximum) {
    if (darwin_guest.jit.denies_jit || !jit_available()) {
        return EPERM;
    }
    worker_taint();
    sigset_t mask;
    enter(&mask);
    bool ready = prepare_pages(0, 0);
    leave(&mask);
    if (!ready) {
        return EPERM;
    }
    int error = mprotect((void *)address, size, PROT_READ) != 0 || !can_read(address, size) ? errno : 0;
    if (!error) {
        // The memory is without its contents for a while, which no other thread may see. Closed gates also stop the
        // threads that a debugger needs to attach, that receive faults or that hold a lock of the host's libraries, so
        // nothing until they open may need one of these.
        darwin_gates_close(true);
        enter(&mask);
        if (add_window((range){address, size})) {
            struct mach_vm_range memory = {address, address + size};
            mach_vm_address_t contents = 0;
            error = prepare_mappings(&memory, 1, &contents);
            if (error) {
                munmap((void *)jit.windows[--jit.window_count].alias, size);
            }
        } else {
            error = ENOMEM;
        }
        if (!error) {
            arena_lock();
            code_add((code_range){.address = address,
                                  .size = size,
                                  .kind = CODE_JIT,
                                  .used = true,
                                  .protection = protection & VM_PROT_ALL,
                                  .max_protection = (protection | maximum) & VM_PROT_ALL,
                                  .start = true,
                                  .prepared = true});
            arena_unlock();
        }
        leave(&mask);
        darwin_gates_open();
    }
    if (!succeeded(error, "")) {
        mprotect((void *)address, size, PROT_READ | PROT_WRITE);
    }
    return error;
}

bool jit_map_signed_code(uintptr_t address, uintptr_t source, size_t size) {
    size = DARWIN_PAGE_ROUND(size);
    if ((address | source) % DARWIN_PAGE_SIZE) {
        return false;
    }
    sigset_t mask;
    enter(&mask);
    bool mapped = covers(address, size, ^bool(const code_range *part) { return part->used && !part->prepared; });
    arena_lock();
    if (mapped) {
        mach_vm_address_t target = address;
        vm_prot_t protection, maximum;
        mapped = mach_vm_remap(mach_task_self(), &target, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                               mach_task_self(), source, false, &protection, &maximum, VM_INHERIT_NONE) == KERN_SUCCESS;
        if (mapped && !(protection & VM_PROT_EXECUTE)) {
            mmap((void *)address, size, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
            mapped = false;
        }
        if (mapped) {
            code_remove(address, size);
            code_copy(source, size, address);
            code_range *next = code_find(address + size);
            if (next < code_end() && next->address == address + size && next->kind == CODE_JIT) {
                next->start = true;
            }
        }
    }
    arena_unlock();
    leave(&mask);
    return mapped;
}

// The kernel ends a process that fails to execute a page without an exception or a signal (iOS 27.2.1 24B156), so no
// fault can stand in for this.
bool jit_inherit(const struct mach_vm_range *memory, size_t count) {
    if (!count) {
        return true;
    }
    sigset_t mask;
    enter(&mask);
    size_t bytes = count * (sizeof(struct mach_vm_range) + sizeof(mach_vm_address_t));
    struct mach_vm_range *parts = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    bool ready = parts != MAP_FAILED && prepare_pages(0, 0);
    if (ready) {
        memcpy(parts, memory, count * sizeof(*parts));
        for (size_t i = 0; ready && i < count; ++i) {
            ready = ensure_window(parts[i].min_address);
        }
        ready = ready && succeeded(prepare_mappings(parts, count, (mach_vm_address_t *)(parts + count)), "");
    }
    if (parts != MAP_FAILED) {
        munmap(parts, bytes);
    }
    leave(&mask);
    return ready;
}
DARWIN_ENTRY(jit_inherit)

bool jit_write(uintptr_t address, const void *source, size_t size) {
    sigset_t mask;
    enter(&mask);
    uintptr_t first = page_of(address), end = DARWIN_PAGE_ROUND(address + size);
    bool ready = jit_contains(address, size);
    if (ready) {
        set_written(first, end, true);
        ready = is_prepared(first, end) || prepare(first, end);
    }
    if (ready) {
        size_t copied = 0;
        while (ready && copied < size) {
            const window *window = window_of(address + copied);
            size_t length = MIN(size - copied, window->range.address + window->range.size - (address + copied));
            ready = copyin((const uint8_t *)source + copied, (void *)alias_of(address + copied), length);
            copied += length;
        }
        sys_icache_invalidate((void *)address, size);
    }
    leave(&mask);
    return ready;
}

bool jit_copy(uintptr_t address, uintptr_t source, size_t size) {
    for (size_t offset = 0; offset < size; offset += DARWIN_PAGE_SIZE) {
        uintptr_t page = source + offset;
        size_t length = MIN(size - offset, DARWIN_PAGE_SIZE);
        if (jit_contains(page, length)) {
            // What is not prepared contains zeros.
            if (!is_prepared(page_of(page), page_of(page) + DARWIN_PAGE_SIZE)) {
                continue;
            }
            // The program may not be able to read the page itself.
            sigset_t mask;
            enter(&mask);
            page = alias_of(page);
            leave(&mask);
        }
        if (!jit_write(address + offset, (const void *)page, length)) {
            return false;
        }
    }
    return true;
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
    uintptr_t first = page_of(address), end = DARWIN_PAGE_ROUND(address + width);
    if (!width || !covers(address, width,
                          ^bool(const code_range *part) { return part->used && (part->protection & VM_PROT_WRITE); })) {
        return false;
    }
    set_written(first, end, true);
    if (!is_prepared(first, end) && ((thread && !is_traced()) || !prepare(first, end))) {
        return false;
    }
    if (alias_of(address + width - 1) - alias_of(address) != width - 1) {
        return false;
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
        if (!os_unfair_lock_trylock(&jit.lock)) {
            return false;
        }
    } else {
        enter(&mask);
    }
    bool handled = false;
    code_range code;
    if (code_next(&(uintptr_t){address}, address + 1, &code) && code.kind == CODE_JIT && code.used) {
        vm_prot_t wanted = class == DATA_ABORT ? VM_PROT_READ : VM_PROT_EXECUTE;
        if (class == DATA_ABORT && (syndrome & DATA_ABORT_WRITE)) {
            handled = store(address, state, thread, vectors);
        } else if (code.prepared) {
            // Another thread prepared the page after the fault.
            handled = (code.protection & wanted) != 0;
        } else if (class == DATA_ABORT && (code.protection & VM_PROT_READ)) {
            handled = mprotect((void *)page_of(address), DARWIN_PAGE_SIZE, PROT_READ) == 0;
        }
    }
    if (thread) {
        jit_unlock();
    } else {
        leave(&mask);
    }
    return handled;
}
DARWIN_ENTRY(jit_access)

bool jit_handle_fault(uintptr_t address, ucontext_t *context) {
    if (!jit_contains(address, 1)) {
        return false;
    }
    mcontext_t machine = context->uc_mcontext;
    return jit_access(address, machine->__es.__esr, &machine->__ss, MACH_PORT_NULL, machine->__ns.__v);
}
