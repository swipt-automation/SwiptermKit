#include "darwin_internal.h"

#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <paths.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wordexp.h>

extern char *_PathLocale;
extern int spawn_addfchdir(posix_spawn_file_actions_t *, int) __asm__("_posix_spawn_file_actions_addfchdir_np");

typedef struct {
    darwin_cred cred;
    darwin_program program;
    char executable[DARWIN_PATH_MAX];
    char candidate[DARWIN_PATH_MAX];
    char script[DARWIN_PATH_MAX];
    char line[DARWIN_PATH_MAX];
    char **arguments;
} launch;

static int script_arguments(launch *request, const char *path, bool shebang) {
    char *argument = nullptr;
    char *interpreter = "/bin/sh";
    if (shebang) {
        char *line = request->line + 2;
        line[strcspn(line, "\r\n")] = 0;
        interpreter = line + strspn(line, " \t");
        if (!*interpreter) {
            return ENOEXEC;
        }
        char *end = interpreter + strcspn(interpreter, " \t");
        if (*end) {
            *end++ = 0;
            end += strspn(end, " \t");
            size_t n = strlen(end);
            while (n && (end[n - 1] == ' ' || end[n - 1] == '\t')) {
                end[--n] = 0;
            }
            if (n) {
                argument = end;
            }
        }
    }
    char **argv = request->program.argv;
    size_t count = 0;
    while (argv && argv[count]) {
        count++;
    }
    char **args = calloc(count + 4, sizeof(char *));
    if (!args) {
        return ENOMEM;
    }
    size_t i = 0;
    args[i++] = interpreter;
    if (argument) {
        args[i++] = argument;
    }
    strlcpy(request->script, path, sizeof(request->script));
    args[i++] = request->script;
    if (count > 1) {
        memcpy(&args[i], &argv[1], (count - 1) * sizeof(char *));
    }
    request->arguments = request->program.argv = args;
    return 0;
}

static int executable_at(launch *request, int dirfd, const char *path, bool shell) {
    if (*path == '\0') {
        return ENOENT;
    }
    DARWIN_NODE(node);
    for (;;) {
        if (!darwin_node_resolve_at(dirfd, path, true, &node)) {
            return errno;
        }
        struct stat status;
        if (darwin_node_stat(&node, &status) != 0) {
            return errno;
        }
        darwin_attr attr = {.uid = status.st_uid, .gid = status.st_gid, .mode = status.st_mode};
        if (!S_ISREG(attr.mode) || !darwin_cred_permits(&request->cred, &attr, X_OK, true)) {
            return EACCES;
        }
        if (node.mount->options.flags & MNT_NOSUID) {
            attr.mode &= ~(S_ISUID | S_ISGID);
        }
        bool proxy;
        int error = darwin_command_lookup(&darwin_runtime, node.guest, &proxy);
        if (error) {
            return error;
        }
        if (!proxy) {
            int fd = darwin_node_open_host(&node, O_RDONLY | O_CLOEXEC);
            if (fd < 0) {
                return errno;
            }
            alignas(8) char page[DARWIN_PAGE_SIZE];
            ssize_t length = pread(fd, page, sizeof(page), 0);
            if (length < 0) {
                error = errno;
                close(fd);
                return error;
            }
            bool shebang = !request->arguments && length >= 2 && page[0] == '#' && page[1] == '!';
            error = shebang ? 0 : darwin_check_executable(fd, page, length, status.st_size);
            close(fd);
            if (shebang || (shell && !request->arguments && error == ENOEXEC && !memchr(page, 0, length))) {
                size_t size = (size_t)length < sizeof(request->line) ? (size_t)length : sizeof(request->line) - 1;
                memcpy(request->line, page, size);
                request->line[size] = 0;
                error = script_arguments(request, path, shebang);
                if (error) {
                    return error;
                }
                path = request->arguments[0];
                continue;
            }
            if (error) {
                return error;
            }
        }
        strlcpy(request->executable, node.guest, sizeof(request->executable));
        request->program.path = request->executable;
        request->program.exec_path = (char *)path;
        request->program.proxy = proxy;
        request->program.prepared = true;
        darwin_cred_exec(&request->cred, &attr);
        return 0;
    }
}

static int find_executable(launch *request, int dirfd, const char *file, const char *path) {
    if (!path || strchr(file, '/') || !*file) {
        return executable_at(request, dirfd, file, path != nullptr);
    }
    int failure = ENOENT;
    for (;;) {
        size_t length = strcspn(path, ":");
        if (length < sizeof(request->candidate) &&
            snprintf(request->candidate, sizeof(request->candidate), "%.*s%s%s", (int)length, path,
                     length ? "/" : "", file) < (int)sizeof(request->candidate)) {
            int error = executable_at(request, dirfd, request->candidate, true);
            if (request->arguments || (error != ENOENT && error != ENOTDIR && error != EACCES)) {
                return error;
            }
            if (error == EACCES) {
                failure = EACCES;
            }
        }
        if (path[length] == 0) {
            return failure;
        }
        path += length + 1;
    }
}

int darwin_process_prepare(darwin_program *program) {
    launch request = {.cred = *darwin_cred_current(), .program = *program};
    int error = executable_at(&request, AT_FDCWD, program->path, false);
    if (!error) {
        error = darwin_program_write(&darwin_runtime, darwin_self, &request.program);
    }
    if (!error) {
        darwin_cred_set(&request.cred);
        darwin_program_free(program);
        error = darwin_program_read(&darwin_runtime, darwin_self, program);
    }
    free(request.arguments);
    return error;
}

struct darwin_runtime_locks darwin_locks = {
    .host_library = PTHREAD_MUTEX_INITIALIZER,
    .route = PTHREAD_MUTEX_INITIALIZER,
    .images = PTHREAD_MUTEX_INITIALIZER,
    .missing = PTHREAD_MUTEX_INITIALIZER,
    .xpc = PTHREAD_MUTEX_INITIALIZER,
    .bundles = PTHREAD_MUTEX_INITIALIZER,
    .command = PTHREAD_MUTEX_INITIALIZER,
    .exec = PTHREAD_MUTEX_INITIALIZER,
    .fd = PTHREAD_MUTEX_INITIALIZER,
};

static pthread_mutex_t popen_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t *const fork_locks[] = {
    &darwin_locks.host_library,
    &darwin_locks.route,
    &darwin_locks.missing,
    &darwin_locks.exec,
    &popen_lock,
    &darwin_locks.command,
    &darwin_locks.xpc,
    &darwin_locks.bundles,
    &darwin_runtime.directory_lock,
    &darwin_locks.images,
};

static int fork_barrier[2];

static void fork_prepare(void) {
    darwin_loader_lock();
    for (size_t i = 0; i < sizeof(fork_locks) / sizeof(*fork_locks); ++i) {
        pthread_mutex_lock(fork_locks[i]);
    }
    darwin_mounts_lock();
    pthread_mutex_lock(&darwin_locks.fd);
    if (pipe(fork_barrier) < 0) {
        fork_barrier[0] = -1;
    }
}

static void fork_unlock(bool child) {
    // The parent's registry slot can be reused as soon as it exits. Keep it live until the child publishes its own.
    if (fork_barrier[0] >= 0) {
        int saved = errno;
        close(fork_barrier[1]);
        if (!child) {
            char byte;
            while (read(fork_barrier[0], &byte, 1) < 0 && errno == EINTR) {
            }
        }
        close(fork_barrier[0]);
        errno = saved;
    }
    pthread_mutex_unlock(&darwin_locks.fd);
    darwin_mounts_unlock(child);
    for (size_t i = sizeof(fork_locks) / sizeof(*fork_locks); i > 0; --i) {
        pthread_mutex_unlock(fork_locks[i - 1]);
    }
    darwin_loader_unlock();
}

static void fork_parent(void) {
    fork_unlock(false);
}

// A zero responsible pid makes the process its own responsible process.
// Keep spawn attributes local to the guest. The host must still attribute
// every runner process to the application that started the container.
typedef struct disclaimer {
    posix_spawnattr_t attributes;
    struct disclaimer *next;
} disclaimer;

static disclaimer *disclaimers;

// Protected by the same lock as posix_spawn and the fork handlers.
static disclaimer **find_disclaimer(const posix_spawnattr_t *attributes) {
    disclaimer **entry = &disclaimers;
    while (*entry && (*entry)->attributes != *attributes) {
        entry = &(*entry)->next;
    }
    return entry;
}

static int shim_responsibility_spawnattrs_setdisclaim(posix_spawnattr_t *attributes, int enabled) {
    if (!attributes || !*attributes) {
        return EINVAL;
    }
    int error = 0;
    pthread_mutex_lock(&darwin_locks.fd);
    disclaimer **entry = find_disclaimer(attributes);
    if (enabled && !*entry) {
        *entry = calloc(1, sizeof(**entry));
        if (*entry) {
            (*entry)->attributes = *attributes;
        } else {
            error = ENOMEM;
        }
    } else if (!enabled && *entry) {
        disclaimer *old = *entry;
        *entry = old->next;
        free(old);
    }
    pthread_mutex_unlock(&darwin_locks.fd);
    return error;
}
DARWIN_SHIM(responsibility_spawnattrs_setdisclaim)

static int shim_posix_spawnattr_destroy(posix_spawnattr_t *attributes) {
    shim_responsibility_spawnattrs_setdisclaim(attributes, 0);
    return posix_spawnattr_destroy(attributes);
}
DARWIN_SHIM(posix_spawnattr_destroy)

static pid_t responsible_pid(const darwin_slot *slot) {
    pid_t responsible = slot->responsible;
    return responsible > 0 ? responsible : slot->pid;
}

static pid_t shim_responsibility_get_responsible_for_pid(pid_t pid) {
    darwin_slot *slot = darwin_member(darwin_runtime.registry, pid);
    if (!slot) {
        errno = ESRCH;
        return -1;
    }
    return responsible_pid(slot);
}
DARWIN_SHIM(responsibility_get_responsible_for_pid)

static int shim_responsibility_set_caller_responsible_for_self(void) {
    darwin_self->responsible = 0;
    return 0;
}
DARWIN_SHIM(responsibility_set_caller_responsible_for_self)

static void fork_child(void) {
    darwin_slot *slot = darwin_slot_claim(&darwin_runtime, darwin_cred_current());
    if (!slot || darwin_program_link(&darwin_runtime, darwin_self, slot)) {
        _exit(127);
    }
    slot->max_files = darwin_self->max_files;
    slot->responsible = responsible_pid(darwin_self);
    slot->quarantine = darwin_self->quarantine;
    slot->dyld_info = darwin_self->dyld_info;
    darwin_self = slot;
    if (darwin_slot_publish(slot, getpid())) {
        _exit(127);
    }
    fork_unlock(true);
}

static const char *guest_env(const char *key) {
    size_t length = strlen(key);
    for (char **entry = darwin_guest.envp; entry && *entry; ++entry) {
        if (strncmp(*entry, key, length) == 0 && (*entry)[length] == '=') {
            return *entry + length + 1;
        }
    }
    return nullptr;
}

int darwin_process_init(void) {
    const char *locale = darwin_cred_current()->sugid ? nullptr : guest_env("PATH_LOCALE");
    if (!locale || !*locale) {
        locale = _PATH_LOCALE;
    }
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (darwin_node_resolve_at(AT_FDCWD, locale, true, &node) && node.exists &&
        darwin_node_host_path(&node, host) == 0 && strlen(host) + 64 < sizeof(host)) {
        _PathLocale = strdup(host);
    }
    return pthread_atfork(fork_prepare, fork_parent, fork_child);
}

DARWIN_SHIM_AS(__fork, fork)
DARWIN_SHIM_AS(vfork, fork)

static int shim_daemon(int keep_directory, int keep_descriptors) {
    struct sigaction ignore = {.sa_handler = SIG_IGN}, previous;
    if (sigaction(SIGHUP, &ignore, &previous)) {
        return -1;
    }
    pid_t pid = fork();
    if (pid > 0) {
        _exit(0);
    }
    int error = pid < 0 || setsid() < 0 ? errno : 0;
    sigaction(SIGHUP, &previous, nullptr);
    if (error) {
        errno = error;
        return -1;
    }
    if (!keep_directory && shim_chdir("/")) {
        return -1;
    }
    if (!keep_descriptors) {
        int fd = open("/dev/null", O_RDWR);
        if (fd < 0) {
            return -1;
        }
        for (int i = 0; i <= STDERR_FILENO; i++) {
            if (dup2(fd, i) < 0) {
                error = errno;
                break;
            }
        }
        if (fd > STDERR_FILENO) {
            close(fd);
        }
        if (error) {
            errno = error;
            return -1;
        }
    }
    return 0;
}
DARWIN_SHIM(daemon)

typedef struct {
    enum { ACTION_OPEN, ACTION_CLOSE, ACTION_DUP2, ACTION_INHERIT, ACTION_CHDIR, ACTION_FCHDIR } kind;
    int fd;
    int other;
    int flags;
    mode_t mode;
    char *path;
} spawn_action;

typedef struct {
    spawn_action *items;
    size_t count;
    size_t capacity;
} spawn_actions;

static int append_action(posix_spawn_file_actions_t *actions, spawn_action action) {
    if ((unsigned)action.fd >= OPEN_MAX || (unsigned)action.other >= OPEN_MAX ||
        !darwin_fd_public(action.fd) || !darwin_fd_public(action.other)) {
        return EBADF;
    }
    spawn_actions *list = *actions;
    if (list->count == list->capacity) {
        size_t capacity = list->capacity ? list->capacity * 2 : 4;
        spawn_action *items = realloc(list->items, capacity * sizeof(*items));
        if (!items) {
            return ENOMEM;
        }
        list->items = items;
        list->capacity = capacity;
    }
    if (action.path) {
        action.path = strdup(action.path);
        if (!action.path) {
            return ENOMEM;
        }
    }
    list->items[list->count++] = action;
    return 0;
}

static int shim_posix_spawn_file_actions_init(posix_spawn_file_actions_t *actions) {
    *actions = calloc(1, sizeof(spawn_actions));
    return *actions ? 0 : ENOMEM;
}
DARWIN_SHIM(posix_spawn_file_actions_init)

static int shim_posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *actions) {
    spawn_actions *list = *actions;
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i].path);
    }
    free(list->items);
    free(list);
    *actions = nullptr;
    return 0;
}
DARWIN_SHIM(posix_spawn_file_actions_destroy)

static int shim_posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *actions, int fd, const char *path,
                                                 int flags, mode_t mode) {
    return append_action(
        actions, (spawn_action){.kind = ACTION_OPEN, .fd = fd, .flags = flags, .mode = mode, .path = (char *)path});
}
DARWIN_SHIM(posix_spawn_file_actions_addopen)

static int shim_posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *actions, int fd) {
    return append_action(actions, (spawn_action){.kind = ACTION_CLOSE, .fd = fd});
}
DARWIN_SHIM(posix_spawn_file_actions_addclose)

static int shim_posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *actions, int fd, int other) {
    return append_action(actions, (spawn_action){.kind = ACTION_DUP2, .fd = fd, .other = other});
}
DARWIN_SHIM(posix_spawn_file_actions_adddup2)

static int shim_posix_spawn_file_actions_addinherit_np(posix_spawn_file_actions_t *actions, int fd) {
    return append_action(actions, (spawn_action){.kind = ACTION_INHERIT, .fd = fd});
}
DARWIN_SHIM(posix_spawn_file_actions_addinherit_np)

static int shim_posix_spawn_file_actions_addchdir(posix_spawn_file_actions_t *actions, const char *path) {
    return append_action(actions, (spawn_action){.kind = ACTION_CHDIR, .path = (char *)path});
}
DARWIN_SHIM(posix_spawn_file_actions_addchdir)
DARWIN_SHIM_AS(posix_spawn_file_actions_addchdir_np, shim_posix_spawn_file_actions_addchdir)

static int shim_posix_spawn_file_actions_addfchdir(posix_spawn_file_actions_t *actions, int fd) {
    return append_action(actions, (spawn_action){.kind = ACTION_FCHDIR, .fd = fd});
}
DARWIN_SHIM(posix_spawn_file_actions_addfchdir)
DARWIN_SHIM_AS(posix_spawn_file_actions_addfchdir_np, shim_posix_spawn_file_actions_addfchdir)

typedef struct {
    posix_spawn_file_actions_t actions;
    int dirfd;
    int *temporary;
    size_t count;
} spawn_files;

static int temporary_fd(const spawn_actions *list, int fd) {
    while (fd >= 0) {
        size_t i = 0;
        for (; i < list->count; ++i) {
            const spawn_action *action = &list->items[i];
            if ((action->kind != ACTION_CHDIR && action->fd == fd) ||
                (action->kind == ACTION_DUP2 && action->other == fd)) {
                break;
            }
        }
        if (i == list->count) {
            return fd;
        }
        int next = fcntl(fd, F_DUPFD_CLOEXEC, fd + 1);
        close(fd);
        fd = next;
    }
    return -1;
}

static int translate_actions(const spawn_actions *list, spawn_files *files) {
    if (!list || !list->count) {
        return 0;
    }
    int error = posix_spawn_file_actions_init(&files->actions);
    if (error) {
        return error;
    }
    files->temporary = malloc(list->count * sizeof(int));
    if (!files->temporary) {
        return ENOMEM;
    }
    for (size_t i = 0; i < list->count && !error; i++) {
        const spawn_action *action = &list->items[i];
        switch (action->kind) {
        case ACTION_CLOSE:
            error = posix_spawn_file_actions_addclose(&files->actions, action->fd);
            break;
        case ACTION_DUP2:
            error = posix_spawn_file_actions_adddup2(&files->actions, action->fd, action->other);
            break;
        case ACTION_INHERIT:
            error = posix_spawn_file_actions_addinherit_np(&files->actions, action->fd);
            break;
        case ACTION_FCHDIR:
            files->dirfd = action->fd;
            error = spawn_addfchdir(&files->actions, action->fd);
            break;
        case ACTION_CHDIR:
        case ACTION_OPEN: {
            bool directory = action->kind == ACTION_CHDIR;
            int flags = directory ? O_SEARCH : action->flags;
            int fd = darwin_open_at(files->dirfd, action->path, flags | O_CLOEXEC, action->mode);
            if ((fd = temporary_fd(list, fd)) < 0) {
                return errno;
            }
            files->temporary[files->count++] = fd;
            if (directory) {
                files->dirfd = fd;
                error = spawn_addfchdir(&files->actions, fd);
            } else {
                error = posix_spawn_file_actions_adddup2(&files->actions, fd, action->fd);
            }
            if (!error) {
                error = posix_spawn_file_actions_addclose(&files->actions, fd);
            }
            break;
        }
        }
    }
    return error;
}

static int run_program(const launch *request, bool replace, bool spawn, pid_t *pid,
                       const posix_spawn_file_actions_t *actions, const posix_spawnattr_t *attributes) {
    darwin_slot *slot = replace ? darwin_self : darwin_slot_claim(&darwin_runtime, &request->cred);
    if (!slot) {
        return errno;
    }
    darwin_program previous = {};
    if (replace) {
        pthread_mutex_lock(&darwin_locks.exec);
        int error = darwin_program_read(&darwin_runtime, slot, &previous);
        if (error) {
            pthread_mutex_unlock(&darwin_locks.exec);
            return error;
        }
    }
    int error = darwin_program_write(&darwin_runtime, slot, &request->program);
    if (!error) {
        if (replace) {
            darwin_slot_write(slot, &request->cred);
        }
        char index[16];
        snprintf(index, sizeof(index), "%d", darwin_slot_index(&darwin_runtime, slot));
        char *argv[] = {(char *)darwin_runtime.runner_path, (char *)darwin_runtime.run_path, index, nullptr};
        pthread_mutex_lock(&darwin_locks.fd);
        if (spawn) {
            pid_t child;
            slot->max_files = darwin_self->max_files;
            pid_t previous_responsible = slot->responsible;
            if (attributes && *find_disclaimer(attributes)) {
                slot->responsible = 0;
            } else if (!replace) {
                slot->responsible = responsible_pid(darwin_self);
            }
            if (!replace) {
                slot->quarantine = darwin_self->quarantine;
            }
            error = posix_spawn(&child, argv[0], actions, attributes, argv, darwin_host_env);
            if (error && replace) {
                slot->responsible = previous_responsible;
            }
            pthread_mutex_unlock(&darwin_locks.fd);
            if (!error) {
                error = darwin_slot_publish(slot, child);
                if (!error && pid) {
                    *pid = child;
                }
            }
        } else {
            execve(argv[0], argv, darwin_host_env);
            error = errno;
            pthread_mutex_unlock(&darwin_locks.fd);
        }
        if (replace) {
            darwin_slot_write(slot, darwin_cred_current());
            darwin_program_write(&darwin_runtime, slot, &previous);
        }
    }
    if (replace) {
        darwin_program_free(&previous);
        pthread_mutex_unlock(&darwin_locks.exec);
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
    spawn_files files = {.dirfd = AT_FDCWD};
    int error = translate_actions(actions ? *actions : nullptr, &files);
    if (!error) {
        launch request = {
            .cred = *darwin_cred_current(),
            .program = {.argv = (char **)argv, .envp = (char **)envp, .sandbox = (char *)darwin_sandbox_profile()}};
        if (flags & POSIX_SPAWN_RESETIDS) {
            request.cred.uid = request.cred.ruid;
            request.cred.groups[0] = request.cred.rgid;
        }
        error = find_executable(&request, files.dirfd, file, path);
        if (!error) {
            error = run_program(&request, flags & POSIX_SPAWN_SETEXEC, true, pid,
                                files.actions ? &files.actions : nullptr, attributes);
        }
        free(request.arguments);
    }
    if (files.actions) {
        posix_spawn_file_actions_destroy(&files.actions);
    }
    for (size_t i = 0; i < files.count; ++i) {
        close(files.temporary[i]);
    }
    free(files.temporary);
    return error;
}

static int shim_posix_spawn(pid_t *pid, const char *file, const posix_spawn_file_actions_t *actions,
                            const posix_spawnattr_t *attributes, char *const argv[], char *const envp[]) {
    return spawn_process(pid, file, actions, attributes, argv, envp, nullptr);
}
DARWIN_SHIM(posix_spawn)

static int shim_posix_spawnp(pid_t *pid, const char *file, const posix_spawn_file_actions_t *actions,
                             const posix_spawnattr_t *attributes, char *const argv[], char *const envp[]) {
    return spawn_process(pid, file, actions, attributes, argv, envp, search_path());
}
DARWIN_SHIM(posix_spawnp)

static int exec_process(const char *file, char *const argv[], char *const envp[], const char *path) {
    launch request = {
        .cred = *darwin_cred_current(),
        .program = {.argv = (char **)argv, .envp = (char **)envp, .sandbox = (char *)darwin_sandbox_profile()}};
    int error = find_executable(&request, AT_FDCWD, file, path);
    if (!error) {
        error = run_program(&request, true, false, nullptr, nullptr, nullptr);
    }
    free(request.arguments);
    errno = error;
    return -1;
}

static int shim_execve(const char *file, char *const argv[], char *const envp[]) {
    return exec_process(file, argv, envp, nullptr);
}
DARWIN_SHIM(execve)

static int shim_execv(const char *file, char *const argv[]) {
    return exec_process(file, argv, *_NSGetEnviron(), nullptr);
}
DARWIN_SHIM(execv)

static int shim_execvp(const char *file, char *const argv[]) {
    return exec_process(file, argv, *_NSGetEnviron(), search_path());
}
DARWIN_SHIM(execvp)

static int shim_execvP(const char *file, const char *path, char *const argv[]) {
    return exec_process(file, argv, *_NSGetEnviron(), path);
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
    exec_process(file, argv, environment ? va_arg(args, char **) : *_NSGetEnviron(), path);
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

static int shell_wait(pid_t pid) {
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return -1;
        }
    }
    return status;
}

static int shim_system(const char *command) {
    if (!command) {
        return 1;
    }
    struct sigaction ignore = {.sa_handler = SIG_IGN}, interrupt, quit;
    sigaction(SIGINT, &ignore, &interrupt);
    sigaction(SIGQUIT, &ignore, &quit);
    sigset_t previous, child = 0, defaults = 0;
    sigaddset(&child, SIGCHLD);
    pthread_sigmask(SIG_BLOCK, &child, &previous);
    if (interrupt.sa_handler != SIG_IGN) {
        sigaddset(&defaults, SIGINT);
    }
    if (quit.sa_handler != SIG_IGN) {
        sigaddset(&defaults, SIGQUIT);
    }
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
    posix_spawnattr_setsigdefault(&attributes, &defaults);
    posix_spawnattr_setsigmask(&attributes, &previous);
    char *argv[] = {"sh", "-c", (char *)command, nullptr};
    pid_t pid;
    int error = shim_posix_spawn(&pid, "/bin/sh", nullptr, &attributes, argv, *_NSGetEnviron());
    posix_spawnattr_destroy(&attributes);
    int status = error ? 127 << 8 : shell_wait(pid);
    sigaction(SIGINT, &interrupt, nullptr);
    sigaction(SIGQUIT, &quit, nullptr);
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    return status;
}
DARWIN_SHIM(system)

typedef struct shell_stream {
    struct shell_stream *next;
    FILE *stream;
    pid_t pid;
} shell_stream;

static shell_stream *shell_streams;

static int shell_pipe(char *const argv[], bool reading, bool duplex, bool quiet, pid_t *pid) {
    int pair[2];
    if ((duplex ? socketpair(AF_UNIX, SOCK_STREAM, 0, pair) : pipe(pair)) < 0) {
        return -1;
    }
    int parent = pair[reading ? 0 : 1], child = pair[reading ? 1 : 0];
    fcntl(parent, F_SETFD, FD_CLOEXEC);
    fcntl(child, F_SETFD, FD_CLOEXEC);
    posix_spawn_file_actions_t actions;
    int error = shim_posix_spawn_file_actions_init(&actions);
    if (!error && (reading || duplex)) {
        error = shim_posix_spawn_file_actions_adddup2(&actions, child, STDOUT_FILENO);
    }
    if (!error && (!reading || duplex)) {
        error = shim_posix_spawn_file_actions_adddup2(&actions, child, STDIN_FILENO);
    }
    if (!error && quiet) {
        error = shim_posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    }
    if (!error) {
        error = shim_posix_spawn(pid, "/bin/sh", &actions, nullptr, argv, *_NSGetEnviron());
    }
    if (actions) {
        shim_posix_spawn_file_actions_destroy(&actions);
    }
    close(child);
    if (error) {
        close(parent);
        errno = error;
        return -1;
    }
    return parent;
}

static FILE *shim_popen(const char *command, const char *mode) {
    bool duplex = strchr(mode, '+') != nullptr;
    bool reading = *mode == 'r';
    if (!reading && *mode != 'w') {
        errno = EINVAL;
        return nullptr;
    }
    shell_stream *entry = malloc(sizeof(*entry));
    if (!entry) {
        return nullptr;
    }
    char *argv[] = {"sh", "-c", (char *)command, nullptr};
    int fd = shell_pipe(argv, reading, duplex, false, &entry->pid);
    if (fd < 0) {
        free(entry);
        return nullptr;
    }
    entry->stream = fdopen(fd, duplex ? "r+" : reading ? "r" : "w");
    if (!entry->stream) {
        int error = errno;
        close(fd);
        shell_wait(entry->pid);
        free(entry);
        errno = error;
        return nullptr;
    }
    pthread_mutex_lock(&popen_lock);
    entry->next = shell_streams;
    shell_streams = entry;
    pthread_mutex_unlock(&popen_lock);
    return entry->stream;
}
DARWIN_SHIM(popen)

static int shim_pclose(FILE *stream) {
    pthread_mutex_lock(&popen_lock);
    shell_stream **link = &shell_streams;
    while (*link && (*link)->stream != stream) {
        link = &(*link)->next;
    }
    shell_stream *entry = *link;
    if (entry) {
        *link = entry->next;
    }
    pthread_mutex_unlock(&popen_lock);
    if (!entry) {
        errno = ECHILD;
        return -1;
    }
    pid_t pid = entry->pid;
    free(entry);
    fclose(stream);
    return shell_wait(pid);
}
DARWIN_SHIM(pclose)

static int words_check(const char *words, int flags) {
    bool pending = false;
    bool single = false;
    bool dual = false;
    for (char c; (c = *words++) != '\0';) {
        bool escaped = pending;
        pending = false;
        switch (c) {
        case '\\':
            pending = !single && !escaped;
            break;
        case '\'':
            single ^= !escaped && !dual;
            break;
        case '"':
            dual ^= !escaped && !single;
            break;
        case '`':
            if (escaped || single) {
                break;
            }
            if ((flags & WRDE_NOCMD) != 0) {
                return WRDE_CMDSUB;
            }
            while ((c = *words++) != '\0' && c != '`') {
                if (c == '\\' && (c = *words++) == '\0') {
                    break;
                }
            }
            if (c == '\0') {
                return WRDE_SYNTAX;
            }
            break;
        case '|':
        case '&':
        case ';':
        case '<':
        case '>':
        case '{':
        case '}':
        case '(':
        case ')':
        case '\n':
            if (!escaped && !single && !dual) {
                return WRDE_BADCHAR;
            }
            break;
        case '$': {
            char open = *words;
            if (escaped || single || (open != '(' && open != '{')) {
                break;
            }
            if (open == '(' && (flags & WRDE_NOCMD) != 0 && words[1] != '(') {
                return WRDE_CMDSUB;
            }
            char close = open == '(' ? ')' : '}';
            int level = 1;
            for (words++; level > 0 && (c = *words++) != '\0';) {
                if (c == '\\' && (c = *words++) == '\0') {
                    break;
                }
                level += c == open ? 1 : c == close ? -1 : 0;
            }
            if (level != 0) {
                return WRDE_SYNTAX;
            }
            break;
        }
        default:
            break;
        }
    }
    return pending || single || dual ? WRDE_SYNTAX : 0;
}

static int shim_wordexp(const char *words, wordexp_t *result, int flags) {
    int error = words_check(words, flags);
    if (error != 0) {
        return error;
    }
    char *argv[] = {"sh",   (flags & WRDE_UNDEF) != 0 ? "-u" : "+u",
                    "-c",   "eval \"set -- $1\" && for word do printf '%s\\0' \"$word\"; done",
                    "sh",   (char *)words,
                    nullptr};
    pid_t pid;
    int fd = shell_pipe(argv, true, false, !(flags & WRDE_SHOWERR), &pid);
    if (fd < 0) {
        return WRDE_NOSPACE;
    }
    char *output = nullptr;
    size_t length = 0;
    size_t capacity = 0;
    for (;;) {
        if (length == capacity) {
            capacity = capacity ? capacity * 2 : 512;
            char *next = realloc(output, capacity);
            if (!next) {
                error = WRDE_NOSPACE;
                break;
            }
            output = next;
        }
        ssize_t count = read(fd, output + length, capacity - length);
        if (count > 0) {
            length += count;
        } else if (count == 0) {
            break;
        } else if (errno != EINTR) {
            error = WRDE_NOSPACE;
            break;
        }
    }
    close(fd);
    int status = shell_wait(pid);
    if (error || !WIFEXITED(status) || WEXITSTATUS(status)) {
        free(output);
        return error ? error : (flags & WRDE_UNDEF) ? WRDE_BADVAL : WRDE_SYNTAX;
    }
    size_t offset = (flags & WRDE_DOOFFS) != 0 ? result->we_offs : 0;
    size_t kept = (flags & WRDE_APPEND) != 0 ? result->we_wordc : 0;
    size_t kept_bytes = 0;
    for (size_t index = 0; index < kept; ++index) {
        kept_bytes += strlen(result->we_wordv[offset + index]) + 1;
    }
    size_t added = 0;
    for (size_t index = 0; index < length; ++index) {
        added += output[index] == '\0';
    }
    size_t slots = offset + kept + added + 1;
    char **vector = malloc(slots * sizeof(char *) + kept_bytes + length);
    if (vector == nullptr) {
        free(output);
        return WRDE_NOSPACE;
    }
    char *strings = (char *)(vector + slots);
    memset(vector, 0, offset * sizeof(char *));
    for (size_t index = 0; index < kept; ++index) {
        size_t size = strlen(result->we_wordv[offset + index]) + 1;
        memcpy(strings, result->we_wordv[offset + index], size);
        vector[offset + index] = strings;
        strings += size;
    }
    memcpy(strings, output, length);
    free(output);
    for (size_t index = 0; index < added; ++index) {
        vector[offset + kept + index] = strings;
        strings += strlen(strings) + 1;
    }
    vector[slots - 1] = nullptr;
    if ((flags & (WRDE_APPEND | WRDE_REUSE)) != 0) {
        free(result->we_wordv);
    }
    result->we_wordv = vector;
    result->we_wordc = kept + added;
    return 0;
}
DARWIN_SHIM(wordexp)

static void shim_wordfree(wordexp_t *result) {
    if (result == nullptr) {
        return;
    }
    free(result->we_wordv);
    result->we_wordv = nullptr;
    result->we_wordc = 0;
}
DARWIN_SHIM(wordfree)
