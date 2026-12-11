#include "darwin_internal.h"

#include <TargetConditionals.h>
#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <malloc/malloc.h>
#include <mach/mach.h>
#include <os/lock.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

// MARK: - Executable memory

typedef enum : uint8_t {
    EXEC_PAGE_FRESH,
    EXEC_PAGE_CODE_FREE,
    EXEC_PAGE_CODE_USED,
    EXEC_PAGE_DATA_FREE,
    EXEC_PAGE_DATA_USED,
} exec_page_state;

// All guest code lives in one contiguous executable view that is written through a writable alias of the same memory.
// A debugger prepares both views under iOS 26 TXM; otherwise this process makes them. Neither TXM nor XNU before it
// lets an executable mapping go away again (deallocating it leaves an inaccessible entry), so pages that once held
// code only ever take code again and data goes to pages that never did.
static struct {
    os_unfair_lock lock;
    bool prepared;
    uintptr_t base;
    uint8_t *rw;
    size_t size;
    exec_page_state *pages;
    _Atomic size_t code_bytes;
} exec_memory = {
    .lock = OS_UNFAIR_LOCK_INIT,
};

static void exec_memory_set_locked(bool prepared, uintptr_t rx, uint8_t *rw, size_t size) {
    exec_memory.prepared = prepared;
    exec_memory.base = rx;
    exec_memory.rw = rw;
    exec_memory.size = size;
    exec_memory.pages = calloc(size / DARWIN_PAGE_SIZE, sizeof(exec_page_state));
}

// The swipterm_jit_request_region index of the memory a debugger prepares for guest code, or -1.
static int exec_memory_request = -1;

int swipterm_darwin_request_jit_memory(void) {
    os_unfair_lock_lock(&exec_memory.lock);
    int result = 0;
    if (exec_memory_request < 0) {
        result = swipterm_jit_request_region(DARWIN_PREPARED_EXEC_SIZE);
        if (result >= 0) {
            exec_memory_request = result;
            result = 0;
        }
    }
    os_unfair_lock_unlock(&exec_memory.lock);
    return result;
}

// Makes the executable views of JIT memory for guest code. Called with the lock held.
static bool exec_jit_init_locked(char **error_message) {
    void *prepared_rx, *prepared_rw;
    size_t prepared_size;
    if (swipterm_jit_region(exec_memory_request, &prepared_rx, &prepared_rw, &prepared_size)) {
        exec_memory_set_locked(true, (uintptr_t)prepared_rx, prepared_rw, prepared_size);
        return true;
    }
#if TARGET_OS_IPHONE && !TARGET_OS_SIMULATOR
    if (!swipterm_jit_is_prepared()) {
        darwin_set_error(error_message, "JIT is not enabled for this process");
        return false;
    }
    if (__builtin_available(iOS 26.0, *)) {
        // TXM kills the process for code it did not see prepared, so guest code needs the debugger-prepared arena.
        darwin_set_error(error_message, "JIT memory for guest code is not prepared; call "
                                        "swipterm_darwin_request_jit_memory before swipterm_jit_prepare");
        return false;
    }
#endif
    vm_address_t rw = 0;
    vm_address_t rx = 0;
    vm_prot_t current, maximum;
    kern_return_t kr = vm_allocate(mach_task_self(), &rw, DARWIN_EXEC_REGION_SIZE, VM_FLAGS_ANYWHERE);
    if (kr == KERN_SUCCESS) {
        // The writable side must be the original entry and the executable side its remap.
        kr = vm_remap(mach_task_self(), &rx, DARWIN_EXEC_REGION_SIZE, 0, VM_FLAGS_ANYWHERE, mach_task_self(), rw, FALSE,
                      &current, &maximum, VM_INHERIT_NONE);
        if (kr != KERN_SUCCESS) {
            vm_deallocate(mach_task_self(), rw, DARWIN_EXEC_REGION_SIZE);
        }
    }
    if (kr != KERN_SUCCESS) {
        darwin_set_error(error_message, "cannot reserve %zu MiB for guest code: %s", DARWIN_EXEC_REGION_SIZE >> 20,
                         mach_error_string(kr));
        return false;
    }
    exec_memory_set_locked(false, rx, (uint8_t *)rw, DARWIN_EXEC_REGION_SIZE);
    return true;
}

// Guest code for the interpreter lives in ordinary memory, read-only once committed. Called with the lock held.
static bool exec_interpreter_init_locked(char **error_message) {
    vm_address_t base = 0;
    kern_return_t kr = vm_allocate(mach_task_self(), &base, DARWIN_EXEC_REGION_SIZE, VM_FLAGS_ANYWHERE);
    if (kr != KERN_SUCCESS) {
        darwin_set_error(error_message, "cannot reserve %zu MiB for guest code: %s", DARWIN_EXEC_REGION_SIZE >> 20,
                         mach_error_string(kr));
        return false;
    }
    exec_memory_set_locked(false, base, (uint8_t *)base, DARWIN_EXEC_REGION_SIZE);
    darwin_interp_global_init();
    darwin_interpreting = true;
    return true;
}

int darwin_exec_init(swipterm_darwin_execution_mode mode, char **error_message) {
    os_unfair_lock_lock(&exec_memory.lock);
    bool ready = exec_memory.base != 0;
    if (ready) {
        if ((mode == SWIPTERM_DARWIN_EXECUTION_JIT && darwin_interpreting) ||
            (mode == SWIPTERM_DARWIN_EXECUTION_INTERPRETER && !darwin_interpreting)) {
            darwin_set_error(error_message, "guest code already runs %s in this process",
                             darwin_interpreting ? "in the interpreter" : "with JIT");
            os_unfair_lock_unlock(&exec_memory.lock);
            return EINVAL;
        }
    } else if (mode == SWIPTERM_DARWIN_EXECUTION_JIT) {
        ready = exec_jit_init_locked(error_message);
    } else if (mode == SWIPTERM_DARWIN_EXECUTION_INTERPRETER) {
        ready = exec_interpreter_init_locked(error_message);
    } else {
        char *jit_error = nullptr;
        ready = exec_jit_init_locked(&jit_error) || exec_interpreter_init_locked(error_message);
        free(jit_error);
    }
    os_unfair_lock_unlock(&exec_memory.lock);
    return ready ? 0 : ENOMEM;
}

bool darwin_exec_has_spare(size_t size) {
    os_unfair_lock_lock(&exec_memory.lock);
    size_t free_pages = 0, count = exec_memory.size / DARWIN_PAGE_SIZE;
    for (size_t page = 0; page < count; ++page) {
        free_pages += exec_memory.pages[page] != EXEC_PAGE_CODE_USED && exec_memory.pages[page] != EXEC_PAGE_DATA_USED;
    }
    os_unfair_lock_unlock(&exec_memory.lock);
    return free_pages * DARWIN_PAGE_SIZE >= size + exec_memory.size / 2;
}

bool darwin_exec_contains(uintptr_t address) {
    return address - exec_memory.base < exec_memory.size;
}

enum : size_t {
    GUEST_EXEC_RANGES = 64,
};

// Memory that guests mapped executable (or MAP_JIT), which stays writable and non-executable for the interpreter to
// run code from. Read without the lock.
static struct {
    _Atomic uintptr_t start;
    _Atomic uintptr_t end;
} guest_exec[GUEST_EXEC_RANGES];
static os_unfair_lock guest_exec_lock = OS_UNFAIR_LOCK_INIT;

static bool guest_exec_add_locked(uintptr_t start, uintptr_t end) {
    for (size_t index = 0; index < GUEST_EXEC_RANGES; ++index) {
        if (atomic_load_explicit(&guest_exec[index].end, memory_order_relaxed) == 0) {
            atomic_store_explicit(&guest_exec[index].start, start, memory_order_relaxed);
            atomic_store_explicit(&guest_exec[index].end, end, memory_order_release);
            return true;
        }
    }
    return false;
}

void darwin_exec_register(uintptr_t address, size_t size, bool executable) {
    if (!darwin_interpreting || size == 0) {
        return;
    }
    uintptr_t end = address + size;
    os_unfair_lock_lock(&guest_exec_lock);
    for (size_t index = 0; index < GUEST_EXEC_RANGES; ++index) {
        uintptr_t range_start = atomic_load_explicit(&guest_exec[index].start, memory_order_relaxed);
        uintptr_t range_end = atomic_load_explicit(&guest_exec[index].end, memory_order_relaxed);
        if (range_end == 0 || range_end <= address || range_start >= end) {
            continue;
        }
        atomic_store_explicit(&guest_exec[index].end, 0, memory_order_release);
        if (range_start < address) {
            guest_exec_add_locked(range_start, address);
        }
        if (range_end > end) {
            guest_exec_add_locked(end, range_end);
        }
    }
    if (executable && !guest_exec_add_locked(address, end)) {
        darwin_log("darwin: interpreter: more than %zu executable mappings\n", (size_t)GUEST_EXEC_RANGES);
    }
    os_unfair_lock_unlock(&guest_exec_lock);
    darwin_interp_invalidate(address, size);
}

bool darwin_exec_code(uintptr_t address) {
    size_t offset = address - exec_memory.base;
    if (offset < exec_memory.size) {
        return exec_memory.pages[offset / DARWIN_PAGE_SIZE] == EXEC_PAGE_CODE_USED;
    }
    if (!darwin_interpreting) {
        return false;
    }
    for (size_t index = 0; index < GUEST_EXEC_RANGES; ++index) {
        uintptr_t end = atomic_load_explicit(&guest_exec[index].end, memory_order_acquire);
        if (address < end && address >= atomic_load_explicit(&guest_exec[index].start, memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

size_t darwin_exec_code_bytes(void) {
    return atomic_load_explicit(&exec_memory.code_bytes, memory_order_relaxed);
}

static bool page_takes(exec_page_state state, bool code) {
    return state == EXEC_PAGE_FRESH || state == (code ? EXEC_PAGE_CODE_FREE : EXEC_PAGE_DATA_FREE);
}

// Whether page `page` of an image holds code.
static bool page_is_code(size_t page, const darwin_range *code, uint32_t code_count) {
    size_t offset = page * DARWIN_PAGE_SIZE;
    for (uint32_t index = 0; index < code_count; ++index) {
        if (offset >= code[index].offset && offset - code[index].offset < code[index].size) {
            return true;
        }
    }
    return false;
}

static uintptr_t exec_reserve_locked(size_t size, const darwin_range *code, uint32_t code_count) {
    size_t count = exec_memory.size / DARWIN_PAGE_SIZE;
    size_t need = size / DARWIN_PAGE_SIZE;
    for (size_t start = 0; start + need <= count; ++start) {
        size_t index = 0;
        while (index < need && page_takes(exec_memory.pages[start + index], page_is_code(index, code, code_count))) {
            ++index;
        }
        if (index == need) {
            for (index = 0; index < need; ++index) {
                exec_memory.pages[start + index] =
                    page_is_code(index, code, code_count) ? EXEC_PAGE_CODE_USED : EXEC_PAGE_DATA_USED;
            }
            return exec_memory.base + start * DARWIN_PAGE_SIZE;
        }
        // A page in use fits no page of an image, so no start up to it does either; a free page still fits pages of
        // its own kind at other starts.
        exec_page_state state = exec_memory.pages[start + index];
        if (state == EXEC_PAGE_CODE_USED || state == EXEC_PAGE_DATA_USED) {
            start += index;
        }
    }
    return 0;
}

uintptr_t darwin_exec_reserve(size_t size, const darwin_range *code, uint32_t code_count) {
    os_unfair_lock_lock(&exec_memory.lock);
    uintptr_t address = exec_reserve_locked(size, code, code_count);
    os_unfair_lock_unlock(&exec_memory.lock);
    return address;
}

bool darwin_exec_commit_code(uintptr_t address, const void *staging, size_t size, char **error_message) {
    if (darwin_interpreting) {
        mprotect((void *)address, size, PROT_READ | PROT_WRITE);
        memcpy((void *)address, staging, size);
        mprotect((void *)address, size, PROT_READ);
        darwin_interp_invalidate(address, size);
        atomic_fetch_add_explicit(&exec_memory.code_bytes, size, memory_order_relaxed);
        return true;
    }
    memcpy(exec_memory.rw + (address - exec_memory.base), staging, size);
    if (!exec_memory.prepared && mprotect((void *)address, size, PROT_READ | PROT_EXEC) != 0) {
        darwin_set_error(error_message, "mprotect(PROT_READ | PROT_EXEC) at %p failed: %s", (void *)address,
                         strerror(errno));
        return false;
    }
    sys_icache_invalidate((void *)address, size);
    atomic_fetch_add_explicit(&exec_memory.code_bytes, size, memory_order_relaxed);
    return true;
}

void darwin_exec_release(uintptr_t address, size_t size, const darwin_range *code, uint32_t code_count,
                         bool committed) {
    darwin_interp_release(address, size);
    size_t data_start = 0;
    for (uint32_t range = 0; range <= code_count; ++range) {
        size_t data_end = range < code_count ? code[range].offset : size;
        if (data_end > data_start) {
            // Returns the private data pages to zero-fill memory.
            vm_address_t target = address + data_start;
            (void)vm_allocate(mach_task_self(), &target, data_end - data_start, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE);
        }
        if (range == code_count) {
            break;
        }
        data_start = code[range].offset + code[range].size;
        if (!committed) {
            continue;
        }
        atomic_fetch_sub_explicit(&exec_memory.code_bytes, code[range].size, memory_order_relaxed);
        if (darwin_interpreting) {
            continue;
        }
        // brk #1 so that stale calls into a released image trap at a recognizable address.
        uint32_t *words = (uint32_t *)(exec_memory.rw + (address + code[range].offset - exec_memory.base));
        for (size_t index = 0; index < code[range].size / 4; ++index) {
            words[index] = 0xD4200020U;
        }
        sys_icache_invalidate((void *)(address + code[range].offset), code[range].size);
    }
    size_t first = (address - exec_memory.base) / DARWIN_PAGE_SIZE;
    os_unfair_lock_lock(&exec_memory.lock);
    for (size_t page = first; page < first + size / DARWIN_PAGE_SIZE; ++page) {
        exec_page_state *state = &exec_memory.pages[page];
        *state = *state == EXEC_PAGE_CODE_USED ? EXEC_PAGE_CODE_FREE : EXEC_PAGE_DATA_FREE;
    }
    os_unfair_lock_unlock(&exec_memory.lock);
}

bool darwin_exec_place_data(uintptr_t address, void *staging, size_t size, char **error_message) {
    vm_address_t target = address;
    vm_prot_t current, maximum;
    kern_return_t kr = vm_remap(mach_task_self(), &target, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                mach_task_self(), (vm_address_t)staging, FALSE, &current, &maximum, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) {
        darwin_set_error(error_message, "vm_remap at %p failed: %s", (void *)address, mach_error_string(kr));
        return false;
    }
    vm_deallocate(mach_task_self(), (vm_address_t)staging, size);
    return true;
}

// MARK: - Domain

// MARK: - Host zone

// Host code frees, sizes and reallocates memory that guests allocated, such as the bytes of NSData made without
// copying. A malloc zone registered with the host claims the domain heaps for it.
static darwin_domain **heap_domains;
static size_t heap_domain_count;
static os_unfair_lock heap_domains_lock = OS_UNFAIR_LOCK_INIT;

static void heap_domain_add(darwin_domain *domain) {
    os_unfair_lock_lock(&heap_domains_lock);
    heap_domains = realloc(heap_domains, (heap_domain_count + 1) * sizeof(*heap_domains));
    heap_domains[heap_domain_count++] = domain;
    os_unfair_lock_unlock(&heap_domains_lock);
}

static void heap_domain_remove(darwin_domain *domain) {
    os_unfair_lock_lock(&heap_domains_lock);
    for (size_t index = 0; index < heap_domain_count; ++index) {
        if (heap_domains[index] == domain) {
            heap_domains[index] = heap_domains[--heap_domain_count];
            break;
        }
    }
    os_unfair_lock_unlock(&heap_domains_lock);
}

static darwin_domain *heap_domain_of(const void *pointer) {
    darwin_domain *found = nullptr;
    os_unfair_lock_lock(&heap_domains_lock);
    for (size_t index = 0; index < heap_domain_count && found == nullptr; ++index) {
        if (darwin_heap_contains(heap_domains[index], pointer)) {
            found = heap_domains[index];
        }
    }
    os_unfair_lock_unlock(&heap_domains_lock);
    return found;
}

static size_t zone_size(malloc_zone_t *zone, const void *pointer) {
    (void)zone;
    darwin_domain *domain = heap_domain_of(pointer);
    return domain == nullptr ? 0 : darwin_heap_size(domain, pointer);
}

static void zone_free(malloc_zone_t *zone, void *pointer) {
    (void)zone;
    darwin_domain *domain = heap_domain_of(pointer);
    if (domain != nullptr) {
        darwin_heap_free(domain, pointer);
    }
}

static void zone_free_definite_size(malloc_zone_t *zone, void *pointer, size_t size) {
    (void)size;
    zone_free(zone, pointer);
}

static void *zone_malloc(malloc_zone_t *zone, size_t size) {
    (void)zone;
    return malloc(size);
}

static void *zone_calloc(malloc_zone_t *zone, size_t count, size_t size) {
    (void)zone;
    return calloc(count, size);
}

static void *zone_valloc(malloc_zone_t *zone, size_t size) {
    (void)zone;
    return valloc(size);
}

static void *zone_memalign(malloc_zone_t *zone, size_t alignment, size_t size) {
    (void)zone;
    void *pointer = nullptr;
    return posix_memalign(&pointer, alignment, size) == 0 ? pointer : nullptr;
}

static void *zone_realloc(malloc_zone_t *zone, void *pointer, size_t size) {
    (void)zone;
    darwin_domain *domain = heap_domain_of(pointer);
    if (domain == nullptr) {
        return realloc(pointer, size);
    }
    void *result = darwin_heap_alloc(domain, size, 16);
    if (result != nullptr) {
        size_t old = darwin_heap_size(domain, pointer);
        memcpy(result, pointer, old < size ? old : size);
        darwin_heap_free(domain, pointer);
    }
    return result;
}

static void zone_destroy(malloc_zone_t *zone) {
    (void)zone;
}

static kern_return_t zone_enumerator(task_t task, void *context, unsigned type, vm_address_t zone,
                                     memory_reader_t reader, vm_range_recorder_t recorder) {
    (void)task;
    (void)context;
    (void)type;
    (void)zone;
    (void)reader;
    (void)recorder;
    return KERN_SUCCESS;
}

static size_t zone_good_size(malloc_zone_t *zone, size_t size) {
    (void)zone;
    return size;
}

static boolean_t zone_check(malloc_zone_t *zone) {
    (void)zone;
    return true;
}

static void zone_print(malloc_zone_t *zone, boolean_t verbose) {
    (void)zone;
    (void)verbose;
}

static void zone_log(malloc_zone_t *zone, void *address) {
    (void)zone;
    (void)address;
}

static void zone_lock(malloc_zone_t *zone) {
    (void)zone;
}

static void zone_statistics(malloc_zone_t *zone, malloc_statistics_t *statistics) {
    (void)zone;
    *statistics = (malloc_statistics_t){0};
}

static boolean_t zone_locked(malloc_zone_t *zone) {
    (void)zone;
    return false;
}

static malloc_introspection_t zone_introspection = {
    .enumerator = zone_enumerator,
    .good_size = zone_good_size,
    .check = zone_check,
    .print = zone_print,
    .log = zone_log,
    .force_lock = zone_lock,
    .force_unlock = zone_lock,
    .statistics = zone_statistics,
    .zone_locked = zone_locked,
};

static malloc_zone_t host_zone = {
    .size = zone_size,
    .malloc = zone_malloc,
    .calloc = zone_calloc,
    .valloc = zone_valloc,
    .free = zone_free,
    .realloc = zone_realloc,
    .destroy = zone_destroy,
    .zone_name = "SwiptermGuestHeap",
    .introspect = &zone_introspection,
    .version = 8,
    .memalign = zone_memalign,
    .free_definite_size = zone_free_definite_size,
};

static void host_zone_register(void) {
    malloc_zone_register(&host_zone);
}


darwin_domain *darwin_domain_create(darwin_container *container, char **error_message) {
    vm_address_t arena = 0;
    kern_return_t kr = vm_allocate(mach_task_self(), &arena, DARWIN_CHUNK_SIZE, VM_FLAGS_ANYWHERE);
    if (kr != KERN_SUCCESS) {
        darwin_set_error(error_message, "cannot reserve %zu MiB process memory: %s", DARWIN_CHUNK_SIZE >> 20,
                         mach_error_string(kr));
        return nullptr;
    }
    darwin_domain *domain = calloc(1, sizeof(*domain));
    domain->container = container;
    pthread_mutex_init(&domain->lock, nullptr);
    pthread_cond_init(&domain->cond, nullptr);
    domain->refs = 1;
    domain->arena = (uintptr_t)arena;
    domain->libc = (darwin_libc *)arena;
    domain->regions = malloc(sizeof(darwin_region));
    domain->regions[0] = (darwin_region){.base = arena, .size = DARWIN_CHUNK_SIZE, .owned = true};
    domain->region_count = 1;
    darwin_heap_init(domain);
    static pthread_once_t zone_once = PTHREAD_ONCE_INIT;
    pthread_once(&zone_once, host_zone_register);
    heap_domain_add(domain);
    pthread_mutex_lock(&container->lock);
    domain->next = container->domains;
    container->domains = domain;
    container->live_domains++;
    pthread_mutex_unlock(&container->lock);
    return domain;
}

static void add_region_locked(darwin_domain *domain, uintptr_t base, size_t size, bool owned) {
    domain->regions = realloc(domain->regions, (domain->region_count + 1) * sizeof(darwin_region));
    domain->regions[domain->region_count++] = (darwin_region){.base = base, .size = size, .owned = owned};
}

void darwin_domain_add_region(darwin_domain *domain, uintptr_t base, size_t size) {
    pthread_mutex_lock(&domain->lock);
    add_region_locked(domain, base, size, false);
    pthread_mutex_unlock(&domain->lock);
}

uintptr_t darwin_domain_grow(darwin_domain *domain, size_t size) {
    size = (size + DARWIN_CHUNK_SIZE - 1) & ~(DARWIN_CHUNK_SIZE - 1);
    vm_address_t base = 0;
    if (vm_allocate(mach_task_self(), &base, size, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) {
        return 0;
    }
    pthread_mutex_lock(&domain->lock);
    add_region_locked(domain, base, size, true);
    pthread_mutex_unlock(&domain->lock);
    return base;
}

static bool region_remap(vm_address_t *target, int flags, vm_address_t source, size_t size, bool copy) {
    vm_prot_t current, maximum;
    return vm_remap(mach_task_self(), target, size, 0, flags, mach_task_self(), source, copy, &current, &maximum,
                    VM_INHERIT_NONE) == KERN_SUCCESS;
}

static void version_discard(darwin_domain *domain, darwin_version *version) {
    for (size_t index = 0; index < version->shadow_count && index < domain->region_count; ++index) {
        if (version->shadows[index] != 0) {
            vm_deallocate(mach_task_self(), version->shadows[index], domain->regions[index].size);
        }
    }
    free(version->shadows);
    version->shadows = nullptr;
    version->shadow_count = 0;
}

// Moves the live mapping of every region into shadows of `version`, or copies it when `copy` is set.
static bool version_save(darwin_domain *domain, darwin_version *version, bool copy) {
    version_discard(domain, version);
    version->shadows = calloc(domain->region_count, sizeof(uintptr_t));
    version->shadow_count = domain->region_count;
    for (size_t index = 0; index < domain->region_count; ++index) {
        vm_address_t shadow = 0;
        if (!region_remap(&shadow, VM_FLAGS_ANYWHERE, domain->regions[index].base, domain->regions[index].size,
                          copy)) {
            version_discard(domain, version);
            return false;
        }
        version->shadows[index] = (uintptr_t)shadow;
    }
    return true;
}

// Regions added after the version was saved keep whatever is mapped; the process has no data there.
static void version_restore(darwin_domain *domain, darwin_version *version) {
    for (size_t index = 0; index < version->shadow_count && index < domain->region_count; ++index) {
        if (version->shadows[index] == 0) {
            continue;
        }
        vm_address_t target = domain->regions[index].base;
        if (!region_remap(&target, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, version->shadows[index],
                          domain->regions[index].size, false)) {
            abort();
        }
        vm_deallocate(mach_task_self(), version->shadows[index], domain->regions[index].size);
    }
    free(version->shadows);
    version->shadows = nullptr;
    version->shadow_count = 0;
}

void darwin_domain_switch_locked(darwin_domain *domain, darwin_process *process) {
    if (domain->owner != nullptr && !version_save(domain, &domain->owner->version, false)) {
        abort();
    }
    version_restore(domain, &process->version);
    domain->owner = process;
}

bool darwin_domain_snapshot_locked(darwin_process *parent, darwin_process *child, char **error_message) {
    darwin_domain *domain = parent->domain;
    if (!version_save(domain, &parent->version, true)) {
        darwin_set_error(error_message, "cannot snapshot the address space");
        return false;
    }
    child->domain = domain;
    domain->refs++;
    domain->members++;
    domain->owner = child;
    darwin_mappings_fork_locked(domain, parent, child);
    return true;
}

void darwin_domain_discard(darwin_domain *domain) {
    heap_domain_remove(domain);
    for (size_t index = domain->image_count; index > 0; --index) {
        darwin_image_detach(domain, domain->images[index - 1]);
    }
    free(domain->images);
    for (size_t index = 0; index < domain->region_count; ++index) {
        if (domain->regions[index].owned) {
            vm_deallocate(mach_task_self(), domain->regions[index].base, domain->regions[index].size);
        }
    }
    darwin_container *container = domain->container;
    pthread_mutex_lock(&container->lock);
    for (darwin_domain **link = &container->domains; *link != nullptr; link = &(*link)->next) {
        if (*link == domain) {
            *link = domain->next;
            break;
        }
    }
    container->live_domains--;
    pthread_mutex_unlock(&container->lock);
    darwin_dispatch_domain_discard(domain);
    free(domain->regions);
    pthread_mutex_destroy(&domain->lock);
    pthread_cond_destroy(&domain->cond);
    free(domain);
}

void darwin_domain_leave(darwin_domain *domain, darwin_process *process) {
    pthread_mutex_lock(&domain->lock);
    version_discard(domain, &process->version);
    darwin_mappings_leave_locked(domain, process);
    if (domain->owner == process) {
        domain->owner = nullptr;
    }
    domain->members--;
    bool destroy = --domain->refs == 0;
    pthread_cond_broadcast(&domain->cond);
    pthread_mutex_unlock(&domain->lock);
    if (destroy) {
        darwin_domain_discard(domain);
    }
}

// MARK: - Domain heap

enum : uint32_t {
    PAGE_FREE = 0,
    PAGE_SMALL = 1U << 28,
    PAGE_LARGE = 2U << 28,
    PAGE_CONT = 3U << 28,
    PAGE_KIND_MASK = 0xFU << 28,
    PAGE_VALUE_MASK = (1U << 28) - 1,
    HEAP_CLASS_COUNT = 32,
    HEAP_MAX_CHUNKS = 256,
    CHUNK_FREE_RUNS = 1024,
    HEAP_SMALL_MAX = 8192,
};

static const uint32_t heap_classes[HEAP_CLASS_COUNT] = {
    16,   32,   48,   64,   80,   96,   112,  128,  160,  192,  224,  256,  320,  384,  448,  512,
    640,  768,  896,  1024, 1280, 1536, 1792, 2048, 2560, 3072, 3584, 4096, 5120, 6144, 7168, 8192,
};

typedef struct {
    uint32_t page;
    uint32_t count;
} heap_run;

// Lives at the start of each chunk (after the heap header in the first one). Page indices are chunk-relative.
typedef struct {
    uintptr_t base;
    uint32_t page_count;
    uint32_t top;
    uint32_t run_count;
    heap_run runs[CHUNK_FREE_RUNS];
    uint32_t map[];
} heap_chunk;

// Lives in domain memory, so every member of the domain has its own heap state.
typedef struct {
    os_unfair_lock lock;
    size_t used;
    uint32_t chunk_count;
    heap_chunk *chunks[HEAP_MAX_CHUNKS];
    void *bins[HEAP_CLASS_COUNT];
} darwin_heap;

static darwin_heap *heap_of(darwin_domain *domain) {
    return (darwin_heap *)(domain->arena + DARWIN_STATE_SIZE);
}

static void chunk_init(darwin_heap *heap, heap_chunk *chunk, uintptr_t base, size_t size) {
    chunk->base = base;
    chunk->page_count = (uint32_t)(size / DARWIN_PAGE_SIZE);
    size_t meta = (uintptr_t)chunk + sizeof(heap_chunk) + chunk->page_count * sizeof(uint32_t) - base;
    chunk->top = (uint32_t)(DARWIN_PAGE_ROUND(meta) / DARWIN_PAGE_SIZE);
    heap->chunks[heap->chunk_count++] = chunk;
}

void darwin_heap_init(darwin_domain *domain) {
    darwin_heap *heap = heap_of(domain);
    heap->lock = OS_UNFAIR_LOCK_INIT;
    chunk_init(heap, (heap_chunk *)(heap + 1), domain->arena, DARWIN_CHUNK_SIZE);
}

static heap_chunk *chunk_containing(darwin_heap *heap, uintptr_t address) {
    for (uint32_t index = 0; index < heap->chunk_count; ++index) {
        heap_chunk *chunk = heap->chunks[index];
        if (address - chunk->base < (size_t)chunk->page_count * DARWIN_PAGE_SIZE) {
            return chunk;
        }
    }
    return nullptr;
}

bool darwin_heap_contains(darwin_domain *domain, const void *pointer) {
    return chunk_containing(heap_of(domain), (uintptr_t)pointer) != nullptr;
}

size_t darwin_heap_used(darwin_domain *domain) {
    return heap_of(domain)->used;
}

static void chunk_run_insert(heap_chunk *chunk, uint32_t page, uint32_t count) {
    uint32_t index = 0;
    while (index < chunk->run_count && chunk->runs[index].page < page) {
        index++;
    }
    if (index > 0 && chunk->runs[index - 1].page + chunk->runs[index - 1].count == page) {
        chunk->runs[index - 1].count += count;
        if (index < chunk->run_count && page + count == chunk->runs[index].page) {
            chunk->runs[index - 1].count += chunk->runs[index].count;
            memmove(&chunk->runs[index], &chunk->runs[index + 1], (chunk->run_count - index - 1) * sizeof(heap_run));
            chunk->run_count--;
        }
    } else if (index < chunk->run_count && page + count == chunk->runs[index].page) {
        chunk->runs[index].page = page;
        chunk->runs[index].count += count;
    } else if (chunk->run_count < CHUNK_FREE_RUNS) {
        memmove(&chunk->runs[index + 1], &chunk->runs[index], (chunk->run_count - index) * sizeof(heap_run));
        chunk->runs[index] = (heap_run){.page = page, .count = count};
        chunk->run_count++;
    }
    if (chunk->run_count > 0) {
        heap_run *last = &chunk->runs[chunk->run_count - 1];
        if (last->page + last->count == chunk->top) {
            chunk->top = last->page;
            chunk->run_count--;
        }
    }
}

static bool chunk_pages_take(heap_chunk *chunk, uint32_t count, uint32_t *page_out) {
    for (uint32_t index = 0; index < chunk->run_count; ++index) {
        heap_run *run = &chunk->runs[index];
        if (run->count >= count) {
            *page_out = run->page;
            run->page += count;
            run->count -= count;
            if (run->count == 0) {
                memmove(run, run + 1, (chunk->run_count - index - 1) * sizeof(heap_run));
                chunk->run_count--;
            }
            return true;
        }
    }
    if (chunk->top + count > chunk->page_count) {
        return false;
    }
    *page_out = chunk->top;
    chunk->top += count;
    return true;
}

static heap_chunk *heap_pages_take(darwin_domain *domain, darwin_heap *heap, uint32_t count, uint32_t *page_out) {
    for (uint32_t index = 0; index < heap->chunk_count; ++index) {
        if (chunk_pages_take(heap->chunks[index], count, page_out)) {
            return heap->chunks[index];
        }
    }
    if (heap->chunk_count == HEAP_MAX_CHUNKS) {
        return nullptr;
    }
    size_t meta = sizeof(heap_chunk) + ((size_t)count + 1) * sizeof(uint32_t) * 2;
    size_t want = (size_t)count * DARWIN_PAGE_SIZE + DARWIN_PAGE_ROUND(meta);
    size_t size = want < DARWIN_CHUNK_SIZE ? DARWIN_CHUNK_SIZE : want;
    uintptr_t base = darwin_domain_grow(domain, size);
    if (base == 0) {
        return nullptr;
    }
    size = (size + DARWIN_CHUNK_SIZE - 1) & ~(DARWIN_CHUNK_SIZE - 1);
    heap_chunk *chunk = (heap_chunk *)base;
    chunk_init(heap, chunk, base, size);
    return chunk_pages_take(chunk, count, page_out) ? chunk : nullptr;
}

// Pages for `size` bytes at a multiple of `alignment`, a power of two: an alignment above the page size takes the pages
// in between too and returns those before and after the aligned run.
static void *heap_large_locked(darwin_domain *domain, darwin_heap *heap, size_t size, size_t alignment) {
    size_t slack_pages = alignment > DARWIN_PAGE_SIZE ? alignment / DARWIN_PAGE_SIZE - 1 : 0;
    if (size > SIZE_MAX - DARWIN_PAGE_SIZE ||
        DARWIN_PAGE_ROUND(size) / DARWIN_PAGE_SIZE + slack_pages > PAGE_VALUE_MASK) {
        return nullptr;
    }
    uint32_t count = (uint32_t)(DARWIN_PAGE_ROUND(size) / DARWIN_PAGE_SIZE);
    uint32_t slack = (uint32_t)slack_pages;
    uint32_t page;
    heap_chunk *chunk = heap_pages_take(domain, heap, count + slack, &page);
    if (chunk == nullptr) {
        return nullptr;
    }
    if (slack != 0) {
        uintptr_t start = chunk->base + (uintptr_t)page * DARWIN_PAGE_SIZE;
        uintptr_t aligned = (start + alignment - 1) & ~(uintptr_t)(alignment - 1);
        uint32_t lead = (uint32_t)((aligned - start) / DARWIN_PAGE_SIZE);
        if (lead != 0) {
            chunk_run_insert(chunk, page, lead);
        }
        if (slack != lead) {
            chunk_run_insert(chunk, page + lead + count, slack - lead);
        }
        page += lead;
    }
    chunk->map[page] = PAGE_LARGE | count;
    for (uint32_t index = 1; index < count; ++index) {
        chunk->map[page + index] = PAGE_CONT | index;
    }
    heap->used += (size_t)count * DARWIN_PAGE_SIZE;
    return (void *)(chunk->base + (uintptr_t)page * DARWIN_PAGE_SIZE);
}

static uint32_t heap_class_for(size_t size, size_t alignment) {
    for (uint32_t index = 0; index < HEAP_CLASS_COUNT; ++index) {
        uint32_t class_size = heap_classes[index];
        if (class_size >= size &&
            (alignment <= 16 || (class_size % alignment == 0 && (DARWIN_PAGE_SIZE % class_size == 0)))) {
            return index;
        }
    }
    return HEAP_CLASS_COUNT;
}

static bool heap_refill(darwin_domain *domain, darwin_heap *heap, uint32_t class_index) {
    uint32_t class_size = heap_classes[class_index];
    uint32_t pages = class_size <= 1024 ? 1 : 4;
    uint32_t page;
    heap_chunk *chunk = heap_pages_take(domain, heap, pages, &page);
    if (chunk == nullptr) {
        return false;
    }
    for (uint32_t index = 0; index < pages; ++index) {
        chunk->map[page + index] = PAGE_SMALL | class_index;
    }
    uint8_t *base = (uint8_t *)(chunk->base + (uintptr_t)page * DARWIN_PAGE_SIZE);
    size_t count = (size_t)pages * DARWIN_PAGE_SIZE / class_size;
    for (size_t index = count; index > 0; --index) {
        void **slot = (void **)(base + (index - 1) * class_size);
        *slot = heap->bins[class_index];
        heap->bins[class_index] = slot;
    }
    return true;
}

void *darwin_heap_alloc(darwin_domain *domain, size_t size, size_t alignment) {
    darwin_heap *heap = heap_of(domain);
    if (size == 0) {
        size = 1;
    }
    os_unfair_lock_lock(&heap->lock);
    void *result = nullptr;
    uint32_t class_index = size <= HEAP_SMALL_MAX ? heap_class_for(size, alignment) : HEAP_CLASS_COUNT;
    if (class_index < HEAP_CLASS_COUNT) {
        if (heap->bins[class_index] != nullptr || heap_refill(domain, heap, class_index)) {
            void **slot = heap->bins[class_index];
            heap->bins[class_index] = *slot;
            heap->used += heap_classes[class_index];
            result = slot;
        }
    } else {
        result = heap_large_locked(domain, heap, size, alignment);
    }
    os_unfair_lock_unlock(&heap->lock);
    return result;
}

static uint32_t chunk_page_start(heap_chunk *chunk, uint32_t page) {
    uint32_t entry = chunk->map[page];
    if ((entry & PAGE_KIND_MASK) == PAGE_CONT) {
        return page - (entry & PAGE_VALUE_MASK);
    }
    return page;
}

size_t darwin_heap_size(darwin_domain *domain, const void *pointer) {
    heap_chunk *chunk = chunk_containing(heap_of(domain), (uintptr_t)pointer);
    if (chunk == nullptr) {
        return 0;
    }
    uint32_t page = chunk_page_start(chunk, (uint32_t)(((uintptr_t)pointer - chunk->base) / DARWIN_PAGE_SIZE));
    uint32_t entry = chunk->map[page];
    switch (entry & PAGE_KIND_MASK) {
    case PAGE_SMALL:
        return heap_classes[entry & PAGE_VALUE_MASK];
    case PAGE_LARGE:
        return (size_t)(entry & PAGE_VALUE_MASK) * DARWIN_PAGE_SIZE -
               ((uintptr_t)pointer - (chunk->base + (uintptr_t)page * DARWIN_PAGE_SIZE));
    default:
        return 0;
    }
}

static void heap_release_pages_locked(darwin_heap *heap, heap_chunk *chunk, uint32_t page, uint32_t count) {
    for (uint32_t index = 0; index < count; ++index) {
        chunk->map[page + index] = PAGE_FREE;
    }
    heap->used -= (size_t)count * DARWIN_PAGE_SIZE;
    (void)madvise((void *)(chunk->base + (uintptr_t)page * DARWIN_PAGE_SIZE), (size_t)count * DARWIN_PAGE_SIZE,
                  MADV_FREE);
    chunk_run_insert(chunk, page, count);
}

void darwin_heap_free(darwin_domain *domain, void *pointer) {
    darwin_heap *heap = heap_of(domain);
    os_unfair_lock_lock(&heap->lock);
    heap_chunk *chunk = chunk_containing(heap, (uintptr_t)pointer);
    uint32_t page = (uint32_t)(((uintptr_t)pointer - chunk->base) / DARWIN_PAGE_SIZE);
    uint32_t entry = chunk->map[page];
    switch (entry & PAGE_KIND_MASK) {
    case PAGE_SMALL: {
        uint32_t class_index = entry & PAGE_VALUE_MASK;
        *(void **)pointer = heap->bins[class_index];
        heap->bins[class_index] = pointer;
        heap->used -= heap_classes[class_index];
        break;
    }
    case PAGE_LARGE:
        heap_release_pages_locked(heap, chunk, page, entry & PAGE_VALUE_MASK);
        break;
    default:
        break;
    }
    os_unfair_lock_unlock(&heap->lock);
}

void *darwin_pages_alloc(darwin_domain *domain, size_t size) {
    darwin_heap *heap = heap_of(domain);
    os_unfair_lock_lock(&heap->lock);
    void *result = heap_large_locked(domain, heap, size, DARWIN_PAGE_SIZE);
    os_unfair_lock_unlock(&heap->lock);
    return result;
}

static bool page_allocated(heap_chunk *chunk, uint32_t page) {
    uint32_t kind = chunk->map[page] & PAGE_KIND_MASK;
    return page < chunk->top && (kind == PAGE_LARGE || kind == PAGE_CONT);
}

void darwin_pages_free(darwin_domain *domain, void *pointer, size_t size) {
    darwin_heap *heap = heap_of(domain);
    os_unfair_lock_lock(&heap->lock);
    uintptr_t cursor = (uintptr_t)pointer & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1);
    uintptr_t limit = DARWIN_PAGE_ROUND((uintptr_t)pointer + size);
    while (cursor < limit) {
        heap_chunk *chunk = chunk_containing(heap, cursor);
        if (chunk == nullptr) {
            break;
        }
        uint32_t page = (uint32_t)((cursor - chunk->base) / DARWIN_PAGE_SIZE);
        if (!page_allocated(chunk, page)) {
            cursor += DARWIN_PAGE_SIZE;
            continue;
        }
        uint32_t start = chunk_page_start(chunk, page);
        uint32_t end = start + (chunk->map[start] & PAGE_VALUE_MASK);
        uintptr_t limit_page = (limit - chunk->base) / DARWIN_PAGE_SIZE;
        uint32_t stop = limit_page < end ? (uint32_t)limit_page : end;
        if (page > start) {
            chunk->map[start] = PAGE_LARGE | (page - start);
        }
        if (stop < end) {
            chunk->map[stop] = PAGE_LARGE | (end - stop);
            for (uint32_t index = 1; index < end - stop; ++index) {
                chunk->map[stop + index] = PAGE_CONT | index;
            }
        }
        mprotect((void *)cursor, (size_t)(stop - page) * DARWIN_PAGE_SIZE, PROT_READ | PROT_WRITE);
        heap_release_pages_locked(heap, chunk, page, stop - page);
        cursor = chunk->base + (uintptr_t)stop * DARWIN_PAGE_SIZE;
    }
    os_unfair_lock_unlock(&heap->lock);
}

bool darwin_pages_owned(darwin_domain *domain, const void *pointer, size_t size) {
    darwin_heap *heap = heap_of(domain);
    os_unfair_lock_lock(&heap->lock);
    bool owned = size > 0;
    uintptr_t limit = DARWIN_PAGE_ROUND((uintptr_t)pointer + size);
    for (uintptr_t cursor = (uintptr_t)pointer & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1); cursor < limit && owned;
         cursor += DARWIN_PAGE_SIZE) {
        heap_chunk *chunk = chunk_containing(heap, cursor);
        owned = chunk != nullptr && page_allocated(chunk, (uint32_t)((cursor - chunk->base) / DARWIN_PAGE_SIZE));
    }
    os_unfair_lock_unlock(&heap->lock);
    return owned;
}
