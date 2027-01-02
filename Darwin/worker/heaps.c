#include "worker/allocation.h"

#include "shared/allocation.h"
#include "shared/gate.h"
#include "worker/arena.h"
#include "worker/control.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

static void *arena_map(size_t size, size_t alignment) {
    void *address = arena_mmap_aligned(size, alignment, PROT_READ | PROT_WRITE, 0);
    return address == MAP_FAILED ? nullptr : address;
}

static void arena_unmap(void *address, size_t size) {
    arena_munmap(address, size);
}

const heap_pages heap_arena_pages = {.map = arena_map, .unmap = arena_unmap};
DARWIN_UNGATED(heap_arena_pages)
const heap_pages heap_runtime_pages = {.map = arena_map, .unmap = arena_unmap_heap};
DARWIN_UNGATED(heap_runtime_pages)

static heap_space process_space = {.pages = &heap_kernel_pages};
static heap process_heap = {.space = &process_space};

DARWIN_ALLOCATOR_HEAP(runtime, &worker_control->allocation.runtime)
DARWIN_ALLOCATOR_HEAP(process, &process_heap)
DARWIN_ENTRY(runtime_malloc)
DARWIN_ENTRY(runtime_calloc)
DARWIN_ENTRY(runtime_realloc)
DARWIN_ENTRY(runtime_reallocf)
DARWIN_ENTRY(runtime_free)
DARWIN_ENTRY(runtime_strdup)
DARWIN_ENTRY(runtime_strndup)
DARWIN_ENTRY(runtime_asprintf)
DARWIN_ENTRY(runtime_vasprintf)
DARWIN_ENTRY(process_malloc)
DARWIN_ENTRY(process_calloc)
DARWIN_ENTRY(process_realloc)
DARWIN_ENTRY(process_reallocf)
DARWIN_ENTRY(process_free)
DARWIN_ENTRY(process_strdup)
DARWIN_ENTRY(process_strndup)
DARWIN_ENTRY(process_asprintf)
DARWIN_ENTRY(process_vasprintf)
