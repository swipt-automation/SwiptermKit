#pragma once

#include "runner/runtime.h"

#include <spawn.h>

typedef struct {
    posix_spawn_file_actions_t actions;
    int dirfd;
    int *temporary;
    size_t count;
} darwin_spawn_files;

int darwin_spawn_files_open(const posix_spawn_file_actions_t *guest, darwin_spawn_files *files);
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
