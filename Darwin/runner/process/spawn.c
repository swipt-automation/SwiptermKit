#include "runner/process/spawn.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/root.h"
#include "runner/filesystem/vfd.h"
#include "runner/kernel.h"
#include "runner/process/executable.h"
#include "runner/process/limits.h"
#include "runner/sandbox/sandbox.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/copy.h"
#include "shared/fs_client.h"
#include "shared/gate.h"
#include "shared/usage.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#ifdef DARWIN_WORKER
#include "worker/process.h"
#include "worker/spawn.h"
#endif

pid_t darwin_responsible_pid(const darwin_slot *slot) {
    pid_t responsible = slot->responsible;
    return responsible > 0 ? responsible : slot->pid;
}
DARWIN_ENTRY(darwin_responsible_pid)

void darwin_slot_inherit(darwin_slot *slot) {
    slot->max_files = darwin_self->max_files;
    slot->responsible = darwin_responsible_pid(darwin_self);
    slot->quarantine = darwin_self->quarantine;
    slot->priority = darwin_self->priority;
    slot->service = (bool)darwin_self->service;
    slot->process_limits[0] = (uint32_t)darwin_self->process_limits[0];
    slot->process_limits[1] = (uint32_t)darwin_self->process_limits[1];
}

#ifndef DARWIN_WORKER
static int export_states(const darwin_spawn_files *files, short flags, darwin_program *program) {
    size_t capacity = files ? files->file_count : DARWIN_MAX_FILES;
    if (!capacity) {
        return 0;
    }
    program->fds = runtime_malloc(capacity * sizeof(*program->fds));
    if (!program->fds) {
        return ENOMEM;
    }
    if (!files) {
        uint32_t count = darwin_fd_states_collect(program->fds);
        for (uint32_t i = 0; i < count; ++i) {
            if (!(program->fds[i].fd_flags & FD_CLOEXEC)) {
                program->fds[program->fd_count++] = program->fds[i];
            }
        }
        return 0;
    }
    for (size_t i = 0; i < files->file_count; ++i) {
        const darwin_spawn_file *file = &files->files[i];
        if (darwin_spawn_file_passes(file, flags) && !darwin_vfd_is_virtual(file->source)) {
            program->fds[program->fd_count++] =
                (launch_fd){.fd = file->target, .state = darwin_fd_state_export(file->source)};
        }
    }
    return 0;
}

// Runs with signals blocked. Without files, the program replaces the calling one and gets its descriptors.
static int start(const darwin_spawn_request *request, const darwin_launch *launch, darwin_slot *slot,
                 const darwin_spawn_files *files, sigset_t mask, pid_t *process) {
    darwin_program program = launch->program;
    int error = files ? darwin_vfd_export_spawn(files, request->flags, &program.transfer)
                      : darwin_vfd_export_transfer(false, &program.transfer);
    error = error ?: export_states(files, request->flags, &program)
                  ?: darwin_program_write(&darwin_runtime, slot, &program);
    runtime_free(program.fds);
    if (!error) {
        char index[16], blocked[16];
        snprintf(index, sizeof(index), "%d", darwin_slot_index(&darwin_runtime, slot));
        snprintf(blocked, sizeof(blocked), "%u", request->flags & POSIX_SPAWN_SETSIGMASK ? request->mask : mask);
        char *argv[] = {(char *)darwin_runtime.runner_path, (char *)darwin_runtime.run_path, index, blocked, nullptr};
        // The new process gets the descriptors as they are now.
        os_unfair_lock_lock(&darwin_kernel_locks.fd);
        if (files) {
            posix_spawn_file_actions_t actions = files->actions;
            error =
                posix_spawn(process, argv[0], actions ? &actions : nullptr, request->attributes, argv, darwin_host_env);
        } else {
            execve(argv[0], argv, darwin_host_env);
            error = errno;
        }
        os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    }
    if (error) {
        fs_transfer_abort(program.transfer);
    }
    return error;
}
#endif

static int start_process(const darwin_spawn_request *request, const darwin_launch *launch,
                         const darwin_spawn_files *files, sigset_t mask, pid_t *process) {
#ifdef DARWIN_WORKER
    (void)mask;
#endif
    int error = darwin_process_limit_check();
    if (error) {
        return error;
    }
    darwin_slot *slot = darwin_slot_claim(&darwin_runtime, &launch->cred);
    if (!slot) {
        return errno;
    }
    darwin_slot_inherit(slot);
    if (request->disclaims) {
        slot->responsible = 0;
    }
#ifdef DARWIN_WORKER
    error = darwin_program_write(&darwin_runtime, slot, &launch->program)
                ?: worker_spawn(slot, request, files, &launch->program.jit, process);
#else
    error = start(request, launch, slot, files, mask, process);
#endif
    if (error) {
        darwin_slot_release(slot);
        return error;
    }
#ifndef DARWIN_WORKER
    error = darwin_slot_publish(slot, *process);
#endif
    return error;
}

// Only returns 0 in a worker that goes on with the new program. Until then no other thread changes what the process is.
static int replace_process(const darwin_spawn_request *request, const darwin_launch *launch,
                           const darwin_spawn_files *files, sigset_t mask) {
#ifdef DARWIN_WORKER
    (void)mask;
    const bool stays = worker_replace_begin(request, files, &launch->program.jit);
#else
    darwin_gates_close(false);
#endif
    pid_t responsible = darwin_self->responsible;
    darwin_program previous = {};
    int error = darwin_program_read(&darwin_runtime, darwin_self, &previous);
    if (!error) {
        if (request->disclaims) {
            darwin_self->responsible = 0;
        }
        darwin_slot_write(darwin_self, &launch->cred);
#ifdef DARWIN_WORKER
        error = darwin_program_write(&darwin_runtime, darwin_self, &launch->program)
                    ?: worker_replace(request, files, &launch->program.jit, stays);
        if (!error) {
            darwin_program_free(&previous);
            return 0;
        }
#else
        darwin_usage_count(darwin_runtime.registry, getpid());
        darwin_gate_repost();
        pid_t process;
        error = start(request, launch, darwin_self, files, mask, &process);
#endif
        darwin_self->responsible = responsible;
        darwin_slot_write(darwin_self, darwin_cred_current());
        darwin_program_write(&darwin_runtime, darwin_self, &previous);
        darwin_program_free(&previous);
    }
#ifdef DARWIN_WORKER
    worker_replace_failed(stays);
#else
    darwin_gates_open();
#endif
    return error;
}

static void free_vector(char **vector) {
    for (size_t index = 0; vector && vector[index]; ++index) {
        runtime_free(vector[index]);
    }
    runtime_free(vector);
}

// XNU takes null for no strings.
static char **copy_vector(char *const *user) {
    size_t count = 0;
    char *string = nullptr;
    bool copied = true;
    while (user && (copied = copyin(&user[count], &string, sizeof(string))) && string) {
        ++count;
    }
    if (!copied) {
        return nullptr;
    }
    char **vector = runtime_calloc(count + 1, sizeof(*vector));
    if (!vector) {
        errno = ENOMEM;
        return nullptr;
    }
    for (size_t index = 0; index < count; ++index) {
        if (!copyin(&user[index], &string, sizeof(string)) || !(vector[index] = copyin_text(string))) {
            int error = errno;
            free_vector(vector);
            errno = error;
            return nullptr;
        }
    }
    return vector;
}

int darwin_launch_open(darwin_launch *launch, darwin_spawn_files *files, const darwin_spawn_request *request) {
    launch->cred = *darwin_cred_current();
    if (!(launch->file = copyin_text(request->file)) ||
        (request->path && !(launch->path = copyin_text(request->path))) ||
        !(launch->argv = copy_vector(request->argv)) || !(launch->envp = copy_vector(request->envp))) {
        return errno;
    }
    launch->program = (darwin_program){.argv = launch->argv,
                                       .envp = launch->envp,
                                       .sandbox = (char *)darwin_sandbox_profile(),
                                       .root = (char *)darwin_root()};
    if (request->flags & POSIX_SPAWN_RESETIDS) {
        launch->cred.uid = launch->cred.ruid;
        launch->cred.groups[0] = launch->cred.rgid;
    }
    return files ? darwin_spawn_files_open(request->actions, request->flags, files) : 0;
}
DARWIN_ENTRY(darwin_launch_open)

int darwin_launch_start(const darwin_launch *launch, const darwin_spawn_files *files,
                        const darwin_spawn_request *request, pid_t *process) {
    // Those that come from here on are for the new program, or wait until it did not start.
    sigset_t mask;
    darwin_gate_mask(SIG_SETMASK, &(sigset_t){~DARWIN_SYNCHRONOUS}, &mask);
    if (darwin_spawn_replaces(request, files)) {
        int error = replace_process(request, launch, files, mask);
        if (error) {
            darwin_gate_mask(SIG_SETMASK, &mask, nullptr);
        }
        return error;
    }
    pid_t started;
    int error = start_process(request, launch, files, mask, &started);
    darwin_gate_mask(SIG_SETMASK, &mask, nullptr);
    if (!error && process && !copyout(&started, process, sizeof(started))) {
        return EFAULT;
    }
    return error;
}
DARWIN_ENTRY(darwin_launch_start)

void darwin_launch_close(darwin_launch *launch, darwin_spawn_files *files) {
    if (files) {
        darwin_spawn_files_close(files);
    }
    runtime_free(launch->arguments);
    free_vector(launch->envp);
    free_vector(launch->argv);
    runtime_free(launch->path);
    runtime_free(launch->file);
}
DARWIN_ENTRY(darwin_launch_close)
