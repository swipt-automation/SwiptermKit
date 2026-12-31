#pragma once

#include "runner/runtime.h"

#include <spawn.h>

typedef struct {
    int target;
    // The descriptor of this process that the new one gets as `target`.
    int source;
    bool close_on_exec;
    bool close_on_fork;
    // No action mentioned it.
    bool untouched;
} darwin_spawn_file;

static inline bool darwin_spawn_file_passes(const darwin_spawn_file *file, short flags) {
    return !file->close_on_exec && !(file->untouched && (flags & POSIX_SPAWN_CLOEXEC_DEFAULT));
}

typedef struct darwin_spawn_files {
    darwin_spawn_file *files;
    size_t file_count;
#ifndef DARWIN_WORKER
    posix_spawn_file_actions_t actions;
#endif
    int dirfd;
    int *temporary;
    size_t count;
} darwin_spawn_files;

int darwin_spawn_files_open(const posix_spawn_file_actions_t *guest, short flags, darwin_spawn_files *files);
void darwin_spawn_files_close(darwin_spawn_files *files);

pid_t darwin_responsible_pid(const darwin_slot *slot);
bool darwin_spawn_disclaims(const posix_spawnattr_t *attributes);

int shim_posix_spawn(pid_t *pid, const char *file, const posix_spawn_file_actions_t *actions,
                     const posix_spawnattr_t *attributes, char *const argv[], char *const envp[]);
int shim_posix_spawn_file_actions_init(posix_spawn_file_actions_t *actions);
int shim_posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *actions);
int shim_posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *actions, int fd, const char *path, int flags,
                                          mode_t mode);
int shim_posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *actions, int fd, int other);
int shim_posix_spawn_file_actions_addinherit_np(posix_spawn_file_actions_t *actions, int fd);
