#pragma once

#include "shared/common.h"

// Leaves the table of shared/host_calls.h for the cache of this system in `run_path`. `cache_path` keeps it for the
// next container.
int darwin_host_table_prepare(const char *cache_path, const char *run_path, char **error_message);
