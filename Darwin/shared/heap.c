#include "shared/heap.h"

#include "shared/gate.h"
#include "shared/lock.h"
#include "shared/mach_vm_compat.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <unistd.h>

enum : size_t {
    SPANS = HEAP_CHUNK_SIZE / HEAP_SPAN_SIZE,
    LARGE_MAX = HEAP_CHUNK_SIZE / 2,
};

typedef enum : uint8_t {
    SPAN_FREE,
    SPAN_SMALL,
    SPAN_LARGE,
    SPAN_BODY,
} span_kind;

struct heap_span {
    // Changes with the locks of both the heap and the space held.
    heap *owner;
    span_kind kind;
    uint8_t class;
    uint8_t shard;
    bool listed;
    uint32_t used;
    // Objects from this index on were never handed out.
    uint32_t fresh;
    // The spans of a large allocation.
    uint32_t length;
    void *freed;
    heap_span *next;
    heap_span *previous;
};

struct heap_chunk {
    heap_chunk *next;
    // Spans from this index on are still zero.
    uint32_t fresh;
    uint64_t used[SPANS / 64];
    heap_span spans[SPANS];
};

enum : size_t { HEADER_SPANS = (sizeof(heap_chunk) + HEAP_SPAN_SIZE - 1) / HEAP_SPAN_SIZE };

// MARK: - Pages

static void *kernel_map(size_t size, size_t alignment) {
    mach_vm_address_t address = 0;
    kern_return_t result = mach_vm_map(mach_task_self(), &address, size, alignment - 1, VM_FLAGS_ANYWHERE,
                                       MACH_PORT_NULL, 0, false, VM_PROT_DEFAULT, VM_PROT_ALL, VM_INHERIT_COPY);
    return result == KERN_SUCCESS ? (void *)address : nullptr;
}

static void kernel_unmap(void *address, size_t size) {
    mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)address, size);
}

const heap_pages heap_kernel_pages = {.map = kernel_map, .unmap = kernel_unmap};

// MARK: - Spans

static size_t class_size(unsigned class) {
    if (class < 8) {
        return (class + 1) * HEAP_ALIGNMENT;
    }
    unsigned group = (class - 8) / 4;
    return ((size_t)128 << group) + ((class - 8) % 4 + 1) * ((size_t)32 << group);
}

static unsigned size_class(size_t size) {
    if (size <= 128) {
        return size ? (unsigned)((size - 1) / HEAP_ALIGNMENT) : 0;
    }
    unsigned group = 63 - (unsigned)__builtin_clzll(size - 1) - 7;
    return 8 + group * 4 + (unsigned)((size - 1 - ((size_t)128 << group)) >> (5 + group));
}

static heap_chunk *chunk_around(const void *address) {
    return (heap_chunk *)((uintptr_t)address & ~(HEAP_CHUNK_SIZE - 1));
}

static size_t chunk_slot(const heap_space *space, const heap_chunk *chunk) {
    size_t slot = (uintptr_t)chunk / HEAP_CHUNK_SIZE % HEAP_CHUNKS;
    for (size_t index = 0; index < HEAP_CHUNKS; ++index) {
        const heap_chunk *found = atomic_load_explicit(&space->chunks[slot], memory_order_acquire);
        if (!found || found == chunk) {
            break;
        }
        slot = (slot + 1) % HEAP_CHUNKS;
    }
    return slot;
}

static heap_chunk *chunk_of(const heap_space *space, const void *pointer) {
    heap_chunk *chunk = chunk_around(pointer);
    return chunk && atomic_load_explicit(&space->chunks[chunk_slot(space, chunk)], memory_order_acquire) == chunk
               ? chunk
               : nullptr;
}

static heap_span *span_of(heap_chunk *chunk, const void *pointer) {
    return &chunk->spans[((uintptr_t)pointer - (uintptr_t)chunk) / HEAP_SPAN_SIZE];
}

static uint8_t *span_data(const heap_span *span) {
    heap_chunk *chunk = chunk_around(span);
    return (uint8_t *)chunk + (size_t)(span - chunk->spans) * HEAP_SPAN_SIZE;
}

static bool span_used(const heap_chunk *chunk, size_t index) {
    return chunk->used[index / 64] >> (index % 64) & 1;
}

static void mark_spans(heap_chunk *chunk, size_t first, size_t count, bool used) {
    for (size_t index = first; index < first + count; ++index) {
        uint64_t bit = 1ull << (index % 64);
        chunk->used[index / 64] = used ? chunk->used[index / 64] | bit : chunk->used[index / 64] & ~bit;
    }
}

static size_t find_spans(const heap_chunk *chunk, size_t count) {
    size_t run = 0;
    for (size_t index = HEADER_SPANS; index < SPANS; ++index) {
        if (index % 64 == 0 && chunk->used[index / 64] == UINT64_MAX) {
            run = 0;
            index += 63;
            continue;
        }
        run = span_used(chunk, index) ? 0 : run + 1;
        if (run == count) {
            return index + 1 - count;
        }
    }
    return 0;
}

static heap_chunk *add_chunk(heap_space *space) {
    heap_chunk *chunk =
        space->chunk_count < HEAP_CHUNKS ? space->pages->map(HEAP_CHUNK_SIZE, HEAP_CHUNK_SIZE) : nullptr;
    if (!chunk) {
        return nullptr;
    }
    chunk->fresh = HEADER_SPANS;
    mark_spans(chunk, 0, HEADER_SPANS, true);
    atomic_store_explicit(&space->chunks[chunk_slot(space, chunk)], chunk, memory_order_release);
    ++space->chunk_count;
    if (space->last) {
        space->last->next = chunk;
    } else {
        space->first = chunk;
    }
    space->last = chunk;
    return chunk;
}

static heap_span *take_hot_span(heap_space *space) {
    while (space->hot_count > 0) {
        heap_span *span = space->hot_spans[--space->hot_count];
        heap_chunk *chunk = chunk_around(span);
        size_t index = (size_t)(span - chunk->spans);
        if (!span_used(chunk, index)) {
            mark_spans(chunk, index, 1, true);
            return span;
        }
    }
    return nullptr;
}

static heap_span *take_cold_spans(heap_space *space, size_t count, bool *zeroed) {
    heap_chunk *chunk = nullptr;
    size_t first = 0;
    for (heap_chunk *next = space->first; next && !first; next = next->next) {
        chunk = next;
        first = find_spans(chunk, count);
    }
    if (!first && (chunk = add_chunk(space))) {
        first = HEADER_SPANS;
    }
    if (!first) {
        return nullptr;
    }
    *zeroed = first >= chunk->fresh;
    chunk->fresh = MAX(chunk->fresh, (uint32_t)(first + count));
    mark_spans(chunk, first, count, true);
    return &chunk->spans[first];
}

// `description` is for the first one.
static heap_span *take_spans(heap *heap, heap_span description, size_t count, bool *zeroed) {
    heap_space *space = heap->space;
    *zeroed = false;
    os_unfair_lock_lock(&heap->lock);
    os_unfair_lock_lock(&space->lock);
    heap_span *span = count == 1 ? take_hot_span(space) : nullptr;
    span = span ?: take_cold_spans(space, count, zeroed);
    if (span) {
        *span = description;
        span->owner = heap;
        for (size_t index = 1; index < count; ++index) {
            span[index].kind = SPAN_BODY;
            span[index].owner = heap;
        }
    }
    os_unfair_lock_unlock(&space->lock);
    os_unfair_lock_unlock(&heap->lock);
    return span;
}

// The caller holds the lock of the space and made the contents discardable.
static void release_spans(heap_chunk *chunk, heap_span *span, size_t count) {
    for (size_t index = 0; index < count; ++index) {
        span[index].kind = SPAN_FREE;
        span[index].owner = nullptr;
    }
    mark_spans(chunk, (size_t)(span - chunk->spans), count, false);
}

static void cache_hot_span(heap_space *space, heap_span *span) {
    size_t kept = 0;
    for (size_t index = 0; index < space->hot_count; ++index) {
        heap_span *entry = space->hot_spans[index];
        heap_chunk *chunk = chunk_around(entry);
        if (entry != span && !span_used(chunk, (size_t)(entry - chunk->spans))) {
            space->hot_spans[kept++] = entry;
        }
    }
    space->hot_count = kept;
    if (space->hot_count == HEAP_HOT_SPANS) {
        madvise(span_data(space->hot_spans[0]), HEAP_SPAN_SIZE, MADV_FREE);
        memmove(&space->hot_spans[0], &space->hot_spans[1], (HEAP_HOT_SPANS - 1) * sizeof(*space->hot_spans));
        --space->hot_count;
    }
    space->hot_spans[space->hot_count++] = span;
}

static void return_spans(heap *heap, heap_chunk *chunk, heap_span *span, size_t count) {
    if (count > 1) {
        madvise(span_data(span), count * HEAP_SPAN_SIZE, MADV_FREE);
    }
    os_unfair_lock_lock(&heap->lock);
    os_unfair_lock_lock(&heap->space->lock);
    release_spans(chunk, span, count);
    if (count == 1) {
        cache_hot_span(heap->space, span);
    }
    os_unfair_lock_unlock(&heap->space->lock);
    os_unfair_lock_unlock(&heap->lock);
}

static void list_span(heap_shard *shard, heap_span *span) {
    heap_span **head = &shard->partial[span->class];
    span->previous = nullptr;
    span->next = *head;
    if (span->next) {
        span->next->previous = span;
    }
    *head = span;
    span->listed = true;
}

static void unlist_span(heap_shard *shard, heap_span *span) {
    if (span->previous) {
        span->previous->next = span->next;
    } else {
        shard->partial[span->class] = span->next;
    }
    if (span->next) {
        span->next->previous = span->previous;
    }
    span->listed = false;
}

static void *allocate_small(heap *heap, unsigned class, bool *zeroed) {
    // Spreads the threads by the high bits of a product with the golden ratio.
    size_t index = (darwin_thread_storage() * 0x9E3779B97F4A7C15ull >> 32) % HEAP_SHARDS;
    heap_shard *shard = &heap->shards[index];
    size_t size = class_size(class);
    os_unfair_lock_lock(&shard->lock);
    heap_span *span = shard->partial[class];
    if (!span) {
        bool clean;
        span = take_spans(heap, (heap_span){.kind = SPAN_SMALL, .class = (uint8_t)class, .shard = (uint8_t)index}, 1,
                          &clean);
        if (!span) {
            os_unfair_lock_unlock(&shard->lock);
            return nullptr;
        }
        span->length = clean;
        list_span(shard, span);
    }
    void *result = span->freed;
    if (result) {
        memcpy(&span->freed, result, sizeof(span->freed));
        *zeroed = false;
    } else {
        result = span_data(span) + span->fresh++ * size;
        *zeroed = span->length;
    }
    ++span->used;
    if (!span->freed && (span->fresh + 1) * size > HEAP_SPAN_SIZE) {
        unlist_span(shard, span);
    }
    os_unfair_lock_unlock(&shard->lock);
    return result;
}

static void *allocate_mapping(heap *heap, size_t size, size_t alignment) {
    heap_mapping *mapping = heap_malloc(heap, sizeof(*mapping));
    if (!mapping) {
        return nullptr;
    }
    size = DARWIN_PAGE_ROUND(size);
    void *address = heap->space->pages->map(size, MAX(alignment, DARWIN_PAGE_SIZE));
    if (!address) {
        heap_free(heap, mapping);
        return nullptr;
    }
    *mapping = (heap_mapping){.address = address, .size = size};
    os_unfair_lock_lock(&heap->lock);
    mapping->next = heap->mappings;
    heap->mappings = mapping;
    ++heap->mapping_count;
    heap->mapped += size;
    os_unfair_lock_unlock(&heap->lock);
    return address;
}

static heap_mapping **find_mapping(heap *heap, const void *pointer) {
    heap_mapping **link = &heap->mappings;
    while (*link && (*link)->address != pointer) {
        link = &(*link)->next;
    }
    return link;
}

static void *allocate(heap *heap, size_t size, size_t alignment, bool zero) {
    void *result = nullptr;
    bool zeroed = true;
    if (size > PTRDIFF_MAX) {
        errno = ENOMEM;
        return nullptr;
    }
    if (size <= HEAP_SMALL_MAX && alignment <= HEAP_SMALL_MAX) {
        unsigned class = size_class(alignment > HEAP_ALIGNMENT ? (size + alignment - 1) & -alignment : size);
        while (class < HEAP_CLASSES && class_size(class) % alignment) {
            ++class;
        }
        if (class < HEAP_CLASSES) {
            result = allocate_small(heap, class, &zeroed);
            goto done;
        }
    }
    if (size <= LARGE_MAX && alignment <= HEAP_SPAN_SIZE) {
        size_t count = MAX((size + HEAP_SPAN_SIZE - 1) / HEAP_SPAN_SIZE, 1);
        heap_span *span = take_spans(heap, (heap_span){.kind = SPAN_LARGE, .length = (uint32_t)count}, count, &zeroed);
        result = span ? span_data(span) : nullptr;
    } else {
        result = allocate_mapping(heap, size, alignment);
    }
done:
    if (!result) {
        errno = ENOMEM;
    } else if (zero && !zeroed) {
        memset(result, 0, size);
    }
    return result;
}

void *heap_malloc(heap *heap, size_t size) {
    return allocate(heap, size, HEAP_ALIGNMENT, false);
}
DARWIN_ENTRY(heap_malloc)

void *heap_calloc(heap *heap, size_t count, size_t size) {
    size_t total;
    if (__builtin_mul_overflow(count, size, &total)) {
        errno = ENOMEM;
        return nullptr;
    }
    return allocate(heap, total, HEAP_ALIGNMENT, true);
}
DARWIN_ENTRY(heap_calloc)

void *heap_memalign(heap *heap, size_t alignment, size_t size) {
    return allocate(heap, size, MAX(alignment, HEAP_ALIGNMENT), false);
}
DARWIN_ENTRY(heap_memalign)

static bool small_valid(const heap_span *span, const void *pointer) {
    static const uint32_t odd_inv[4] = {1u, 0xAAAAAAABu, 0xCCCCCCCDu, 0xB6DB6DB7u};
    uint32_t size = (uint32_t)class_size(span->class);
    unsigned shift = (unsigned)__builtin_ctz(size);
    uint32_t offset = (uint32_t)((uintptr_t)pointer & (HEAP_SPAN_SIZE - 1));
    if (offset & ((1u << shift) - 1)) {
        return false;
    }
    uint32_t inv = odd_inv[(size >> (shift + 1)) & 3u];
    return (uint32_t)((offset >> shift) * inv) < span->fresh;
}

size_t heap_size(heap *heap, const void *pointer) {
    heap_chunk *chunk = chunk_of(heap->space, pointer);
    if (!chunk) {
        os_unfair_lock_lock(&heap->lock);
        heap_mapping *mapping = *find_mapping(heap, pointer);
        size_t size = mapping ? mapping->size : 0;
        os_unfair_lock_unlock(&heap->lock);
        return size;
    }
    const heap_span *span = span_of(chunk, pointer);
    if (span->owner != heap) {
        return 0;
    }
    if (span->kind == SPAN_LARGE) {
        return ((uintptr_t)pointer & (HEAP_SPAN_SIZE - 1)) ? 0 : span->length * HEAP_SPAN_SIZE;
    }
    return span->kind == SPAN_SMALL && small_valid(span, pointer) ? class_size(span->class) : 0;
}
DARWIN_ENTRY(heap_size)

static void free_small(heap *heap, heap_span *span, void *pointer) {
    heap_shard *shard = &heap->shards[span->shard];
    os_unfair_lock_lock(&shard->lock);
    memcpy(pointer, &span->freed, sizeof(span->freed));
    span->freed = pointer;
    if (!span->listed) {
        list_span(shard, span);
    }
    bool unused = !--span->used && (span->next || span->previous);
    if (unused) {
        unlist_span(shard, span);
    }
    os_unfair_lock_unlock(&shard->lock);
    if (unused) {
        return_spans(heap, chunk_around(span), span, 1);
    }
}

bool heap_free(heap *heap, void *pointer) {
    if (!pointer) {
        return true;
    }
    heap_chunk *chunk = chunk_of(heap->space, pointer);
    if (chunk) {
        heap_span *span = span_of(chunk, pointer);
        if (span->owner != heap) {
            return false;
        }
        if (span->kind == SPAN_SMALL) {
            if (!small_valid(span, pointer)) {
                return false;
            }
            free_small(heap, span, pointer);
            return true;
        }
        if (span->kind != SPAN_LARGE || ((uintptr_t)pointer & (HEAP_SPAN_SIZE - 1))) {
            return false;
        }
        return_spans(heap, chunk, span, span->length);
        return true;
    }
    os_unfair_lock_lock(&heap->lock);
    heap_mapping **link = find_mapping(heap, pointer), *mapping = *link;
    if (mapping) {
        *link = mapping->next;
        --heap->mapping_count;
        heap->mapped -= mapping->size;
    }
    os_unfair_lock_unlock(&heap->lock);
    if (!mapping) {
        return false;
    }
    heap->space->pages->unmap(mapping->address, mapping->size);
    heap_free(heap, mapping);
    return true;
}
DARWIN_ENTRY(heap_free)

static bool resize_large(heap *heap, heap_chunk *chunk, heap_span *span, size_t count) {
    size_t first = (size_t)(span - chunk->spans);
    if (first + count > SPANS) {
        return false;
    }
    if (count < span->length) {
        size_t surplus = span->length - count;
        os_unfair_lock_lock(&heap->lock);
        span->length = (uint32_t)count;
        os_unfair_lock_unlock(&heap->lock);
        return_spans(heap, chunk, span + count, surplus);
        return true;
    }
    os_unfair_lock_lock(&heap->lock);
    os_unfair_lock_lock(&heap->space->lock);
    bool available = true;
    for (size_t index = first + span->length; index < first + count; ++index) {
        available &= !span_used(chunk, index);
    }
    if (available) {
        for (size_t index = span->length; index < count; ++index) {
            span[index].kind = SPAN_BODY;
            span[index].owner = heap;
        }
        mark_spans(chunk, first + span->length, count - span->length, true);
        chunk->fresh = MAX(chunk->fresh, (uint32_t)(first + count));
        span->length = (uint32_t)count;
    }
    os_unfair_lock_unlock(&heap->space->lock);
    os_unfair_lock_unlock(&heap->lock);
    return available;
}

void *heap_realloc(heap *heap, void *pointer, size_t size) {
    if (!pointer) {
        return heap_malloc(heap, size);
    }
    size_t previous = heap_size(heap, pointer);
    if (!previous) {
        return nullptr;
    }
    if (size <= previous && (previous <= 64 || size > previous / 2)) {
        return pointer;
    }
    heap_chunk *chunk = chunk_of(heap->space, pointer);
    if (chunk && size > HEAP_SMALL_MAX && size <= LARGE_MAX) {
        heap_span *span = span_of(chunk, pointer);
        if (span->kind == SPAN_LARGE && resize_large(heap, chunk, span, (size + HEAP_SPAN_SIZE - 1) / HEAP_SPAN_SIZE)) {
            return pointer;
        }
    }
    // Growing by half at least keeps repeated growth linear.
    void *copy =
        size > previous && size > HEAP_SMALL_MAX ? heap_malloc(heap, MAX(size, previous + previous / 2)) : nullptr;
    copy = copy ?: heap_malloc(heap, size);
    if (copy) {
        memcpy(copy, pointer, MIN(size, previous));
        heap_free(heap, pointer);
    }
    return copy;
}
DARWIN_ENTRY(heap_realloc)

size_t heap_good_size(size_t size) {
    return size <= HEAP_SMALL_MAX ? class_size(size_class(size)) : (size + HEAP_SPAN_SIZE - 1) & -HEAP_SPAN_SIZE;
}
DARWIN_ENTRY(heap_good_size)

void heap_clear(heap *heap) {
    heap_space *space = heap->space;
    os_unfair_lock_lock(&heap->lock);
    const heap_mapping *mapping = heap->mappings;
    heap->mappings = nullptr;
    heap->mapping_count = 0;
    heap->mapped = 0;
    os_unfair_lock_unlock(&heap->lock);
    // Their records lie in the spans.
    for (; mapping; mapping = mapping->next) {
        space->pages->unmap(mapping->address, mapping->size);
    }
    for (size_t index = 0; index < HEAP_SHARDS; ++index) {
        memset(heap->shards[index].partial, 0, sizeof(heap->shards[index].partial));
    }
    os_unfair_lock_lock(&heap->lock);
    os_unfair_lock_lock(&space->lock);
    for (heap_chunk *chunk = space->first; chunk; chunk = chunk->next) {
        size_t count;
        for (size_t index = HEADER_SPANS; index < chunk->fresh; index += count) {
            count = 1;
            heap_span *span = &chunk->spans[index];
            if (span->owner == heap) {
                while (index + count < chunk->fresh && span[count].owner == heap) {
                    ++count;
                }
                madvise(span_data(span), count * HEAP_SPAN_SIZE, MADV_FREE);
                release_spans(chunk, span, count);
            }
        }
    }
    os_unfair_lock_unlock(&space->lock);
    os_unfair_lock_unlock(&heap->lock);
}
DARWIN_ENTRY(heap_clear)

// MARK: - Locks

void heap_lock(heap *heap) {
    for (size_t index = 0; index < HEAP_SHARDS; ++index) {
        os_unfair_lock_lock(&heap->shards[index].lock);
    }
    os_unfair_lock_lock(&heap->lock);
}
DARWIN_ENTRY(heap_lock)

void heap_unlock(heap *heap) {
    os_unfair_lock_unlock(&heap->lock);
    for (size_t index = 0; index < HEAP_SHARDS; ++index) {
        os_unfair_lock_unlock(&heap->shards[index].lock);
    }
}
DARWIN_ENTRY(heap_unlock)

bool heap_locked(heap *heap) {
    if (!os_unfair_lock_trylock(&heap->lock)) {
        return true;
    }
    os_unfair_lock_unlock(&heap->lock);
    for (size_t index = 0; index < HEAP_SHARDS; ++index) {
        if (!os_unfair_lock_trylock(&heap->shards[index].lock)) {
            return true;
        }
        os_unfair_lock_unlock(&heap->shards[index].lock);
    }
    return false;
}
DARWIN_ENTRY(heap_locked)

void heap_space_lock(heap_space *space) {
    os_unfair_lock_lock(&space->lock);
}
DARWIN_ENTRY(heap_space_lock)

void heap_space_unlock(heap_space *space) {
    os_unfair_lock_unlock(&space->lock);
}
DARWIN_ENTRY(heap_space_unlock)

void heap_space_restored(heap_space *space) {
    space->lock = OS_UNFAIR_LOCK_INIT;
}
DARWIN_ENTRY(heap_space_restored)

void heap_restored(heap *heap) {
    heap->lock = OS_UNFAIR_LOCK_INIT;
    for (size_t index = 0; index < HEAP_SHARDS; ++index) {
        heap->shards[index].lock = OS_UNFAIR_LOCK_INIT;
    }
}
DARWIN_ENTRY(heap_restored)

// MARK: - Contents

static void enumerate_small(const heap_span *span, void *context, vm_range_recorder_t recorder) {
    enum : size_t { OBJECTS = HEAP_SPAN_SIZE / HEAP_ALIGNMENT };

    uint64_t freed[OBJECTS / 64] = {};
    vm_range_t ranges[64];
    unsigned count = 0;
    uint8_t *data = span_data(span);
    size_t size = class_size(span->class);
    for (uint8_t *object = span->freed; object; memcpy(&object, object, sizeof(uint8_t *))) {
        size_t index = (size_t)(object - data) / size;
        freed[index / 64] |= 1ull << (index % 64);
    }
    for (size_t index = 0; index < span->fresh; ++index) {
        if (freed[index / 64] >> (index % 64) & 1) {
            continue;
        }
        ranges[count++] = (vm_range_t){.address = (vm_address_t)(data + index * size), .size = size};
        if (count == sizeof(ranges) / sizeof(*ranges)) {
            recorder(mach_task_self(), context, MALLOC_PTR_IN_USE_RANGE_TYPE, ranges, count);
            count = 0;
        }
    }
    if (count) {
        recorder(mach_task_self(), context, MALLOC_PTR_IN_USE_RANGE_TYPE, ranges, count);
    }
}

static void enumerate_region(void *address, size_t size, unsigned types, void *context, vm_range_recorder_t recorder) {
    vm_range_t range = {.address = (vm_address_t)address, .size = size};
    if (types) {
        recorder(mach_task_self(), context, types, &range, 1);
    }
}

// Another heap can take or return spans meanwhile, but none that belong to this one.
void heap_enumerate(heap *heap, unsigned types, void *context, vm_range_recorder_t recorder) {
    unsigned block = types & (MALLOC_PTR_IN_USE_RANGE_TYPE | MALLOC_PTR_REGION_RANGE_TYPE);
    for (heap_chunk *chunk = heap->space->first; chunk; chunk = chunk->next) {
        for (size_t index = HEADER_SPANS; index < chunk->fresh; ++index) {
            const heap_span *span = &chunk->spans[index];
            if (span->owner != heap) {
                continue;
            }
            if (span->kind == SPAN_LARGE) {
                enumerate_region(span_data(span), span->length * HEAP_SPAN_SIZE, block, context, recorder);
            } else if (span->kind == SPAN_SMALL) {
                enumerate_region(span_data(span), HEAP_SPAN_SIZE, types & MALLOC_PTR_REGION_RANGE_TYPE, context,
                                 recorder);
                if (types & MALLOC_PTR_IN_USE_RANGE_TYPE) {
                    enumerate_small(span, context, recorder);
                }
            }
        }
    }
    for (const heap_mapping *mapping = heap->mappings; mapping; mapping = mapping->next) {
        enumerate_region(mapping->address, mapping->size, block, context, recorder);
    }
}
DARWIN_UNGATED(heap_enumerate)

void heap_statistics(heap *heap, malloc_statistics_t *statistics) {
    *statistics = (malloc_statistics_t){
        .blocks_in_use = heap->mapping_count,
        .size_in_use = heap->mapped,
        .size_allocated = heap->mapped,
    };
    for (const heap_chunk *chunk = heap->space->first; chunk; chunk = chunk->next) {
        for (size_t index = HEADER_SPANS; index < chunk->fresh; ++index) {
            const heap_span *span = &chunk->spans[index];
            if (span->owner != heap) {
                continue;
            }
            statistics->size_allocated += HEAP_SPAN_SIZE;
            if (span->kind == SPAN_LARGE) {
                ++statistics->blocks_in_use;
                statistics->size_in_use += span->length * HEAP_SPAN_SIZE;
            } else if (span->kind == SPAN_SMALL) {
                statistics->blocks_in_use += span->used;
                statistics->size_in_use += span->used * class_size(span->class);
            }
        }
    }
    statistics->max_size_in_use = statistics->size_allocated;
}
DARWIN_ENTRY(heap_statistics)
