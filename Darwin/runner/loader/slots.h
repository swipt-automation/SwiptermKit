#pragma once

#include "shared/host_calls.h"

// Lets the slots in the pages from `first` to `last` call `replacements`, except for the functions without one. Can
// be repeated after an error.
int darwin_slots_change(const darwin_host_table *table, uint32_t first, uint32_t last,
                        const uintptr_t replacements[DARWIN_HOST_FUNCTIONS], char **error_message);
