#pragma once

#include "runner/process/spawn.h"

// Those with an int return an errno value.

// Starts the program that belongs to a slot in another worker.
int worker_spawn(const darwin_slot *slot, const darwin_spawn_request *request, const darwin_spawn_files *files,
                 const darwin_jit_traits *jit, pid_t *process);

// Stops the other threads for a program that replaces the calling one, and tells whether it can do so in this worker.
bool worker_replace_begin(const darwin_spawn_request *request, const darwin_spawn_files *files,
                          const darwin_jit_traits *jit);
// Starts the program that the slot of the process describes, with the files of the calling one unless there are others.
// Returns 0 if this worker goes on with it.
int worker_replace(const darwin_spawn_request *request, const darwin_spawn_files *files, const darwin_jit_traits *jit,
                   bool stays);
void worker_replace_failed(bool stays);
