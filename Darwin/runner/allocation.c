#include "shared/allocation.h"
#include "shared/gate.h"
#include "shared/heap.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static heap_space private_space = {.pages = &heap_kernel_pages};
static heap private_heap = {.space = &private_space};

DARWIN_ALLOCATOR_HEAP(runtime, &private_heap)
DARWIN_ALLOCATOR_HEAP(process, &private_heap)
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
