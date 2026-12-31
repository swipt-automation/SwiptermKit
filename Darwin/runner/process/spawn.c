#include "runner/process/spawn.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/root.h"
#include "runner/filesystem/vfd.h"
#include "runner/process/executable.h"
#include "runner/process/limits.h"
#include "runner/sandbox/sandbox.h"
#include "runner/shim.h"
#include "runner/system/environment.h"
#include "shared/fs_client.h"
#include "shared/hold.h"
#include "shared/usage.h"

#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <paths.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef DARWIN_WORKER
#include "worker/process.h"
#include "worker/spawn.h"
#endif

#ifndef DARWIN_WORKER
static int export_states(const darwin_spawn_files *files, short flags, darwin_program *program) {
    size_t capacity = files ? files->file_count : DARWIN_MAX_FILES;
    if (!capacity) {
        return 0;
    }
    program->fds = malloc(capacity * sizeof(*program->fds));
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
#endif

static int run_program(const darwin_launch *request, bool replace, bool spawn, pid_t *pid,
                       const darwin_spawn_files *files, const posix_spawnattr_t *attributes) {
    int limited = replace ? 0 : darwin_process_limit_check();
    if (limited) {
        return limited;
    }
    darwin_slot *slot = replace ? darwin_self : darwin_slot_claim(&darwin_runtime, &request->cred);
    if (!slot) {
        return errno;
    }
    darwin_program previous = {};
    if (replace) {
        darwin_mutex_lock(&darwin_locks.exec);
        int error = darwin_program_read(&darwin_runtime, slot, &previous);
        if (error) {
            darwin_mutex_unlock(&darwin_locks.exec);
            return error;
        }
#ifndef DARWIN_WORKER
        darwin_usage_count(darwin_runtime.registry, getpid());
#endif
    }
    darwin_program program = request->program;
#ifndef DARWIN_WORKER
    short spawn_flags = 0;
    if (attributes) {
        posix_spawnattr_getflags(attributes, &spawn_flags);
    }
    int error = spawn ? darwin_vfd_export_spawn(files, spawn_flags, &program.transfer)
                      : darwin_vfd_export_transfer(false, &program.transfer);
    program.fds = nullptr;
    program.fd_count = 0;
    error = error ?: export_states(files, spawn_flags, &program)
                  ?: darwin_program_write(&darwin_runtime, slot, &program);
    free(program.fds);
#else
    int error = darwin_program_write(&darwin_runtime, slot, &program);
#endif
    if (!error) {
        if (replace) {
            darwin_slot_write(slot, &request->cred);
        }
#ifndef DARWIN_WORKER
        sigset_t mask;
        if (spawn_flags & POSIX_SPAWN_SETSIGMASK) {
            posix_spawnattr_getsigmask(attributes, &mask);
        } else {
            pthread_sigmask(SIG_SETMASK, nullptr, &mask);
            const sigset_t *held = darwin_hold_mask();
            mask = held ? *held : mask;
        }
        char index[16], blocked[16];
        snprintf(index, sizeof(index), "%d", darwin_slot_index(&darwin_runtime, slot));
        snprintf(blocked, sizeof(blocked), "%u", mask);
        char *argv[] = {(char *)darwin_runtime.runner_path, (char *)darwin_runtime.run_path, index, blocked, nullptr};
#endif
        darwin_mutex_lock(&darwin_locks.fd);
        if (spawn) {
            pid_t child;
            slot->max_files = darwin_self->max_files;
            pid_t previous_responsible = slot->responsible;
            if (attributes && darwin_spawn_disclaims(attributes)) {
                slot->responsible = 0;
            } else if (!replace) {
                slot->responsible = darwin_responsible_pid(darwin_self);
            }
            if (!replace) {
                slot->quarantine = darwin_self->quarantine;
                slot->priority = darwin_self->priority;
                slot->service = (bool)darwin_self->service;
                slot->process_limits[0] = (uint32_t)darwin_self->process_limits[0];
                slot->process_limits[1] = (uint32_t)darwin_self->process_limits[1];
            }
#ifdef DARWIN_WORKER
            darwin_mutex_unlock(&darwin_locks.fd);
            error = replace ? worker_spawn_replace(files, attributes, &request->program.jit)
                            : worker_spawn(slot, files, attributes, &request->program.jit, &child);
            darwin_mutex_lock(&darwin_locks.fd);
#else
            error = posix_spawn(&child, argv[0], files->actions ? &files->actions : nullptr, attributes, argv,
                                darwin_host_env);
#endif
            if (error && replace) {
                slot->responsible = previous_responsible;
            }
            darwin_mutex_unlock(&darwin_locks.fd);
            if (!error) {
#ifndef DARWIN_WORKER
                error = darwin_slot_publish(slot, child);
#endif
                if (!error && pid) {
                    *pid = child;
                }
            }
        } else {
#ifdef DARWIN_WORKER
            darwin_mutex_unlock(&darwin_locks.fd);
            error = worker_exec(&request->program.jit);
#else
            execve(argv[0], argv, darwin_host_env);
            error = errno;
            darwin_mutex_unlock(&darwin_locks.fd);
#endif
        }
        if (replace) {
            darwin_slot_write(slot, darwin_cred_current());
            darwin_program_write(&darwin_runtime, slot, &previous);
        }
    }
    if (error) {
        fs_transfer_abort(program.transfer);
    }
    if (replace) {
        darwin_program_free(&previous);
        darwin_mutex_unlock(&darwin_locks.exec);
    } else if (error) {
        darwin_slot_release(slot);
    }
    return error;
}

static const char *search_path(void) {
    const char *path = getenv("PATH");
    return path ? path : _PATH_DEFPATH;
}

static int spawn_process(pid_t *pid, const char *file, const posix_spawn_file_actions_t *actions,
                         const posix_spawnattr_t *attributes, char *const argv[], char *const envp[],
                         const char *path) {
    short flags = 0;
    if (attributes) {
        int error = posix_spawnattr_getflags(attributes, &flags);
        if (error) {
            return error;
        }
    }
    char **variables = nullptr;
    if (envp == *_NSGetEnviron()) {
        envp = variables = darwin_environment_copy();
        if (!variables) {
            return ENOMEM;
        }
    }
    darwin_spawn_files files;
    int error = darwin_spawn_files_open(actions, flags, &files);
    if (!error) {
        darwin_launch request = {.cred = *darwin_cred_current(),
                                 .program = {.argv = (char **)argv,
                                             .envp = (char **)envp,
                                             .sandbox = (char *)darwin_sandbox_profile(),
                                             .root = (char *)darwin_root()}};
        if (flags & POSIX_SPAWN_RESETIDS) {
            request.cred.uid = request.cred.ruid;
            request.cred.groups[0] = request.cred.rgid;
        }
        error = darwin_executable_find(&request, files.dirfd, file, path);
        if (!error) {
            error = run_program(&request, flags & POSIX_SPAWN_SETEXEC, true, pid, &files, attributes);
        }
        free(request.arguments);
    }
    darwin_spawn_files_close(&files);
    free(variables);
    return error;
}

int shim_posix_spawn(pid_t *pid, const char *file, const posix_spawn_file_actions_t *actions,
                     const posix_spawnattr_t *attributes, char *const argv[], char *const envp[]) {
    int saved = errno;
    int error = spawn_process(pid, file, actions, attributes, argv, envp, nullptr);
    errno = saved;
    return error;
}
DARWIN_SHIM(posix_spawn)

static int shim_posix_spawnp(pid_t *pid, const char *file, const posix_spawn_file_actions_t *actions,
                             const posix_spawnattr_t *attributes, char *const argv[], char *const envp[]) {
    int saved = errno;
    int error = spawn_process(pid, file, actions, attributes, argv, envp, search_path());
    errno = saved;
    return error;
}
DARWIN_SHIM(posix_spawnp)

static int exec_process(const char *file, char *const argv[], char *const envp[], const char *path) {
    darwin_launch request = {.cred = *darwin_cred_current(),
                             .program = {.argv = (char **)argv,
                                         .envp = (char **)envp,
                                         .sandbox = (char *)darwin_sandbox_profile(),
                                         .root = (char *)darwin_root()}};
    int error = darwin_executable_find(&request, AT_FDCWD, file, path);
    if (!error) {
        error = run_program(&request, true, false, nullptr, nullptr, nullptr);
    }
    free(request.arguments);
    errno = error;
    return -1;
}

static int exec_inheriting(const char *file, char *const argv[], const char *path) {
    char **variables = darwin_environment_copy();
    if (!variables) {
        errno = ENOMEM;
        return -1;
    }
    exec_process(file, argv, variables, path);
    int error = errno;
    free(variables);
    errno = error;
    return -1;
}

static int shim_execve(const char *file, char *const argv[], char *const envp[]) {
    return envp == *_NSGetEnviron() ? exec_inheriting(file, argv, nullptr) : exec_process(file, argv, envp, nullptr);
}
DARWIN_SHIM(execve)

static int shim_execv(const char *file, char *const argv[]) {
    return exec_inheriting(file, argv, nullptr);
}
DARWIN_SHIM(execv)

static int shim_execvp(const char *file, char *const argv[]) {
    return exec_inheriting(file, argv, search_path());
}
DARWIN_SHIM(execvp)

static int shim_execvP(const char *file, const char *path, char *const argv[]) {
    return exec_inheriting(file, argv, path);
}
DARWIN_SHIM(execvP)

static int exec_list(const char *file, const char *first, va_list args, bool environment, const char *path) {
    va_list count_args;
    va_copy(count_args, args);
    size_t count = 0;
    for (const char *s = first; s; s = va_arg(count_args, const char *)) {
        count++;
    }
    va_end(count_args);
    char **argv = malloc((count + 1) * sizeof(char *));
    if (!argv) {
        return -1;
    }
    argv[0] = (char *)first;
    for (size_t i = 1; i <= count; i++) {
        argv[i] = va_arg(args, char *);
    }
    if (environment) {
        shim_execve(file, argv, va_arg(args, char **));
    } else {
        exec_inheriting(file, argv, path);
    }
    int error = errno;
    free(argv);
    errno = error;
    return -1;
}

static int shim_execl(const char *file, const char *first, ...) {
    va_list args;
    va_start(args, first);
    int result = exec_list(file, first, args, false, nullptr);
    va_end(args);
    return result;
}
DARWIN_SHIM(execl)

static int shim_execle(const char *file, const char *first, ...) {
    va_list args;
    va_start(args, first);
    int result = exec_list(file, first, args, true, nullptr);
    va_end(args);
    return result;
}
DARWIN_SHIM(execle)

static int shim_execlp(const char *file, const char *first, ...) {
    va_list args;
    va_start(args, first);
    int result = exec_list(file, first, args, false, search_path());
    va_end(args);
    return result;
}
DARWIN_SHIM(execlp)
