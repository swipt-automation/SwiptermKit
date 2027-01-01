#include "worker/heap.h"

#include "runner/shim.h"
#include "shared/hold.h"
#include "worker/arena.h"
#include "worker/control.h"
#include "worker/shim.h"

#include <dlfcn.h>
#include <errno.h>
#include <malloc/malloc.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <unistd.h>

enum : size_t {
    SPANS = HEAP_CHUNK_SIZE / HEAP_SPAN_SIZE,
    ALIGNMENT = 16,
    LARGE_MAX = HEAP_CHUNK_SIZE / 2,
    HOT_SPANS = 4,
};

typedef enum : uint8_t {
    SPAN_FREE,
    SPAN_SMALL,
    SPAN_LARGE,
    SPAN_BODY,
} span_kind;

struct heap_span {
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

typedef struct {
    // Spans from this index on are still zero.
    uint32_t fresh;
    uint64_t used[SPANS / 64];
    heap_span spans[SPANS];
} heap_chunk;

enum : size_t { HEADER_SPANS = (sizeof(heap_chunk) + HEAP_SPAN_SIZE - 1) / HEAP_SPAN_SIZE };

static heap_span *hot_spans[HOT_SPANS];
static size_t hot_count;

static heap_state *state(void) {
    return &worker_control->heap;
}

static size_t class_size(unsigned class) {
    if (class < 8) {
        return (class + 1) * ALIGNMENT;
    }
    unsigned group = (class - 8) / 4;
    return ((size_t)128 << group) + ((class - 8) % 4 + 1) * ((size_t)32 << group);
}

static unsigned size_class(size_t size) {
    if (size <= 128) {
        return size ? (unsigned)((size - 1) / ALIGNMENT) : 0;
    }
    unsigned group = 63 - (unsigned)__builtin_clzll(size - 1) - 7;
    return 8 + group * 4 + (unsigned)((size - 1 - ((size_t)128 << group)) >> (5 + group));
}

static heap_chunk *chunk_at(size_t index) {
    return (heap_chunk *)(arena_base + index * HEAP_CHUNK_SIZE);
}

static heap_chunk *chunk_of(const void *pointer) {
    size_t index = ((uintptr_t)pointer - arena_base) / HEAP_CHUNK_SIZE;
    return state()->chunks[index] ? chunk_at(index) : nullptr;
}

static heap_span *span_of(heap_chunk *chunk, const void *pointer) {
    return &chunk->spans[((uintptr_t)pointer - (uintptr_t)chunk) / HEAP_SPAN_SIZE];
}

static uint8_t *span_data(const heap_span *span) {
    uintptr_t chunk = (uintptr_t)span & ~(HEAP_CHUNK_SIZE - 1);
    return (uint8_t *)chunk + (size_t)(span - ((heap_chunk *)chunk)->spans) * HEAP_SPAN_SIZE;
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

static heap_chunk *add_chunk(void) {
    heap_chunk *chunk = arena_mmap_aligned(HEAP_CHUNK_SIZE, HEAP_CHUNK_SIZE, PROT_READ | PROT_WRITE, 0);
    if (chunk == MAP_FAILED) {
        return nullptr;
    }
    chunk->fresh = HEADER_SPANS;
    mark_spans(chunk, 0, HEADER_SPANS, true);
    size_t index = ((uintptr_t)chunk - arena_base) / HEAP_CHUNK_SIZE;
    state()->chunks[index] = true;
    state()->chunk_count = (uint32_t)MAX(state()->chunk_count, index + 1);
    return chunk;
}

static heap_span *take_spans(size_t count, bool *zeroed) {
    heap_state *heap = state();
    darwin_unfair_lock(&heap->lock);
    if (count == 1) {
        while (hot_count > 0) {
            heap_span *hot = hot_spans[--hot_count];
            heap_chunk *hot_chunk = (heap_chunk *)((uintptr_t)hot & ~(HEAP_CHUNK_SIZE - 1));
            size_t hot_first = (size_t)(hot - hot_chunk->spans);
            if (!span_used(hot_chunk, hot_first)) {
                mark_spans(hot_chunk, hot_first, 1, true);
                *zeroed = false;
                darwin_unfair_unlock(&heap->lock);
                return hot;
            }
        }
    }
    heap_chunk *chunk = nullptr;
    size_t first = 0;
    for (size_t index = 0; index < heap->chunk_count && !first; ++index) {
        if (heap->chunks[index]) {
            chunk = chunk_at(index);
            first = find_spans(chunk, count);
        }
    }
    if (!first && (chunk = add_chunk())) {
        first = HEADER_SPANS;
    }
    if (first) {
        *zeroed = first >= chunk->fresh;
        chunk->fresh = MAX(chunk->fresh, (uint32_t)(first + count));
        mark_spans(chunk, first, count, true);
    }
    darwin_unfair_unlock(&heap->lock);
    return first ? &chunk->spans[first] : nullptr;
}

static void return_spans(heap_chunk *chunk, heap_span *span, size_t count) {
    size_t first = (size_t)(span - chunk->spans);
    span->kind = SPAN_FREE;
    if (count > 1) {
        madvise(span_data(span), count * HEAP_SPAN_SIZE, MADV_FREE);
        darwin_unfair_lock(&state()->lock);
        mark_spans(chunk, first, count, false);
        darwin_unfair_unlock(&state()->lock);
        return;
    }
    darwin_unfair_lock(&state()->lock);
    size_t kept = 0;
    for (size_t index = 0; index < hot_count; ++index) {
        heap_span *entry = hot_spans[index];
        heap_chunk *entry_chunk = (heap_chunk *)((uintptr_t)entry & ~(HEAP_CHUNK_SIZE - 1));
        if (!span_used(entry_chunk, (size_t)(entry - entry_chunk->spans))) {
            hot_spans[kept++] = entry;
        }
    }
    hot_count = kept;
    if (hot_count == HOT_SPANS) {
        heap_span *victim = hot_spans[0];
        memmove(&hot_spans[0], &hot_spans[1], (HOT_SPANS - 1) * sizeof(*hot_spans));
        --hot_count;
        madvise(span_data(victim), HEAP_SPAN_SIZE, MADV_FREE);
    }
    mark_spans(chunk, first, 1, false);
    hot_spans[hot_count++] = span;
    darwin_unfair_unlock(&state()->lock);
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

static void *allocate_small(unsigned class, bool *zeroed) {
    const guest_thread *thread = thread_self();
    unsigned index = thread ? thread->shard : 0;
    heap_shard *shard = &state()->shards[index];
    size_t size = class_size(class);
    darwin_unfair_lock(&shard->lock);
    heap_span *span = shard->partial[class];
    if (!span) {
        bool clean;
        span = take_spans(1, &clean);
        if (!span) {
            darwin_unfair_unlock(&shard->lock);
            return nullptr;
        }
        *span = (heap_span){.kind = SPAN_SMALL, .class = (uint8_t)class, .shard = (uint8_t)index, .length = clean};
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
    darwin_unfair_unlock(&shard->lock);
    return result;
}

static void *allocate_mapping(size_t size, size_t alignment) {
    heap_mapping *mapping = guest_malloc(sizeof(*mapping));
    if (!mapping) {
        return nullptr;
    }
    size = DARWIN_PAGE_ROUND(size);
    void *address = arena_mmap_aligned(size, MAX(alignment, DARWIN_PAGE_SIZE), PROT_READ | PROT_WRITE, 0);
    if (address == MAP_FAILED) {
        guest_free(mapping);
        return nullptr;
    }
    *mapping = (heap_mapping){.address = address, .size = size};
    darwin_unfair_lock(&state()->lock);
    mapping->next = state()->mappings;
    state()->mappings = mapping;
    ++state()->mapping_count;
    state()->mapped += size;
    darwin_unfair_unlock(&state()->lock);
    return address;
}

static heap_mapping **find_mapping(const void *pointer) {
    heap_mapping **link = &state()->mappings;
    while (*link && (*link)->address != pointer) {
        link = &(*link)->next;
    }
    return link;
}

static void *allocate(size_t size, size_t alignment, bool zero) {
    void *result = nullptr;
    bool zeroed = true;
    if (size > PTRDIFF_MAX) {
        errno = ENOMEM;
        return nullptr;
    }
    if (size <= HEAP_SMALL_MAX && alignment <= HEAP_SMALL_MAX) {
        unsigned class = size_class(alignment > ALIGNMENT ? (size + alignment - 1) & -alignment : size);
        while (class < HEAP_CLASSES && class_size(class) % alignment) {
            ++class;
        }
        if (class < HEAP_CLASSES) {
            result = allocate_small(class, &zeroed);
            goto done;
        }
    }
    if (size <= LARGE_MAX && alignment <= HEAP_SPAN_SIZE) {
        size_t count = MAX((size + HEAP_SPAN_SIZE - 1) / HEAP_SPAN_SIZE, 1);
        heap_span *span = take_spans(count, &zeroed);
        if (span) {
            *span = (heap_span){.kind = SPAN_LARGE, .length = (uint32_t)count};
            for (size_t index = 1; index < count; ++index) {
                span[index].kind = SPAN_BODY;
            }
            result = span_data(span);
        }
    } else {
        result = allocate_mapping(size, alignment);
    }
done:
    if (!result) {
        errno = ENOMEM;
    } else if (zero && !zeroed) {
        memset(result, 0, size);
    }
    return result;
}

void *guest_malloc(size_t size) {
    return allocate(size, ALIGNMENT, false);
}

void *guest_calloc(size_t count, size_t size) {
    size_t total;
    if (__builtin_mul_overflow(count, size, &total)) {
        errno = ENOMEM;
        return nullptr;
    }
    return allocate(total, ALIGNMENT, true);
}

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

// The size of an allocation of this heap, and 0 for any other pointer into the arena.
static size_t heap_size(const void *pointer) {
    heap_chunk *chunk = chunk_of(pointer);
    if (!chunk) {
        darwin_unfair_lock(&state()->lock);
        heap_mapping *mapping = *find_mapping(pointer);
        size_t size = mapping ? mapping->size : 0;
        darwin_unfair_unlock(&state()->lock);
        return size;
    }
    const heap_span *span = span_of(chunk, pointer);
    if (span->kind == SPAN_LARGE) {
        return ((uintptr_t)pointer & (HEAP_SPAN_SIZE - 1)) ? 0 : span->length * HEAP_SPAN_SIZE;
    }
    return span->kind == SPAN_SMALL && small_valid(span, pointer) ? class_size(span->class) : 0;
}

// A program can register a zone of its own, such as jemalloc does, ask it for memory directly and release that with
// free. The zone is not registered with libmalloc, since the host libraries share this process and must not have their
// memory come from the program, so it is this heap that looks for the owner.
static malloc_zone_t *program_zone(const void *pointer, size_t *size) {
    for (unsigned index = 0; index < HEAP_PROGRAM_ZONES; ++index) {
        darwin_unfair_lock(&state()->lock);
        malloc_zone_t *zone = index < state()->zone_count ? state()->zones[index] : nullptr;
        darwin_unfair_unlock(&state()->lock);
        size_t found = zone ? zone->size(zone, pointer) : 0;
        if (found != 0) {
            if (size) {
                *size = found;
            }
            return zone;
        }
    }
    return nullptr;
}

// The size of any allocation in the arena, and 0 for a pointer that nothing there owns.
static size_t arena_size_of(const void *pointer) {
    size_t size = heap_size(pointer);
    if (size == 0) {
        program_zone(pointer, &size);
    }
    return size;
}

size_t guest_malloc_size(const void *pointer) {
    return arena_contains(pointer) ? arena_size_of(pointer) : malloc_size(pointer);
}

[[noreturn]] static void invalid_pointer(const void *pointer) {
    char message[128];
    int length = snprintf(message, sizeof(message),
                          "malloc: *** error for object %p: pointer being freed was not allocated\n", pointer);
    write(STDERR_FILENO, message, (size_t)length);
    abort();
}

static void free_small(heap_span *span, void *pointer) {
    heap_shard *shard = &state()->shards[span->shard];
    darwin_unfair_lock(&shard->lock);
    memcpy(pointer, &span->freed, sizeof(span->freed));
    span->freed = pointer;
    if (!span->listed) {
        list_span(shard, span);
    }
    bool unused = !--span->used && (span->next || span->previous);
    if (unused) {
        unlist_span(shard, span);
    }
    darwin_unfair_unlock(&shard->lock);
    if (unused) {
        return_spans((heap_chunk *)((uintptr_t)span & ~(HEAP_CHUNK_SIZE - 1)), span, 1);
    }
}

void guest_free(void *pointer) {
    if (!arena_contains(pointer)) {
        free(pointer);
        return;
    }
    heap_chunk *chunk = chunk_of(pointer);
    if (chunk) {
        heap_span *span = span_of(chunk, pointer);
        if (span->kind == SPAN_SMALL) {
            if (!small_valid(span, pointer)) {
                invalid_pointer(pointer);
            }
            free_small(span, pointer);
            return;
        }
        if (span->kind != SPAN_LARGE || ((uintptr_t)pointer & (HEAP_SPAN_SIZE - 1))) {
            invalid_pointer(pointer);
        }
        return_spans(chunk, span, span->length);
        return;
    }
    darwin_unfair_lock(&state()->lock);
    heap_mapping **link = find_mapping(pointer), *mapping = *link;
    if (mapping) {
        *link = mapping->next;
        --state()->mapping_count;
        state()->mapped -= mapping->size;
    }
    darwin_unfair_unlock(&state()->lock);
    if (!mapping) {
        malloc_zone_t *zone = program_zone(pointer, nullptr);
        if (!zone) {
            invalid_pointer(pointer);
        }
        zone->free(zone, pointer);
        return;
    }
    arena_munmap(mapping->address, mapping->size);
    guest_free(mapping);
}

static bool resize_large(heap_chunk *chunk, heap_span *span, size_t count) {
    size_t first = (size_t)(span - chunk->spans);
    if (first + count > SPANS) {
        return false;
    }
    if (count < span->length) {
        size_t surplus = span->length - count;
        span->length = (uint32_t)count;
        return_spans(chunk, span + count, surplus);
        return true;
    }
    darwin_unfair_lock(&state()->lock);
    bool available = true;
    for (size_t index = first + span->length; index < first + count; ++index) {
        available &= !span_used(chunk, index);
    }
    if (available) {
        for (size_t index = span->length; index < count; ++index) {
            span[index].kind = SPAN_BODY;
        }
        mark_spans(chunk, first + span->length, count - span->length, true);
        chunk->fresh = MAX(chunk->fresh, (uint32_t)(first + count));
        span->length = (uint32_t)count;
    }
    darwin_unfair_unlock(&state()->lock);
    return available;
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
    size_t previous = heap_size(pointer);
    if (!previous) {
        malloc_zone_t *zone = program_zone(pointer, nullptr);
        if (!zone) {
            invalid_pointer(pointer);
        }
        return zone->realloc(zone, pointer, size);
    }
    if (size <= previous && (previous <= 64 || size > previous / 2)) {
        return pointer;
    }
    heap_chunk *chunk = chunk_of(pointer);
    if (chunk && size > HEAP_SMALL_MAX && size <= LARGE_MAX) {
        heap_span *span = span_of(chunk, pointer);
        if (span->kind == SPAN_LARGE && resize_large(chunk, span, (size + HEAP_SPAN_SIZE - 1) / HEAP_SPAN_SIZE)) {
            return pointer;
        }
    }
    // Growing by half at least keeps repeated growth linear.
    void *copy = size > previous && size > HEAP_SMALL_MAX ? guest_malloc(MAX(size, previous + previous / 2)) : nullptr;
    copy = copy ?: guest_malloc(size);
    if (copy) {
        memcpy(copy, pointer, MIN(size, previous));
        guest_free(pointer);
    }
    return copy;
}

void *guest_reallocf(void *pointer, size_t size) {
    void *result = guest_realloc(pointer, size);
    if (!result) {
        guest_free(pointer);
    }
    return result;
}

void *guest_valloc(size_t size) {
    return allocate(size, DARWIN_PAGE_SIZE, false);
}

void *guest_aligned_alloc(size_t alignment, size_t size) {
    if (!alignment || alignment & (alignment - 1)) {
        errno = EINVAL;
        return nullptr;
    }
    return allocate(size, MAX(alignment, ALIGNMENT), false);
}

int guest_posix_memalign(void **pointer, size_t alignment, size_t size) {
    if (alignment < sizeof(void *) || alignment & (alignment - 1)) {
        return EINVAL;
    }
    int saved = errno;
    void *result = allocate(size, MAX(alignment, ALIGNMENT), false);
    errno = saved;
    if (!result) {
        return ENOMEM;
    }
    *pointer = result;
    return 0;
}

char *guest_strndup(const char *string, size_t size) {
    size_t length = strnlen(string, size);
    char *copy = guest_malloc(length + 1);
    if (copy) {
        memcpy(copy, string, length);
        copy[length] = '\0';
    }
    return copy;
}

char *guest_strdup(const char *string) {
    return guest_strndup(string, SIZE_MAX);
}

int guest_vasprintf(char **out, const char *format, va_list arguments) {
    char *text;
    int length = vasprintf(&text, format, arguments);
    *out = nullptr;
    if (length >= 0) {
        *out = guest_malloc((size_t)length + 1);
        if (*out) {
            memcpy(*out, text, (size_t)length + 1);
        } else {
            length = -1;
        }
        free(text);
    }
    return length;
}

int guest_asprintf(char **out, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int length = guest_vasprintf(out, format, arguments);
    va_end(arguments);
    return length;
}

void heap_lock(void) {
    for (size_t index = 0; index < HEAP_SHARDS; ++index) {
        darwin_unfair_lock(&state()->shards[index].lock);
    }
    darwin_unfair_lock(&state()->lock);
}

void heap_unlock(void) {
    darwin_unfair_unlock(&state()->lock);
    for (size_t index = 0; index < HEAP_SHARDS; ++index) {
        darwin_unfair_unlock(&state()->shards[index].lock);
    }
}

void heap_restored(void) {
    hot_count = 0;
    state()->lock = OS_UNFAIR_LOCK_INIT;
    for (size_t index = 0; index < HEAP_SHARDS; ++index) {
        state()->shards[index].lock = OS_UNFAIR_LOCK_INIT;
    }
}

void heap_reset(void) {
    hot_count = 0;
    memset(state(), 0, sizeof(*state()));
}

// MARK: - Guest interface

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
WORKER_SHIM_AS(strdup, guest_strdup)
WORKER_SHIM_AS(strndup, guest_strndup)
WORKER_SHIM_AS(asprintf, guest_asprintf)
WORKER_SHIM_AS(vasprintf, guest_vasprintf)
// C++ allocation goes through the same heap because libc++ inlines the matching deallocation into guests.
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

static size_t shim_malloc_good_size(size_t size) {
    return size <= HEAP_SMALL_MAX ? class_size(size_class(size)) : (size + HEAP_SPAN_SIZE - 1) & -HEAP_SPAN_SIZE;
}
WORKER_SHIM(malloc_good_size)

static size_t zone_size(malloc_zone_t *, const void *pointer) {
    return arena_contains(pointer) ? arena_size_of(pointer) : 0;
}

static void *zone_malloc(malloc_zone_t *, size_t size) {
    return guest_malloc(size);
}

static void *zone_calloc(malloc_zone_t *, size_t count, size_t size) {
    return guest_calloc(count, size);
}

static void *zone_valloc(malloc_zone_t *, size_t size) {
    return guest_valloc(size);
}

static void zone_free(malloc_zone_t *, void *pointer) {
    guest_free(pointer);
}

static void *zone_realloc(malloc_zone_t *, void *pointer, size_t size) {
    return guest_realloc(pointer, size);
}

static void *zone_memalign(malloc_zone_t *, size_t alignment, size_t size) {
    return guest_aligned_alloc(alignment, size);
}

static void zone_free_sized(malloc_zone_t *, void *pointer, size_t) {
    guest_free(pointer);
}

static unsigned zone_batch_malloc(malloc_zone_t *, size_t size, void **results, unsigned count) {
    unsigned index = 0;
    while (index < count && (results[index] = guest_malloc(size))) {
        ++index;
    }
    return index;
}

static void zone_batch_free(malloc_zone_t *, void **pointers, unsigned count) {
    for (unsigned index = 0; index < count; ++index) {
        guest_free(pointers[index]);
    }
}

static void zone_destroy(malloc_zone_t *) {}

static boolean_t zone_claimed_address(malloc_zone_t *, void *pointer) {
    return arena_contains(pointer);
}

static size_t next_span(const heap_chunk *chunk, size_t index) {
    const heap_span *span = &chunk->spans[index];
    return index + (span_used(chunk, index) && span->kind == SPAN_LARGE ? MAX(span->length, 1) : 1);
}

static void enumerate_small(const heap_span *span, void *context, vm_range_recorder_t recorder) {
    enum : size_t { OBJECTS = HEAP_SPAN_SIZE / ALIGNMENT };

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

// The caller holds the lock of the zone, as for the zones of macOS.
static kern_return_t zone_enumerator(task_t task, void *context, unsigned types, vm_address_t, memory_reader_t,
                                     vm_range_recorder_t recorder) {
    if (task && task != mach_task_self()) {
        return KERN_NOT_SUPPORTED;
    }
    const heap_state *heap = state();
    unsigned block = types & (MALLOC_PTR_IN_USE_RANGE_TYPE | MALLOC_PTR_REGION_RANGE_TYPE);
    for (size_t position = 0; position < heap->chunk_count; ++position) {
        if (!heap->chunks[position]) {
            continue;
        }
        heap_chunk *chunk = chunk_at(position);
        enumerate_region(chunk, HEADER_SPANS * HEAP_SPAN_SIZE, types & MALLOC_ADMIN_REGION_RANGE_TYPE, context,
                         recorder);
        for (size_t index = HEADER_SPANS; index < chunk->fresh; index = next_span(chunk, index)) {
            const heap_span *span = &chunk->spans[index];
            if (!span_used(chunk, index)) {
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
    return KERN_SUCCESS;
}

static size_t zone_good_size(malloc_zone_t *, size_t size) {
    return shim_malloc_good_size(size);
}

static boolean_t zone_check(malloc_zone_t *) {
    return true;
}

static void zone_print(malloc_zone_t *, boolean_t) {}

static void zone_log(malloc_zone_t *, void *) {}

static _Atomic bool host_zone_ready;

static void zone_force_lock(malloc_zone_t *) {
    if (atomic_load_explicit(&host_zone_ready, memory_order_acquire)) {
        heap_lock();
    }
}

static void zone_force_unlock(malloc_zone_t *) {
    if (atomic_load_explicit(&host_zone_ready, memory_order_acquire)) {
        heap_unlock();
    }
}

static void zone_statistics(malloc_zone_t *, malloc_statistics_t *stats) {
    const heap_state *heap = state();
    *stats = (malloc_statistics_t){
        .blocks_in_use = heap->mapping_count,
        .size_in_use = heap->mapped,
        .size_allocated = heap->mapped,
    };
    for (size_t position = 0; position < heap->chunk_count; ++position) {
        if (!heap->chunks[position]) {
            continue;
        }
        const heap_chunk *chunk = chunk_at(position);
        stats->size_allocated += HEAP_CHUNK_SIZE;
        for (size_t index = HEADER_SPANS; index < chunk->fresh; index = next_span(chunk, index)) {
            const heap_span *span = &chunk->spans[index];
            if (span_used(chunk, index) && span->kind == SPAN_LARGE) {
                ++stats->blocks_in_use;
                stats->size_in_use += span->length * HEAP_SPAN_SIZE;
            } else if (span_used(chunk, index) && span->kind == SPAN_SMALL) {
                stats->blocks_in_use += span->used;
                stats->size_in_use += span->used * class_size(span->class);
            }
        }
    }
    stats->max_size_in_use = stats->size_allocated;
}

static boolean_t zone_locked(malloc_zone_t *) {
    if (!atomic_load_explicit(&host_zone_ready, memory_order_acquire)) {
        return false;
    }
    heap_state *heap = state();
    if (!darwin_unfair_trylock(&heap->lock)) {
        return true;
    }
    darwin_unfair_unlock(&heap->lock);
    for (size_t index = 0; index < HEAP_SHARDS; ++index) {
        if (!darwin_unfair_trylock(&heap->shards[index].lock)) {
            return true;
        }
        darwin_unfair_unlock(&heap->shards[index].lock);
    }
    return false;
}

static void zone_reinit_lock(malloc_zone_t *) {
    if (atomic_load_explicit(&host_zone_ready, memory_order_acquire)) {
        heap_restored();
    }
}

static malloc_introspection_t host_introspect = {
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

static malloc_zone_t host_zone = {
    .size = zone_size,
    .malloc = zone_malloc,
    .calloc = zone_calloc,
    .valloc = zone_valloc,
    .free = zone_free,
    .realloc = zone_realloc,
    .destroy = zone_destroy,
    .zone_name = "swipterm-guest",
    .batch_malloc = zone_batch_malloc,
    .batch_free = zone_batch_free,
    .introspect = &host_introspect,
    .version = 10,
    .memalign = zone_memalign,
    .free_definite_size = zone_free_sized,
    .claimed_address = zone_claimed_address,
};

void heap_zone_init(void) {
    worker_control->zone = host_zone;
    if (!atomic_exchange_explicit(&host_zone_ready, true, memory_order_acq_rel)) {
        malloc_zone_register(&host_zone);
    }
}

static malloc_zone_t *shim_malloc_default_zone(void) {
    return &worker_control->zone;
}
WORKER_SHIM(malloc_default_zone)
WORKER_SHIM_AS(malloc_default_purgeable_zone, shim_malloc_default_zone)

// An allocator of a program makes its zone the default one by reordering the list until it is first. It gets a list of
// its own, which the caller holds the lock of.
static malloc_zone_t **zone_list(void) {
    heap_state *heap = state();
    if (heap->zone_count == 0) {
        heap->zones[0] = nullptr;
        heap->zone_count = 1;
    }
    return heap->zones;
}

static void shim_malloc_zone_register(malloc_zone_t *zone) {
    darwin_unfair_lock(&state()->lock);
    malloc_zone_t **zones = zone_list();
    if (state()->zone_count < HEAP_PROGRAM_ZONES) {
        zones[state()->zone_count++] = zone == &worker_control->zone ? nullptr : zone;
    }
    darwin_unfair_unlock(&state()->lock);
}
WORKER_SHIM(malloc_zone_register)

// As libmalloc does it, the last zone takes the place of the removed one.
static void shim_malloc_zone_unregister(malloc_zone_t *zone) {
    darwin_unfair_lock(&state()->lock);
    malloc_zone_t **zones = zone_list();
    for (unsigned index = 0; index < state()->zone_count; ++index) {
        if ((zones[index] ?: &worker_control->zone) == zone) {
            zones[index] = zones[--state()->zone_count];
            break;
        }
    }
    darwin_unfair_unlock(&state()->lock);
}
WORKER_SHIM(malloc_zone_unregister)

static kern_return_t shim_malloc_get_all_zones(task_t task, memory_reader_t reader, vm_address_t **addresses,
                                               unsigned *count) {
    // Only this process has a list of its own.
    if (task != TASK_NULL && task != mach_task_self()) {
        return malloc_get_all_zones(task, reader, addresses, count);
    }
    static vm_address_t list[HEAP_PROGRAM_ZONES];
    darwin_unfair_lock(&state()->lock);
    malloc_zone_t **zones = zone_list();
    for (unsigned index = 0; index < state()->zone_count; ++index) {
        list[index] = (vm_address_t)(zones[index] ?: &worker_control->zone);
    }
    *addresses = list;
    *count = state()->zone_count;
    darwin_unfair_unlock(&state()->lock);
    return KERN_SUCCESS;
}
WORKER_SHIM(malloc_get_all_zones)

static malloc_zone_t *shim_malloc_create_zone(vm_size_t, unsigned) {
    malloc_zone_t *zone = guest_malloc(sizeof(*zone));
    if (zone) {
        *zone = worker_control->zone;
    }
    return zone;
}
WORKER_SHIM(malloc_create_zone)

static void shim_malloc_destroy_zone(malloc_zone_t *zone) {
    if (zone != &worker_control->zone) {
        guest_free(zone);
    }
}
WORKER_SHIM(malloc_destroy_zone)

static malloc_zone_t *shim_malloc_zone_from_ptr(const void *pointer) {
    if (arena_contains(pointer)) {
        return guest_malloc_size(pointer) ? &worker_control->zone : nullptr;
    }
    return malloc_zone_from_ptr(pointer);
}
WORKER_SHIM(malloc_zone_from_ptr)

static void *shim_malloc_zone_malloc(malloc_zone_t *zone, size_t size) {
    return zone && !arena_contains(zone) ? malloc_zone_malloc(zone, size) : guest_malloc(size);
}
WORKER_SHIM(malloc_zone_malloc)
WORKER_SHIM_AS(malloc_type_zone_malloc, shim_malloc_zone_malloc)

static void *shim_malloc_zone_calloc(malloc_zone_t *zone, size_t count, size_t size) {
    return zone && !arena_contains(zone) ? malloc_zone_calloc(zone, count, size) : guest_calloc(count, size);
}
WORKER_SHIM(malloc_zone_calloc)
WORKER_SHIM_AS(malloc_type_zone_calloc, shim_malloc_zone_calloc)

static void *shim_malloc_zone_valloc(malloc_zone_t *zone, size_t size) {
    return zone && !arena_contains(zone) ? malloc_zone_valloc(zone, size) : guest_valloc(size);
}
WORKER_SHIM(malloc_zone_valloc)
WORKER_SHIM_AS(malloc_type_zone_valloc, shim_malloc_zone_valloc)

static void *shim_malloc_zone_realloc(malloc_zone_t *zone, void *pointer, size_t size) {
    return zone && !arena_contains(zone) && !arena_contains(pointer) ? malloc_zone_realloc(zone, pointer, size)
                                                                     : guest_realloc(pointer, size);
}
WORKER_SHIM(malloc_zone_realloc)
WORKER_SHIM_AS(malloc_type_zone_realloc, shim_malloc_zone_realloc)

static void *shim_malloc_zone_memalign(malloc_zone_t *zone, size_t alignment, size_t size) {
    return zone && !arena_contains(zone) ? malloc_zone_memalign(zone, alignment, size)
                                         : guest_aligned_alloc(alignment, size);
}
WORKER_SHIM(malloc_zone_memalign)
WORKER_SHIM_AS(malloc_type_zone_memalign, shim_malloc_zone_memalign)

static void shim_malloc_zone_free(malloc_zone_t *, void *pointer) {
    guest_free(pointer);
}
WORKER_SHIM(malloc_zone_free)
WORKER_SHIM_AS(malloc_type_zone_free, shim_malloc_zone_free)

// MARK: - C++

static void *allocate_or_throw(const char *symbol, size_t size, size_t alignment) {
    void *result = allocate(size, MAX(alignment, ALIGNMENT), false);
    if (!result) {
        void *(*fallback)(size_t, size_t) = dlsym(RTLD_DEFAULT, symbol);
        result = fallback(size, alignment);
    }
    return result;
}

static void *cxx_new(size_t size) {
    return allocate_or_throw("_Znwm", size, ALIGNMENT);
}
WORKER_SHIM_AS(_Znwm, cxx_new)
WORKER_SHIM_AS(_Znam, cxx_new)
WORKER_SHIM_AS(_ZnwmSt19__type_descriptor_t, cxx_new)
WORKER_SHIM_AS(_ZnamSt19__type_descriptor_t, cxx_new)

static void *cxx_new_aligned(size_t size, size_t alignment) {
    return allocate_or_throw("_ZnwmSt11align_val_t", size, alignment);
}
WORKER_SHIM_AS(_ZnwmSt11align_val_t, cxx_new_aligned)
WORKER_SHIM_AS(_ZnamSt11align_val_t, cxx_new_aligned)

WORKER_SHIM_AS(_ZnwmRKSt9nothrow_t, guest_malloc)
WORKER_SHIM_AS(_ZnamRKSt9nothrow_t, guest_malloc)
