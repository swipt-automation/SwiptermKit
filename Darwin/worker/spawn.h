#pragma once

#include "runner/process/spawn.h"

// Starts the program that belongs to a slot in another worker. Returns an errno value.
int worker_spawn(const darwin_slot *slot, const darwin_spawn_files *files, const posix_spawnattr_t *attributes,
                 const darwin_jit_traits *jit, pid_t *process);
// Applies what posix_spawn(2) with POSIX_SPAWN_SETEXEC asks for and replaces the program.
int worker_spawn_replace(const darwin_spawn_files *files, const posix_spawnattr_t *attributes,
                         const darwin_jit_traits *jit);
