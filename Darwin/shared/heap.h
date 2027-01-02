#pragma once

#include "shared/common.h"

#include <mach/mach.h>
#include <malloc/malloc.h>
#include <os/lock.h>

// A heap that the C library knows nothing about.

enum : size_t {
    HEAP_CHUNK_SIZE = 128 << 20,
    HEAP_SPAN_SIZE = 64 << 10,
    HEAP_CHUNKS = 512,
    HEAP_SHARDS = 16,
    HEAP_CLASSES = 40,
    HEAP_SMALL_MAX = 32 << 10,
    HEAP_HOT_SPANS = 4,
    HEAP_ALIGNMENT = 16,
};

typedef struct heap_span heap_span;
typedef struct heap_chunk heap_chunk;

typedef struct {
    // Return zeroed memory, or null.
    void *(*map)(size_t size, size_t alignment);
    void (*unmap)(void *address, size_t size);
} heap_pages;

typedef struct {
    os_unfair_lock lock;
    heap_span *partial[HEAP_CLASSES];
} heap_shard;

typedef struct heap_mapping {
    struct heap_mapping *next;
    void *address;
    size_t size;
} heap_mapping;

// The spans that heaps share. Works as soon as `pages` is set and the rest is zero.
typedef struct {
    const heap_pages *pages;
    os_unfair_lock lock;
    // Hashed by address.
    _Atomic(heap_chunk *) chunks[HEAP_CHUNKS];
    size_t chunk_count;
    heap_chunk *first;
    heap_chunk *last;
    heap_span *hot_spans[HEAP_HOT_SPANS];
    size_t hot_count;
} heap_space;

// Works as soon as `space` is set and the rest is zero.
typedef struct heap {
    heap_space *space;
    // Every change of what belongs to the heap holds this or the lock of a shard.
    os_unfair_lock lock;
    heap_mapping *mappings;
    unsigned mapping_count;
    size_t mapped;
    heap_shard shards[HEAP_SHARDS];
} heap;

// Memory anywhere in the process.
extern const heap_pages heap_kernel_pages;

void *heap_malloc(heap *heap, size_t size);
void *heap_calloc(heap *heap, size_t count, size_t size);
// `alignment` is a power of two.
void *heap_memalign(heap *heap, size_t alignment, size_t size);
// Null for what is not from this heap as well.
void *heap_realloc(heap *heap, void *pointer, size_t size);
// Returns false for what is not from this heap.
bool heap_free(heap *heap, void *pointer);
// 0 for what is not from this heap.
size_t heap_size(heap *heap, const void *pointer);
size_t heap_good_size(size_t size);

// Frees everything at once. Meanwhile, others may only ask for the sizes of what is not from this heap.
void heap_clear(heap *heap);

// Several heaps of a space can be locked together. The space comes last.
void heap_lock(heap *heap);
void heap_unlock(heap *heap);
bool heap_locked(heap *heap);
void heap_space_lock(heap_space *space);
void heap_space_unlock(heap_space *space);
// Forget the locks that the parent held during a fork.
void heap_restored(heap *heap);
void heap_space_restored(heap_space *space);

// The caller holds the lock of the heap.
void heap_enumerate(heap *heap, unsigned types, void *context, vm_range_recorder_t recorder);
void heap_statistics(heap *heap, malloc_statistics_t *statistics);
