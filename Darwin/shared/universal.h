#pragma once

#include "shared/common.h"

#include <mach/machine.h>

typedef struct {
    cpu_type_t type;
    cpu_subtype_t subtype;
    uint64_t offset;
    uint64_t size;
} darwin_slice;

bool darwin_is_universal(const void *bytes, size_t length);
uint32_t darwin_slice_count(const void *bytes, size_t length);
size_t darwin_universal_header_size(const void *bytes, uint32_t count);
darwin_slice darwin_slice_at(const void *bytes, uint32_t index);

// Selects the slice to run from the first `length` bytes of a file, which is the whole file when it is not universal.
int darwin_select_slice(const void *bytes, size_t length, size_t file_size, size_t *offset, size_t *size);
