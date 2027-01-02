#pragma once

#include "runner/process/executable.h"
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
#ifdef DARWIN_WORKER
    const struct spawn_actions *actions;
#else
    // Null when there are none.
    void *actions;
#endif
    int dirfd;
    int *temporary;
    size_t count;
} darwin_spawn_files;

// Fails where XNU does, and changes no descriptor of this process.
int darwin_spawn_files_open(const posix_spawn_file_actions_t *guest, short flags, darwin_spawn_files *files);
#ifdef DARWIN_WORKER
// Does to this process what was opened with POSIX_SPAWN_SETEXEC, except for the working directory.
int darwin_spawn_files_apply(const darwin_spawn_files *files, short flags);
#endif
void darwin_spawn_files_close(darwin_spawn_files *files);

// What the program asks for, by its own pointers.
typedef struct {
    const char *file;
    // Where to look for a file without a slash, or null.
    const char *path;
    char *const *argv;
    char *const *envp;
    const posix_spawn_file_actions_t *actions;
    // The rest is what posix_spawnattr_t holds.
    short flags;
    bool disclaims;
    sigset_t mask;
#ifdef DARWIN_WORKER
    pid_t group;
    sigset_t defaults;
    qos_class_t qos_clamp;
#else
    const posix_spawnattr_t *attributes;
#endif
} darwin_spawn_request;

static inline bool darwin_spawn_replaces(const darwin_spawn_request *request, const darwin_spawn_files *files) {
    return !files || (request->flags & POSIX_SPAWN_SETEXEC);
}

// Each returns an errno value. `files` is null for execve(2), whose program gets the descriptors of the calling one.
//
// Copies what the program passed and opens the files. Between the two, the caller looks for the executable.
int darwin_launch_open(darwin_launch *launch, darwin_spawn_files *files, const darwin_spawn_request *request);
// Starts the program. One that replaces the calling one leaves the rest to the caller in a worker if this returns 0.
int darwin_launch_start(const darwin_launch *launch, const darwin_spawn_files *files,
                        const darwin_spawn_request *request, pid_t *process);
void darwin_launch_close(darwin_launch *launch, darwin_spawn_files *files);

// Gives a new process what it has from the calling one.
void darwin_slot_inherit(darwin_slot *slot);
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
