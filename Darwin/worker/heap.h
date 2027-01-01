#pragma once

#include <malloc/malloc.h>
#include "shared/common.h"

#include <os/lock.h>
#include <stdarg.h>

enum : size_t {
    HEAP_CHUNK_SIZE = 128 << 20,
    HEAP_SPAN_SIZE = 64 << 10,
    HEAP_CHUNKS = 512,
    HEAP_SHARDS = 16,
    HEAP_CLASSES = 40,
    HEAP_SMALL_MAX = 32 << 10,
};

typedef struct heap_span heap_span;

typedef struct {
    os_unfair_lock lock;
    heap_span *partial[HEAP_CLASSES];
} heap_shard;

typedef struct heap_mapping {
    struct heap_mapping *next;
    void *address;
    size_t size;
} heap_mapping;

enum : unsigned { HEAP_PROGRAM_ZONES = 32 };

typedef struct {
    os_unfair_lock lock;
    bool chunks[HEAP_CHUNKS];
    uint32_t chunk_count;
    heap_mapping *mappings;
    unsigned mapping_count;
    size_t mapped;
    heap_shard shards[HEAP_SHARDS];
    // The malloc zones as the program sees them, of which null is the one of this heap.
    malloc_zone_t *zones[HEAP_PROGRAM_ZONES];
    unsigned zone_count;
} heap_state;

void *guest_malloc(size_t size);
void *guest_calloc(size_t count, size_t size);
void *guest_realloc(void *pointer, size_t size);
void *guest_reallocf(void *pointer, size_t size);
void guest_free(void *pointer);
void *guest_valloc(size_t size);
void *guest_aligned_alloc(size_t alignment, size_t size);
int guest_posix_memalign(void **pointer, size_t alignment, size_t size);
size_t guest_malloc_size(const void *pointer);
char *guest_strdup(const char *string);
char *guest_strndup(const char *string, size_t size);
int guest_asprintf(char **out, const char *format, ...) __attribute__((format(printf, 2, 3)));
int guest_vasprintf(char **out, const char *format, va_list arguments) __attribute__((format(printf, 2, 0)));

void heap_lock(void);
void heap_unlock(void);
// Forgets the locks that the parent held during a fork.
void heap_restored(void);
void heap_reset(void);
// Puts the function pointers of the zone that guests see in place.
void heap_zone_init(void);
