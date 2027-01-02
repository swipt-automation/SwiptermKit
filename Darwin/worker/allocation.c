#include "worker/allocation.h"

#include "shared/allocation.h"
#include "worker/control.h"
#include "worker/shim.h"

#include <dlfcn.h>
#include <errno.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <unistd.h>

static allocation_state *state(void) {
    return &worker_control->allocation;
}

// MARK: - Heaps

[[noreturn]] static void invalid_pointer(const void *pointer) {
    char message[128];
    int length = snprintf(message, sizeof(message),
                          "malloc: *** error for object %p: pointer being freed was not allocated\n", pointer);
    (write)(STDERR_FILENO, message, (size_t)length);
    abort();
}

static void program_lock(void) {
    os_unfair_lock_lock(&state()->change_lock);
    heap_lock(&state()->main.heap);
    for (heap_zone *created = state()->created; created; created = created->next) {
        heap_lock(&created->heap);
    }
    heap_space_lock(&state()->program_space);
}

static void program_unlock(void) {
    heap_space_unlock(&state()->program_space);
    for (heap_zone *created = state()->created; created; created = created->next) {
        heap_unlock(&created->heap);
    }
    heap_unlock(&state()->main.heap);
    os_unfair_lock_unlock(&state()->change_lock);
}

static void program_restored(void) {
    state()->change_lock = OS_UNFAIR_LOCK_INIT;
    heap_restored(&state()->main.heap);
    for (heap_zone *created = state()->created; created; created = created->next) {
        heap_restored(&created->heap);
    }
    heap_space_restored(&state()->program_space);
}

void allocation_lock(void) {
    os_unfair_lock_lock(&state()->change_lock);
}

void allocation_unlock(void) {
    os_unfair_lock_unlock(&state()->change_lock);
}

void allocation_restored(void) {
    state()->lock = OS_UNFAIR_LOCK_INIT;
    heap_restored(&state()->runtime);
    heap_space_restored(&state()->runtime_space);
    program_restored();
}

// MARK: - Zones with a heap

static heap *heap_of(malloc_zone_t *zone) {
    return &((heap_zone *)zone)->heap;
}

static size_t zone_size(malloc_zone_t *zone, const void *pointer) {
    return heap_size(heap_of(zone), pointer);
}

static void *zone_malloc(malloc_zone_t *zone, size_t size) {
    return heap_malloc(heap_of(zone), size);
}

static void *zone_calloc(malloc_zone_t *zone, size_t count, size_t size) {
    return heap_calloc(heap_of(zone), count, size);
}

static void *zone_valloc(malloc_zone_t *zone, size_t size) {
    return heap_memalign(heap_of(zone), DARWIN_PAGE_SIZE, size);
}

static void zone_free(malloc_zone_t *zone, void *pointer) {
    if (!heap_free(heap_of(zone), pointer)) {
        invalid_pointer(pointer);
    }
}

static void zone_free_sized(malloc_zone_t *zone, void *pointer, size_t) {
    zone_free(zone, pointer);
}

static void *zone_realloc(malloc_zone_t *zone, void *pointer, size_t size) {
    void *result = heap_realloc(heap_of(zone), pointer, size);
    if (!result && !heap_size(heap_of(zone), pointer)) {
        invalid_pointer(pointer);
    }
    return result;
}

static void *zone_memalign(malloc_zone_t *zone, size_t alignment, size_t size) {
    return heap_memalign(heap_of(zone), alignment, size);
}

// The program cannot do without the first zone.
static void zone_destroy(malloc_zone_t *zone) {
    heap_zone *created = (heap_zone *)zone;
    if (created == &state()->main) {
        return;
    }
    heap_clear(&created->heap);
    os_unfair_lock_lock(&state()->change_lock);
    created->used = false;
    os_unfair_lock_unlock(&state()->change_lock);
}

static unsigned zone_batch_malloc(malloc_zone_t *zone, size_t size, void **results, unsigned count) {
    unsigned index = 0;
    while (index < count && (results[index] = zone->malloc(zone, size))) {
        ++index;
    }
    return index;
}

static void zone_batch_free(malloc_zone_t *zone, void **pointers, unsigned count) {
    for (unsigned index = 0; index < count; ++index) {
        zone->free(zone, pointers[index]);
    }
}

static boolean_t zone_claimed_address(malloc_zone_t *, void *pointer) {
    return arena_contains(pointer);
}

// The caller holds the lock of the zone, as for the zones of macOS.
static kern_return_t zone_enumerator(task_t task, void *context, unsigned types, vm_address_t zone, memory_reader_t,
                                     vm_range_recorder_t recorder) {
    if (task && task != mach_task_self()) {
        return KERN_NOT_SUPPORTED;
    }
    heap_enumerate(heap_of((malloc_zone_t *)zone), types, context, recorder);
    return KERN_SUCCESS;
}

static size_t zone_good_size(malloc_zone_t *, size_t size) {
    return heap_good_size(size);
}

static boolean_t zone_check(malloc_zone_t *) {
    return true;
}

static void zone_print(malloc_zone_t *, boolean_t) {}

static void zone_log(malloc_zone_t *, void *) {}

static void zone_force_lock(malloc_zone_t *zone) {
    heap_lock(heap_of(zone));
}

static void zone_force_unlock(malloc_zone_t *zone) {
    heap_unlock(heap_of(zone));
}

static void zone_reinit_lock(malloc_zone_t *zone) {
    heap_restored(heap_of(zone));
}

static boolean_t zone_locked(malloc_zone_t *zone) {
    return heap_locked(heap_of(zone));
}

static void zone_statistics(malloc_zone_t *zone, malloc_statistics_t *statistics) {
    heap_statistics(heap_of(zone), statistics);
}

static malloc_introspection_t introspection = {
    .enumerator = zone_enumerator,
    .good_size = zone_good_size,
    .check = zone_check,
    .print = zone_print,
    .log = zone_log,
    .force_lock = zone_force_lock,
    .force_unlock = zone_force_unlock,
    .statistics = zone_statistics,
    .zone_locked = zone_locked,
    .reinit_lock = zone_reinit_lock,
};

static const malloc_zone_t zone_template = {
    .size = zone_size,
    .malloc = zone_malloc,
    .calloc = zone_calloc,
    .valloc = zone_valloc,
    .free = zone_free,
    .realloc = zone_realloc,
    .destroy = zone_destroy,
    .batch_malloc = zone_batch_malloc,
    .batch_free = zone_batch_free,
    .introspect = &introspection,
    .version = 10,
    .memalign = zone_memalign,
    .free_definite_size = zone_free_sized,
    .claimed_address = zone_claimed_address,
};

// MARK: - Default zone

static malloc_zone_t *default_zone(void) {
    // An allocator can take the only zone away before it registers its own.
    return state()->zone_count ? state()->zones[0] : &state()->main.zone;
}

static malloc_zone_t *zone_of(const void *pointer, size_t *size) {
    unsigned changes;
    do {
        changes = state()->zone_changes;
        unsigned count = state()->zone_count;
        zone_entry *zones = state()->zones;
        for (unsigned index = 0; index < count; ++index) {
            malloc_zone_t *zone = zones[index];
            *size = zone->size(zone, pointer);
            if (*size) {
                return zone;
            }
        }
    } while (changes != state()->zone_changes);
    *size = heap_size(&state()->main.heap, pointer);
    return *size ? &state()->main.zone : nullptr;
}

// Skips the search while the program has no other zone. The heap finds out itself what is not its own.
static malloc_zone_t *owner(void *pointer) {
    size_t size;
    malloc_zone_t *zone = default_zone();
    if (state()->zone_count != 1 || zone != &state()->main.zone) {
        zone = zone_of(pointer, &size);
    }
    if (!zone) {
        invalid_pointer(pointer);
    }
    return zone;
}

static void *allocated(void *pointer) {
    if (!pointer) {
        errno = ENOMEM;
    }
    return pointer;
}

void *guest_malloc(size_t size) {
    malloc_zone_t *zone = default_zone();
    return allocated(zone->malloc(zone, size));
}

void *guest_calloc(size_t count, size_t size) {
    malloc_zone_t *zone = default_zone();
    return allocated(zone->calloc(zone, count, size));
}

void guest_free(void *pointer) {
    if (!arena_contains(pointer)) {
        free(pointer);
        return;
    }
    malloc_zone_t *zone = owner(pointer);
    zone->free(zone, pointer);
}

void *guest_realloc(void *pointer, size_t size) {
    if (!pointer) {
        return guest_malloc(size);
    }
    if (!arena_contains(pointer)) {
        void *copy = guest_malloc(size);
        if (copy) {
            memcpy(copy, pointer, MIN(size, malloc_size(pointer)));
            free(pointer);
        }
        return copy;
    }
    malloc_zone_t *zone = owner(pointer);
    return allocated(zone->realloc(zone, pointer, size));
}

DARWIN_ALLOCATOR_COMMON(guest)

static size_t guest_malloc_size(const void *pointer) {
    size_t size;
    if (!arena_contains(pointer)) {
        return malloc_size(pointer);
    }
    zone_of(pointer, &size);
    return size;
}

static void *zone_allocate_aligned(malloc_zone_t *zone, size_t alignment, size_t size) {
    return zone->version >= 5 && zone->memalign ? zone->memalign(zone, alignment, size) : nullptr;
}

static void *guest_valloc(size_t size) {
    malloc_zone_t *zone = default_zone();
    return allocated(zone->valloc(zone, size));
}

static void *guest_memalign(size_t alignment, size_t size) {
    return allocated(zone_allocate_aligned(default_zone(), MAX(alignment, sizeof(void *)), size));
}

static void *guest_aligned_alloc(size_t alignment, size_t size) {
    if (!alignment || alignment & (alignment - 1)) {
        errno = EINVAL;
        return nullptr;
    }
    return guest_memalign(alignment, size);
}

static int guest_posix_memalign(void **pointer, size_t alignment, size_t size) {
    if (alignment < sizeof(void *) || alignment & (alignment - 1)) {
        return EINVAL;
    }
    int saved = errno;
    void *result = guest_memalign(alignment, size);
    errno = saved;
    if (!result) {
        return ENOMEM;
    }
    *pointer = result;
    return 0;
}

WORKER_SHIM_AS(malloc, guest_malloc)
WORKER_SHIM_AS(malloc_type_malloc, guest_malloc)
WORKER_SHIM_AS(calloc, guest_calloc)
WORKER_SHIM_AS(malloc_type_calloc, guest_calloc)
WORKER_SHIM_AS(realloc, guest_realloc)
WORKER_SHIM_AS(malloc_type_realloc, guest_realloc)
WORKER_SHIM_AS(reallocf, guest_reallocf)
WORKER_SHIM_AS(malloc_type_reallocf, guest_reallocf)
WORKER_SHIM_AS(free, guest_free)
WORKER_SHIM_AS(malloc_type_free, guest_free)
WORKER_SHIM_AS(cfree, guest_free)
WORKER_SHIM_AS(valloc, guest_valloc)
WORKER_SHIM_AS(malloc_type_valloc, guest_valloc)
WORKER_SHIM_AS(aligned_alloc, guest_aligned_alloc)
WORKER_SHIM_AS(malloc_type_aligned_alloc, guest_aligned_alloc)
WORKER_SHIM_AS(posix_memalign, guest_posix_memalign)
WORKER_SHIM_AS(malloc_type_posix_memalign, guest_posix_memalign)
WORKER_SHIM_AS(malloc_size, guest_malloc_size)
WORKER_SHIM_AS(malloc_good_size, heap_good_size)
WORKER_SHIM_AS(strdup, guest_strdup)
WORKER_SHIM_AS(strndup, guest_strndup)
WORKER_SHIM_AS(asprintf, guest_asprintf)
WORKER_SHIM_AS(vasprintf, guest_vasprintf)

// MARK: - C++

// It goes through the same zone because libc++ inlines the matching deallocation into guests.
WORKER_SHIM_AS(_ZdlPv, guest_free)
WORKER_SHIM_AS(_ZdaPv, guest_free)
WORKER_SHIM_AS(_ZdlPvm, guest_free)
WORKER_SHIM_AS(_ZdaPvm, guest_free)
WORKER_SHIM_AS(_ZdlPvRKSt9nothrow_t, guest_free)
WORKER_SHIM_AS(_ZdaPvRKSt9nothrow_t, guest_free)
WORKER_SHIM_AS(_ZdlPvSt11align_val_t, guest_free)
WORKER_SHIM_AS(_ZdaPvSt11align_val_t, guest_free)
WORKER_SHIM_AS(_ZdlPvmSt11align_val_t, guest_free)
WORKER_SHIM_AS(_ZdaPvmSt11align_val_t, guest_free)

// Lets the function of the host throw.
static void *allocated_or_throw(void *result, const char *symbol, size_t size, size_t alignment) {
    if (!result) {
        void *(*fallback)(size_t, size_t) = dlsym(RTLD_DEFAULT, symbol);
        result = fallback(size, alignment);
    }
    return result;
}

static void *cxx_new(size_t size) {
    return allocated_or_throw(guest_malloc(size), "_Znwm", size, 0);
}
WORKER_SHIM_AS(_Znwm, cxx_new)
WORKER_SHIM_AS(_Znam, cxx_new)
WORKER_SHIM_AS(_ZnwmSt19__type_descriptor_t, cxx_new)
WORKER_SHIM_AS(_ZnamSt19__type_descriptor_t, cxx_new)

static void *cxx_new_aligned(size_t size, size_t alignment) {
    return allocated_or_throw(guest_memalign(alignment, size), "_ZnwmSt11align_val_t", size, alignment);
}
WORKER_SHIM_AS(_ZnwmSt11align_val_t, cxx_new_aligned)
WORKER_SHIM_AS(_ZnamSt11align_val_t, cxx_new_aligned)

WORKER_SHIM_AS(_ZnwmRKSt9nothrow_t, guest_malloc)
WORKER_SHIM_AS(_ZnamRKSt9nothrow_t, guest_malloc)

// MARK: - Zone of the host

// Lets the libraries of the host free, resize and measure what the program allocated. It is the only zone that they
// know of the program, for as long as the process lives.

static size_t host_size(malloc_zone_t *, const void *pointer) {
    return arena_contains(pointer) ? guest_malloc_size(pointer) : 0;
}

static void *host_malloc(malloc_zone_t *, size_t size) {
    return guest_malloc(size);
}

static void *host_calloc(malloc_zone_t *, size_t count, size_t size) {
    return guest_calloc(count, size);
}

static void *host_valloc(malloc_zone_t *, size_t size) {
    return guest_valloc(size);
}

static void host_free(malloc_zone_t *, void *pointer) {
    guest_free(pointer);
}

static void host_free_sized(malloc_zone_t *, void *pointer, size_t) {
    guest_free(pointer);
}

static void *host_realloc(malloc_zone_t *, void *pointer, size_t size) {
    return guest_realloc(pointer, size);
}

static void *host_memalign(malloc_zone_t *, size_t alignment, size_t size) {
    return guest_memalign(alignment, size);
}

static void host_destroy(malloc_zone_t *) {}

static void add_statistics(malloc_statistics_t *statistics, const malloc_statistics_t *part) {
    statistics->blocks_in_use += part->blocks_in_use;
    statistics->size_in_use += part->size_in_use;
    statistics->max_size_in_use += part->max_size_in_use;
    statistics->size_allocated += part->size_allocated;
}

static kern_return_t host_enumerator(task_t task, void *context, unsigned types, vm_address_t, memory_reader_t reader,
                                     vm_range_recorder_t recorder) {
    kern_return_t error = zone_enumerator(task, context, types, (vm_address_t)&state()->main.zone, reader, recorder);
    for (heap_zone *created = state()->created; created && !error; created = created->next) {
        error = zone_enumerator(task, context, types, (vm_address_t)&created->zone, reader, recorder);
    }
    return error;
}

static void host_force_lock(malloc_zone_t *) {
    program_lock();
}

static void host_force_unlock(malloc_zone_t *) {
    program_unlock();
}

static void host_reinit_lock(malloc_zone_t *) {
    program_restored();
}

static boolean_t host_locked(malloc_zone_t *) {
    bool locked = heap_locked(&state()->main.heap);
    for (heap_zone *created = state()->created; created && !locked; created = created->next) {
        locked = heap_locked(&created->heap);
    }
    return locked;
}

static void host_measure(malloc_zone_t *, malloc_statistics_t *statistics) {
    heap_statistics(&state()->main.heap, statistics);
    for (heap_zone *created = state()->created; created; created = created->next) {
        malloc_statistics_t part;
        heap_statistics(&created->heap, &part);
        add_statistics(statistics, &part);
    }
}

static malloc_introspection_t host_introspection = {
    .enumerator = host_enumerator,
    .good_size = zone_good_size,
    .check = zone_check,
    .print = zone_print,
    .log = zone_log,
    .force_lock = host_force_lock,
    .force_unlock = host_force_unlock,
    .statistics = host_measure,
    .zone_locked = host_locked,
    .reinit_lock = host_reinit_lock,
};

static malloc_zone_t host_zone = {
    .size = host_size,
    .malloc = host_malloc,
    .calloc = host_calloc,
    .valloc = host_valloc,
    .free = host_free,
    .realloc = host_realloc,
    .destroy = host_destroy,
    .zone_name = "swipterm-guest",
    .batch_malloc = zone_batch_malloc,
    .batch_free = zone_batch_free,
    .introspect = &host_introspection,
    .version = 10,
    .memalign = host_memalign,
    .free_definite_size = host_free_sized,
    .claimed_address = zone_claimed_address,
};

// MARK: - Zone that stands for the default one

static size_t current_size(malloc_zone_t *, const void *pointer) {
    malloc_zone_t *zone = default_zone();
    return zone->size(zone, pointer);
}

static kern_return_t current_enumerator(task_t task, void *context, unsigned types, vm_address_t,
                                        memory_reader_t reader, vm_range_recorder_t recorder) {
    malloc_zone_t *zone = default_zone();
    return zone->introspect->enumerator(task, context, types, (vm_address_t)zone, reader, recorder);
}

static size_t current_good_size(malloc_zone_t *, size_t size) {
    malloc_zone_t *zone = default_zone();
    return zone->introspect->good_size(zone, size);
}

static boolean_t current_check(malloc_zone_t *) {
    malloc_zone_t *zone = default_zone();
    return zone->introspect->check(zone);
}

static void current_print(malloc_zone_t *, boolean_t verbose) {
    malloc_zone_t *zone = default_zone();
    zone->introspect->print(zone, verbose);
}

static void current_log(malloc_zone_t *, void *address) {
    malloc_zone_t *zone = default_zone();
    zone->introspect->log(zone, address);
}

static void current_force_lock(malloc_zone_t *) {
    malloc_zone_t *zone = default_zone();
    zone->introspect->force_lock(zone);
}

static void current_force_unlock(malloc_zone_t *) {
    malloc_zone_t *zone = default_zone();
    zone->introspect->force_unlock(zone);
}

static void current_statistics(malloc_zone_t *, malloc_statistics_t *statistics) {
    malloc_zone_t *zone = default_zone();
    zone->introspect->statistics(zone, statistics);
}

static boolean_t current_locked(malloc_zone_t *) {
    malloc_zone_t *zone = default_zone();
    return zone->version >= 5 && zone->introspect->zone_locked && zone->introspect->zone_locked(zone);
}

static void zone_reinitialize(malloc_zone_t *zone) {
    if (zone->version >= 9 && zone->introspect->reinit_lock) {
        zone->introspect->reinit_lock(zone);
    } else {
        zone->introspect->force_unlock(zone);
    }
}

static void current_reinit_lock(malloc_zone_t *) {
    zone_reinitialize(default_zone());
}

static malloc_introspection_t current_introspection = {
    .enumerator = current_enumerator,
    .good_size = current_good_size,
    .check = current_check,
    .print = current_print,
    .log = current_log,
    .force_lock = current_force_lock,
    .force_unlock = current_force_unlock,
    .statistics = current_statistics,
    .zone_locked = current_locked,
    .reinit_lock = current_reinit_lock,
};

// MARK: - Program

static void initialize_zone(heap_zone *zone, const char *name) {
    zone->zone = zone_template;
    zone->zone.zone_name = name;
    zone->heap.space = &state()->program_space;
    zone->used = true;
}

void allocation_reset(void) {
    // Allocators that replace the default zone only do so when they know its name.
    static const char name[] = "DefaultMallocZone";

    allocation_state *allocation = state();
    memset(allocation, 0, sizeof(*allocation));
    allocation->runtime_space.pages = &heap_runtime_pages;
    allocation->runtime.space = &allocation->runtime_space;
    allocation->program_space.pages = &heap_arena_pages;
    initialize_zone(&allocation->main, name);
    allocation->current = host_zone;
    allocation->current.zone_name = name;
    allocation->current.size = current_size;
    allocation->current.introspect = &current_introspection;
    allocation->initial_zones[0] = &allocation->main.zone;
    allocation->zones = allocation->initial_zones;
    allocation->zone_capacity = ZONES_INITIAL;
    allocation->zone_count = 1;
}

void allocation_init(void) {
    allocation_reset();
    malloc_zone_register(&host_zone);
}

// MARK: - Zones of the program

static unsigned zone_index(const malloc_zone_t *zone) {
    unsigned index = 0;
    while (index < state()->zone_count && state()->zones[index] != zone) {
        ++index;
    }
    return index;
}

// The caller holds the lock.
static bool add_zone(malloc_zone_t *zone) {
    allocation_state *allocation = state();
    unsigned count = allocation->zone_count;
    zone_entry *zones = allocation->zones;
    size_t capacity = allocation->zone_capacity;
    if (count == capacity) {
        capacity *= 2;
        // Other threads and the program can still read the previous ones.
        zones = runtime_malloc(capacity * sizeof(*zones));
        if (!zones) {
            return false;
        }
        for (unsigned index = 0; index < count; ++index) {
            atomic_init(&zones[index], allocation->zones[index]);
        }
    }
    os_unfair_lock_lock(&allocation->change_lock);
    zones[count] = zone;
    allocation->zones = zones;
    allocation->zone_capacity = capacity;
    allocation->zone_count = count + 1;
    ++allocation->zone_changes;
    os_unfair_lock_unlock(&allocation->change_lock);
    return true;
}

static void shim_malloc_zone_register(malloc_zone_t *zone) {
    os_unfair_lock_lock(&state()->lock);
    if (zone != &state()->current && zone_index(zone) == state()->zone_count) {
        add_zone(zone);
    }
    os_unfair_lock_unlock(&state()->lock);
}
WORKER_SHIM(malloc_zone_register)

static void shim_malloc_zone_unregister(malloc_zone_t *zone) {
    allocation_state *allocation = state();
    os_unfair_lock_lock(&allocation->lock);
    unsigned index = zone_index(zone), last = allocation->zone_count - 1;
    if (index <= last && allocation->zone_count) {
        os_unfair_lock_lock(&allocation->change_lock);
        // Allocators rely on this order to become the default zone.
        allocation->zones[index] = allocation->zones[last];
        allocation->zone_count = last;
        ++allocation->zone_changes;
        os_unfair_lock_unlock(&allocation->change_lock);
    }
    os_unfair_lock_unlock(&allocation->lock);
}
WORKER_SHIM(malloc_zone_unregister)

static kern_return_t shim_malloc_get_all_zones(task_t task, memory_reader_t reader, vm_address_t **addresses,
                                               unsigned *count) {
    if (task && task != mach_task_self()) {
        return malloc_get_all_zones(task, reader, addresses, count);
    }
    *addresses = (vm_address_t *)state()->zones;
    *count = state()->zone_count;
    return KERN_SUCCESS;
}
WORKER_SHIM(malloc_get_all_zones)

static malloc_zone_t *shim_malloc_default_zone(void) {
    return &state()->current;
}
WORKER_SHIM(malloc_default_zone)

// Allocators register it again behind their own, which the zone that stands for the default one could not be.
static malloc_zone_t *shim_malloc_default_purgeable_zone(void) {
    return &state()->main.zone;
}
WORKER_SHIM(malloc_default_purgeable_zone)

static heap_zone *unused_zone(void) {
    heap_zone *zone = state()->created;
    while (zone && zone->used) {
        zone = zone->next;
    }
    if (zone) {
        initialize_zone(zone, nullptr);
        return zone;
    }
    zone = runtime_calloc(1, sizeof(*zone));
    if (zone) {
        initialize_zone(zone, nullptr);
        zone->next = state()->created;
        os_unfair_lock_lock(&state()->change_lock);
        state()->created = zone;
        os_unfair_lock_unlock(&state()->change_lock);
    }
    return zone;
}

static malloc_zone_t *shim_malloc_create_zone(vm_size_t, unsigned) {
    os_unfair_lock_lock(&state()->lock);
    heap_zone *created = unused_zone();
    if (created && !add_zone(&created->zone)) {
        created->used = false;
        created = nullptr;
    }
    os_unfair_lock_unlock(&state()->lock);
    return created ? &created->zone : nullptr;
}
WORKER_SHIM(malloc_create_zone)

static void shim_malloc_set_zone_name(malloc_zone_t *zone, const char *name) {
    if (zone && !arena_contains(zone)) {
        malloc_set_zone_name(zone, name);
        return;
    }
    zone = zone ?: &state()->current;
    char *previous = (char *)zone->zone_name;
    zone->zone_name = name ? runtime_strdup(name) : nullptr;
    // The first name is a constant.
    if (heap_size(&state()->runtime, previous)) {
        runtime_free(previous);
    }
}
WORKER_SHIM(malloc_set_zone_name)

static void shim_malloc_destroy_zone(malloc_zone_t *zone) {
    if (!arena_contains(zone)) {
        malloc_destroy_zone(zone);
        return;
    }
    shim_malloc_set_zone_name(zone, nullptr);
    shim_malloc_zone_unregister(zone);
    zone->destroy(zone);
}
WORKER_SHIM(malloc_destroy_zone)

static malloc_zone_t *shim_malloc_zone_from_ptr(const void *pointer) {
    if (!arena_contains(pointer)) {
        return malloc_zone_from_ptr(pointer);
    }
    size_t size;
    malloc_zone_t *zone = zone_of(pointer, &size);
    return zone == &state()->main.zone && zone == default_zone() ? &state()->current : zone;
}
WORKER_SHIM(malloc_zone_from_ptr)

static void *shim_malloc_zone_malloc(malloc_zone_t *zone, size_t size) {
    zone = zone ?: &state()->current;
    return arena_contains(zone) ? zone->malloc(zone, size) : malloc_zone_malloc(zone, size);
}
WORKER_SHIM(malloc_zone_malloc)
WORKER_SHIM_AS(malloc_type_zone_malloc, shim_malloc_zone_malloc)

static void *shim_malloc_zone_calloc(malloc_zone_t *zone, size_t count, size_t size) {
    zone = zone ?: &state()->current;
    return arena_contains(zone) ? zone->calloc(zone, count, size) : malloc_zone_calloc(zone, count, size);
}
WORKER_SHIM(malloc_zone_calloc)
WORKER_SHIM_AS(malloc_type_zone_calloc, shim_malloc_zone_calloc)

static void *shim_malloc_zone_valloc(malloc_zone_t *zone, size_t size) {
    zone = zone ?: &state()->current;
    return arena_contains(zone) ? zone->valloc(zone, size) : malloc_zone_valloc(zone, size);
}
WORKER_SHIM(malloc_zone_valloc)
WORKER_SHIM_AS(malloc_type_zone_valloc, shim_malloc_zone_valloc)

static void *shim_malloc_zone_memalign(malloc_zone_t *zone, size_t alignment, size_t size) {
    zone = zone ?: &state()->current;
    if (!arena_contains(zone)) {
        return malloc_zone_memalign(zone, alignment, size);
    }
    bool valid = alignment >= sizeof(void *) && !(alignment & (alignment - 1));
    return valid ? zone_allocate_aligned(zone, alignment, size) : nullptr;
}
WORKER_SHIM(malloc_zone_memalign)
WORKER_SHIM_AS(malloc_type_zone_memalign, shim_malloc_zone_memalign)

// Memory of the host lies in none of the zones of the program, which gets it from the functions of the host.

static void *shim_malloc_zone_realloc(malloc_zone_t *zone, void *pointer, size_t size) {
    zone = zone ?: &state()->current;
    if (pointer && !arena_contains(pointer)) {
        return arena_contains(zone) ? guest_realloc(pointer, size) : malloc_zone_realloc(zone, pointer, size);
    }
    return arena_contains(zone) ? zone->realloc(zone, pointer, size) : guest_realloc(pointer, size);
}
WORKER_SHIM(malloc_zone_realloc)
WORKER_SHIM_AS(malloc_type_zone_realloc, shim_malloc_zone_realloc)

static void shim_malloc_zone_free(malloc_zone_t *zone, void *pointer) {
    if (zone && arena_contains(zone) && arena_contains(pointer)) {
        zone->free(zone, pointer);
    } else {
        guest_free(pointer);
    }
}
WORKER_SHIM(malloc_zone_free)
WORKER_SHIM_AS(malloc_type_zone_free, shim_malloc_zone_free)

// MARK: - All zones of the program

static boolean_t shim_malloc_zone_check(malloc_zone_t *zone) {
    if (zone) {
        return malloc_zone_check(zone);
    }
    for (unsigned index = 0; index < state()->zone_count; ++index) {
        zone = state()->zones[index];
        if (!zone->introspect->check(zone)) {
            return false;
        }
    }
    return true;
}
WORKER_SHIM(malloc_zone_check)

static void shim_malloc_zone_print(malloc_zone_t *zone, boolean_t verbose) {
    if (zone) {
        malloc_zone_print(zone, verbose);
        return;
    }
    for (unsigned index = 0; index < state()->zone_count; ++index) {
        zone = state()->zones[index];
        zone->introspect->print(zone, verbose);
    }
}
WORKER_SHIM(malloc_zone_print)

static void shim_malloc_zone_statistics(malloc_zone_t *zone, malloc_statistics_t *statistics) {
    if (zone) {
        malloc_zone_statistics(zone, statistics);
        return;
    }
    *statistics = (malloc_statistics_t){};
    for (unsigned index = 0; index < state()->zone_count; ++index) {
        malloc_statistics_t part = {};
        zone = state()->zones[index];
        zone->introspect->statistics(zone, &part);
        add_statistics(statistics, &part);
    }
}
WORKER_SHIM(malloc_zone_statistics)

static struct mstats shim_mstats(void) {
    malloc_statistics_t statistics;
    shim_malloc_zone_statistics(nullptr, &statistics);
    return (struct mstats){
        .bytes_total = statistics.size_allocated,
        .chunks_used = statistics.blocks_in_use,
        .bytes_used = statistics.size_in_use,
        .bytes_free = statistics.size_allocated - statistics.size_in_use,
    };
}
WORKER_SHIM(mstats)

static size_t shim_malloc_zone_pressure_relief(malloc_zone_t *zone, size_t goal) {
    if (zone) {
        return malloc_zone_pressure_relief(zone, goal);
    }
    size_t relieved = 0;
    for (unsigned index = 0; index < state()->zone_count; ++index) {
        zone = state()->zones[index];
        if (zone->version >= 8 && zone->pressure_relief) {
            relieved += zone->pressure_relief(zone, goal);
        }
    }
    return relieved;
}
WORKER_SHIM(malloc_zone_pressure_relief)

// MARK: - Forks

// Nothing uses the heaps here while the memory is copied.
static bool locks_itself(const malloc_zone_t *zone) {
    return zone->introspect && zone->introspect != &introspection;
}

void allocation_fork_prepare(void) {
    os_unfair_lock_lock(&state()->lock);
    for (unsigned index = 0; index < state()->zone_count; ++index) {
        malloc_zone_t *zone = state()->zones[index];
        if (locks_itself(zone)) {
            zone->introspect->force_lock(zone);
        }
    }
}

void allocation_fork_parent(void) {
    for (unsigned index = 0; index < state()->zone_count; ++index) {
        malloc_zone_t *zone = state()->zones[index];
        if (locks_itself(zone)) {
            zone->introspect->force_unlock(zone);
        }
    }
    os_unfair_lock_unlock(&state()->lock);
}

void allocation_fork_child(void) {
    for (unsigned index = 0; index < state()->zone_count; ++index) {
        malloc_zone_t *zone = state()->zones[index];
        if (locks_itself(zone)) {
            zone_reinitialize(zone);
        }
    }
}
