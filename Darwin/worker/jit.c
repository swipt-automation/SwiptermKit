#include "worker/jit.h"

#include "shared/log.h"
#include "shared/mach_vm_compat.h"
#include "worker/arena.h"
#include "worker/control.h"
#include "worker/process.h"
#include "worker/shim.h"

#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <string.h>
#include <sys/param.h>

// The TXM of iOS 26 runs code in memory without a signature once a debugger wrote to each of its pages while they were
// executable. Such a mapping stays as it is for the life of the process, so writes go through a second mapping of its
// pages, and what a program unmaps is kept for its next request.

enum : size_t {
    SHARED_SIZE = 1 << 20,
    SEGMENT_SIZE = 16 << 20,
    WINDOWS = 64,
    STUBS = 64,
    STUB_WORDS = 8,
    STORE_MAX = 64,
};

typedef struct {
    uintptr_t address;
    size_t size;
} range;

typedef struct {
    range range;
    uintptr_t alias;
} window;

typedef struct {
    range ranges[2];
    size_t count;
    int error;
    char message[256];
} request;

extern void jit_perform(uint64_t registers[32], const void *vectors, const void *stub);
extern uintptr_t jit_debugger_request(uintptr_t address, size_t size, unsigned command);
extern const uint32_t jit_debugger_trap;

static struct {
    os_unfair_lock lock;
    // The first one serves small requests, and its first page holds the stubs.
    window windows[WINDOWS];
    size_t window_count;
    uint64_t prepared[(ARENA_SIZE_EXTENDED / DARWIN_PAGE_SIZE) / 64];
    bool refused;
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

static bool needs_preparation(size_t page) {
    return is_set(worker_control->jit_pages, page) && !is_set(jit.prepared, page);
}

bool jit_contains(uintptr_t address, size_t size) {
    if (!worker_control->jit_used || !size || !arena_data_range(address, size)) {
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
    return is_set(jit.prepared, page_of(address));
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
    if (jit.window_count == WINDOWS) {
        return nullptr;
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
    const window *shared = reserve_window(SHARED_SIZE);
    if (shared) {
        set(worker_control->jit_pages, (range){shared->range.address, DARWIN_PAGE_SIZE}, true);
        worker_control->jit_used = true;
    }
    return shared != nullptr;
}

static uintptr_t find_unused(size_t size) {
    for (size_t index = 0; index < jit.window_count; ++index) {
        const range *range = &jit.windows[index].range;
        size_t unused = 0;
        for (size_t page = page_of(range->address); page < page_of(range->address + range->size); ++page) {
            unused = is_set(worker_control->jit_pages, page) ? 0 : unused + DARWIN_PAGE_SIZE;
            if (unused == size) {
                return address_of(page + 1) - size;
            }
        }
    }
    return 0;
}

// MARK: - Preparation

bool jit_handle_trap(ucontext_t *context) {
    _STRUCT_ARM_THREAD_STATE64 *state = &context->uc_mcontext->__ss;
    if (state->__pc != (uintptr_t)&jit_debugger_trap) {
        return false;
    }
    state->__x[0] = 0;
    state->__pc += 4;
    return true;
}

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

static int prepare_mappings(request *request) {
    for (size_t index = 0; index < request->count; ++index) {
        void *address = (void *)request->ranges[index].address;
        size_t size = request->ranges[index].size;
        if (mmap(address, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED ||
            mprotect(address, size, PROT_READ | PROT_EXEC) != 0) {
            return errno;
        }
    }
    int error = darwin_client_attach_jit(worker_process.broker, request->message, sizeof(request->message));
    if (error) {
        return error;
    }
    sigset_t trap = sigmask(SIGTRAP), previous;
    pthread_sigmask(SIG_UNBLOCK, &trap, &previous);
    for (size_t index = 0; index < request->count; ++index) {
        range region = request->ranges[index];
        if (jit_debugger_request(region.address, region.size, 1) != region.address) {
            error = EPERM;
            break;
        }
    }
    jit_debugger_request(0, 0, 0);
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    for (size_t index = 0; index < request->count && !error; ++index) {
        error = map_alias(request->ranges[index]);
    }
    return error;
}

static bool prepare(range range) {
    request request = {};
    const window *shared = &jit.windows[0];
    if (!jit.stubs) {
        request.ranges[request.count++] = shared->range;
    }
    if (window_of(range.address) != shared) {
        request.ranges[request.count++] = range;
    }
    mach_vm_address_t inherited = 0;
    if (worker_control->fork_generation) {
        vm_prot_t protection, maximum;
        if (mach_vm_remap(mach_task_self(), &inherited, range.size, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                          range.address, true, &protection, &maximum, VM_INHERIT_NONE) != KERN_SUCCESS) {
            return false;
        }
        mach_vm_protect(mach_task_self(), inherited, range.size, false, VM_PROT_READ);
    }
    request.error = prepare_mappings(&request);
    if (request.error) {
        darwin_log("JIT: %s\n", *request.message ? request.message : strerror(request.error));
        for (size_t index = 0; index < request.count; ++index) {
            mmap((void *)request.ranges[index].address, request.ranges[index].size, PROT_NONE,
                 MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        }
    } else {
        for (size_t index = 0; index < request.count; ++index) {
            set(jit.prepared, request.ranges[index], true);
        }
        jit.stubs = (const uint32_t *)shared->range.address;
    }
    if (inherited) {
        if (!request.error) {
            memcpy((void *)alias_of(range.address), (const void *)inherited, range.size);
            sys_icache_invalidate((void *)range.address, range.size);
        }
        mach_vm_deallocate(mach_task_self(), inherited, range.size);
    }
    return !request.error;
}

static bool prepare_page(size_t page) {
    if (!reserve_shared()) {
        return false;
    }
    const window *window = window_of(address_of(page));
    if (!window) {
        size_t first = page, last = page;
        while (first && needs_preparation(first - 1) && !window_of(address_of(first - 1))) {
            --first;
        }
        while (needs_preparation(last + 1) && !window_of(address_of(last + 1))) {
            ++last;
        }
        window = add_window((range){address_of(first), (last - first + 1) * DARWIN_PAGE_SIZE});
        if (!window) {
            return false;
        }
    }
    size_t start = page_of(window->range.address), end = start + window->range.size / DARWIN_PAGE_SIZE;
    start += (page - start) / (SEGMENT_SIZE / DARWIN_PAGE_SIZE) * (SEGMENT_SIZE / DARWIN_PAGE_SIZE);
    end = MIN(end, start + SEGMENT_SIZE / DARWIN_PAGE_SIZE);
    size_t first = page, last = page;
    while (first > start && needs_preparation(first - 1)) {
        --first;
    }
    while (last + 1 < end && needs_preparation(last + 1)) {
        ++last;
    }
    return prepare((range){address_of(first), (last - first + 1) * DARWIN_PAGE_SIZE});
}

static bool prepare_all(uintptr_t address, size_t size) {
    for (size_t page = page_of(address); page <= page_of(address + size - 1); ++page) {
        if (needs_preparation(page) && !prepare_page(page)) {
            return false;
        }
    }
    return true;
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
    signals_block(mask);
    jit_lock();
}

static void leave(const sigset_t *mask) {
    jit_unlock();
    pthread_sigmask(SIG_SETMASK, mask, nullptr);
}

bool jit_available(void) {
    if (__builtin_available(iOS 26, *)) {
        return darwin_client_jit_available(worker_process.broker);
    }
    return false;
}

void *jit_mmap(size_t size) {
    size_t length = DARWIN_PAGE_ROUND(size);
    if (!size || length < size) {
        errno = size ? ENOMEM : EINVAL;
        return MAP_FAILED;
    }
    if (!jit_available()) {
        errno = EPERM;
        return MAP_FAILED;
    }
    sigset_t mask;
    enter(&mask);
    uintptr_t address = 0;
    if (!jit.refused && reserve_shared()) {
        worker_taint();
        address = find_unused(length);
        if (!address) {
            const window *window = reserve_window(MAX(length, SHARED_SIZE));
            address = window ? window->range.address : 0;
        }
    }
    if (address) {
        set(worker_control->jit_pages, (range){address, length}, true);
        if (!prepare_all(address, MIN(length, SEGMENT_SIZE))) {
            set(worker_control->jit_pages, (range){address, length}, false);
            jit.refused = !jit.stubs;
            address = 0;
        }
    }
    leave(&mask);
    if (!address) {
        errno = EPERM;
        return MAP_FAILED;
    }
    return (void *)address;
}

static void clear(uintptr_t address, size_t size) {
    for (size_t page = page_of(address); page <= page_of(address + size - 1); ++page) {
        if (is_set(jit.prepared, page)) {
            memset((void *)alias_of(address_of(page)), 0, DARWIN_PAGE_SIZE);
        } else if (worker_control->fork_generation) {
            mmap((void *)address_of(page), DARWIN_PAGE_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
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
    set(worker_control->jit_pages, (range){address, DARWIN_PAGE_ROUND(size)}, false);
    leave(&mask);
}

bool jit_write(uintptr_t address, const void *source, size_t size) {
    sigset_t mask;
    enter(&mask);
    bool ready = prepare_all(address, size);
    if (ready) {
        memcpy((void *)alias_of(address), source, size);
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
static bool store(uintptr_t address, ucontext_t *context) {
    _STRUCT_ARM_THREAD_STATE64 *state = &context->uc_mcontext->__ss;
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
    jit_perform(registers, context->uc_mcontext->__ns.__v, stub);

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

bool jit_handle_fault(uintptr_t address, ucontext_t *context) {
    if (!jit_contains(address, 1)) {
        return false;
    }
    jit_lock();
    bool prepared = is_set(jit.prepared, page_of(address));
    bool handled = prepare_all(address, STORE_MAX) && (!prepared || store(address, context));
    jit_unlock();
    return handled;
}
