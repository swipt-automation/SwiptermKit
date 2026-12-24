#pragma once

#include "shared/registry.h"

void darwin_usage_add(darwin_registry *registry, const char *name, uint64_t cpu_ticks, uint64_t energy_nanojoules);
// Adds what a process of the runner used since the last call. It may have ended if its parent did not wait for it yet.
void darwin_usage_count(darwin_registry *registry, pid_t pid);
