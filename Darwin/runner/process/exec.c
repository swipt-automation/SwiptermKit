#include "runner/process/spawn.h"
#include "runner/shim.h"
#include "runner/system/environment.h"
#include "shared/allocation.h"
#include "shared/host_call.h"

#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <paths.h>
#include <pthread/spawn.h>
#include <stdarg.h>
#include <stdlib.h>
#ifdef DARWIN_WORKER
#include "worker/loop.h"
#endif

static const char *search_path(void) {
    const char *path = getenv("PATH");
    return path ? path : _PATH_DEFPATH;
}

static int read_attributes(const posix_spawnattr_t *attributes, darwin_spawn_request *request) {
    if (!attributes) {
        return 0;
    }
    short flags;
    int error = posix_spawnattr_getflags(attributes, &flags);
    request->flags = flags;
    request->disclaims = darwin_spawn_disclaims(attributes);
    if (!error && (flags & POSIX_SPAWN_SETSIGMASK)) {
        error = posix_spawnattr_getsigmask(attributes, &request->mask);
    }
#ifdef DARWIN_WORKER
    if (!error && (flags & POSIX_SPAWN_SETPGROUP)) {
        error = posix_spawnattr_getpgroup(attributes, &request->group);
    }
    if (!error && (flags & POSIX_SPAWN_SETSIGDEF)) {
        error = posix_spawnattr_getsigdefault(attributes, &request->defaults);
    }
    if (!error) {
        error = posix_spawnattr_get_qos_class_np(attributes, &request->qos_clamp);
    }
#else
    request->attributes = attributes;
#endif
    return error;
}

static int launch(const darwin_spawn_request *request, darwin_spawn_files *files, pid_t *process) {
    darwin_launch launch = {};
    int error = darwin_launch_open(&launch, files, request)
                    ?: darwin_executable_find(&launch, files ? files->dirfd : AT_FDCWD, launch.file, launch.path)
                    ?: darwin_launch_start(&launch, files, request, process);
#ifdef DARWIN_WORKER
    if (!error && darwin_spawn_replaces(request, files)) {
        loop_continue(LOOP_REPLACE);
    }
#endif
    darwin_launch_close(&launch, files);
    return error;
}

static int spawn_process(pid_t *pid, const char *file, const posix_spawn_file_actions_t *actions,
                         const posix_spawnattr_t *attributes, char *const argv[], char *const envp[],
                         const char *path) {
    darwin_spawn_request request = {.file = file, .path = path, .argv = argv, .envp = envp, .actions = actions};
    int error = HOST_CALL(read_attributes(attributes, &request));
    if (!error) {
        char **variables = nullptr;
        if (envp == *_NSGetEnviron()) {
            HOST_CALL((request.envp = variables = darwin_environment_copy()) ? 0 : -1);
        }
        error =
            request.envp || !envp ? HOST_CALL(launch(&request, &(darwin_spawn_files){.dirfd = AT_FDCWD}, pid)) : ENOMEM;
        HOST_CALL((runtime_free(variables), 0));
    }
    return error;
}

int shim_posix_spawn(pid_t *pid, const char *file, const posix_spawn_file_actions_t *actions,
                     const posix_spawnattr_t *attributes, char *const argv[], char *const envp[]) {
    return spawn_process(pid, file, actions, attributes, argv, envp, nullptr);
}
DARWIN_SHIM(posix_spawn)

static int shim_posix_spawnp(pid_t *pid, const char *file, const posix_spawn_file_actions_t *actions,
                             const posix_spawnattr_t *attributes, char *const argv[], char *const envp[]) {
    return spawn_process(pid, file, actions, attributes, argv, envp, search_path());
}
DARWIN_SHIM(posix_spawnp)

static int exec_with(const char *file, char *const argv[], char *const envp[], const char *path) {
    return shim_fail(
        launch(&(darwin_spawn_request){.file = file, .path = path, .argv = argv, .envp = envp}, nullptr, nullptr));
}

static int exec_inheriting(const char *file, char *const argv[], const char *path) {
    char **variables = darwin_environment_copy();
    if (!variables) {
        return shim_fail(ENOMEM);
    }
    exec_with(file, argv, variables, path);
    int error = errno;
    runtime_free(variables);
    return shim_fail(error);
}

static int shim_execve(const char *file, char *const argv[], char *const envp[]) {
    return envp == *_NSGetEnviron() ? exec_inheriting(file, argv, nullptr) : exec_with(file, argv, envp, nullptr);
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
    char **argv = runtime_malloc((count + 1) * sizeof(char *));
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
    runtime_free(argv);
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
