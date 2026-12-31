#include "runner/process/spawn.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/shim.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef DARWIN_WORKER
extern int spawn_addfchdir(posix_spawn_file_actions_t *, int) __asm__("_posix_spawn_file_actions_addfchdir_np");
#endif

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
    if ((unsigned)action.fd >= OPEN_MAX || (unsigned)action.other >= OPEN_MAX || !darwin_fd_public(action.fd) ||
        !darwin_fd_public(action.other)) {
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

int shim_posix_spawn_file_actions_init(posix_spawn_file_actions_t *actions) {
    *actions = calloc(1, sizeof(spawn_actions));
    return *actions ? 0 : ENOMEM;
}
DARWIN_SHIM(posix_spawn_file_actions_init)

int shim_posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *actions) {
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

int shim_posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *actions, int fd, const char *path, int flags,
                                          mode_t mode) {
    return append_action(
        actions, (spawn_action){.kind = ACTION_OPEN, .fd = fd, .flags = flags, .mode = mode, .path = (char *)path});
}
DARWIN_SHIM(posix_spawn_file_actions_addopen)

static int shim_posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *actions, int fd) {
    return append_action(actions, (spawn_action){.kind = ACTION_CLOSE, .fd = fd});
}
DARWIN_SHIM(posix_spawn_file_actions_addclose)

int shim_posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *actions, int fd, int other) {
    return append_action(actions, (spawn_action){.kind = ACTION_DUP2, .fd = fd, .other = other});
}
DARWIN_SHIM(posix_spawn_file_actions_adddup2)

int shim_posix_spawn_file_actions_addinherit_np(posix_spawn_file_actions_t *actions, int fd) {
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

static darwin_spawn_file *find_file(darwin_spawn_files *files, int fd) {
    for (size_t i = 0; i < files->file_count; ++i) {
        if (files->files[i].target == fd) {
            return &files->files[i];
        }
    }
    return nullptr;
}

static void set_file(darwin_spawn_files *files, int fd, int source) {
    size_t i = 0;
    while (i < files->file_count && files->files[i].target < fd) {
        ++i;
    }
    if (i == files->file_count || files->files[i].target != fd) {
        memmove(&files->files[i + 1], &files->files[i], (files->file_count - i) * sizeof(*files->files));
        ++files->file_count;
    }
    files->files[i] = (darwin_spawn_file){.target = fd, .source = source};
}

static void remove_file(darwin_spawn_files *files, int fd) {
    darwin_spawn_file *file = find_file(files, fd);
    if (file) {
        --files->file_count;
        memmove(file, file + 1, (size_t)(&files->files[files->file_count] - file) * sizeof(*file));
    }
}

static void copy_file(darwin_spawn_files *files, darwin_spawn_file *file, int target) {
    if (file->target == target) {
        file->untouched = false;
    } else {
        set_file(files, target, file->source);
    }
}

static void add_open_file(darwin_spawn_files *files, int fd, int fd_flags, short flags) {
    if (fd_flags < 0 || ((fd_flags & FD_CLOFORK) && !(flags & POSIX_SPAWN_SETEXEC))) {
        return;
    }
    set_file(files, fd, fd);
    *find_file(files, fd) = (darwin_spawn_file){
        .target = fd,
        .source = fd,
        .close_on_exec = (fd_flags & FD_CLOEXEC) != 0,
        .close_on_fork = (fd_flags & FD_CLOFORK) != 0,
        .untouched = true,
    };
}

#ifdef DARWIN_WORKER
static int apply_action(darwin_spawn_files *files, const spawn_action *action, short flags) {
    darwin_spawn_file *file = find_file(files, action->fd);
    switch (action->kind) {
    case ACTION_CLOSE:
        if (!file) {
            return EBADF;
        }
        remove_file(files, action->fd);
        return 0;
    case ACTION_DUP2:
        if (!file) {
            return EBADF;
        }
        copy_file(files, file, action->other);
        return 0;
    case ACTION_INHERIT:
        if (!file) {
            return EBADF;
        }
        file->close_on_exec = file->untouched = false;
        return 0;
    case ACTION_FCHDIR:
        // XNU looks for the directory in the calling process, whatever the actions before did to the new one.
        if (!(flags & POSIX_SPAWN_SETEXEC)) {
            files->dirfd = action->fd;
            return shim_fcntl(action->fd, F_GETFD) < 0 ? EBADF : 0;
        }
        if (!file) {
            return EBADF;
        }
        files->dirfd = file->source;
        return 0;
    case ACTION_CHDIR:
    case ACTION_OPEN: {
        bool directory = action->kind == ACTION_CHDIR;
        int open_flags = directory ? O_SEARCH : action->flags;
        int fd = darwin_open_at(files->dirfd, action->path, open_flags | O_CLOEXEC, action->mode);
        if (fd < 0) {
            return errno;
        }
        files->temporary[files->count++] = fd;
        if (directory) {
            files->dirfd = fd;
        } else {
            set_file(files, action->fd, fd);
        }
        return 0;
    }
    }
}

int darwin_spawn_files_open(const posix_spawn_file_actions_t *guest, short flags, darwin_spawn_files *files) {
    const spawn_actions *list = guest != nullptr ? *guest : nullptr;
    size_t actions = list ? list->count : 0;
    *files = (darwin_spawn_files){.dirfd = AT_FDCWD};
    darwin_fd_info *open;
    int count = darwin_fd_list(&open);
    if (count < 0) {
        return errno;
    }
    files->files = malloc(((size_t)count + actions) * sizeof(*files->files));
    files->temporary = malloc(actions * sizeof(int));
    for (int i = 0; i < count; ++i) {
        add_open_file(files, open[i].fd, shim_fcntl(open[i].fd, F_GETFD), flags);
    }
    free(open);
    int error = 0;
    for (size_t i = 0; i < actions && !error; ++i) {
        error = apply_action(files, &list->items[i], flags);
    }
    return error;
}
#else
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
        int next = darwin_fd_duplicate(fd, fd + 1, FD_CLOEXEC);
        darwin_close_keep_errno(fd);
        fd = next;
    }
    return -1;
}

int darwin_spawn_files_open(const posix_spawn_file_actions_t *guest, short flags, darwin_spawn_files *files) {
    const spawn_actions *list = guest != nullptr ? *guest : nullptr;
    size_t action_count = list ? list->count : 0;
    *files = (darwin_spawn_files){.dirfd = AT_FDCWD};

    int *virtual_fds;
    int virtual_count = darwin_vfd_snapshot(&virtual_fds);
    if (virtual_count < 0) {
        return ENOMEM;
    }
    launch_fd *known = malloc(DARWIN_MAX_FILES * sizeof(*known));
    if (!known) {
        free(virtual_fds);
        return ENOMEM;
    }
    uint32_t known_count = darwin_fd_states_collect(known);
    size_t file_cap = (size_t)virtual_count + known_count + action_count;
    if (file_cap > 0) {
        files->files = calloc(file_cap, sizeof(*files->files));
        if (!files->files) {
            free(known);
            free(virtual_fds);
            return ENOMEM;
        }
    }
    for (uint32_t i = 0; i < known_count; ++i) {
        add_open_file(files, known[i].fd, known[i].fd_flags, flags);
    }
    free(known);
    for (int i = 0; i < virtual_count; ++i) {
        add_open_file(files, virtual_fds[i], darwin_vfd_get_fd_flags(virtual_fds[i]), flags);
    }
    free(virtual_fds);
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
        case ACTION_CLOSE: {
            darwin_spawn_file *af = find_file(files, action->fd);
            if (af) {
                remove_file(files, action->fd);
            }
            error = posix_spawn_file_actions_addclose(&files->actions, action->fd);
            break;
        }
        case ACTION_DUP2: {
            darwin_spawn_file *af = find_file(files, action->fd);
            if (af) {
                copy_file(files, af, action->other);
            } else {
                remove_file(files, action->other);
            }
            error = posix_spawn_file_actions_adddup2(&files->actions, action->fd, action->other);
            break;
        }
        case ACTION_INHERIT: {
            darwin_spawn_file *af = find_file(files, action->fd);
            if (af) {
                af->close_on_exec = af->untouched = false;
            }
            error = posix_spawn_file_actions_addinherit_np(&files->actions, action->fd);
            break;
        }
        case ACTION_FCHDIR: {
            const darwin_spawn_file *af = find_file(files, action->fd);
            int source = !(flags & POSIX_SPAWN_SETEXEC) ? action->fd : af ? af->source : -1;
            if (darwin_vfd_is_virtual(source)) {
                files->dirfd = source;
            } else {
                files->dirfd = action->fd;
                error = spawn_addfchdir(&files->actions, action->fd);
            }
            break;
        }
        case ACTION_CHDIR:
        case ACTION_OPEN: {
            bool directory = action->kind == ACTION_CHDIR;
            int open_flags = directory ? O_SEARCH : action->flags;
            // The new process opens the file only after it lost what is close-on-fork.
            int fd = darwin_open_at(files->dirfd, action->path, (open_flags | O_CLOEXEC) & ~O_CLOFORK, action->mode);
            if (fd < 0 || (fd = temporary_fd(list, fd)) < 0) {
                return errno;
            }
            files->temporary[files->count++] = fd;
            bool virtual = darwin_vfd_is_virtual(fd);
            if (directory) {
                files->dirfd = fd;
                if (virtual) {
                    break;
                }
                error = spawn_addfchdir(&files->actions, fd);
            } else {
                if (virtual) {
                    set_file(files, action->fd, fd);
                } else {
                    remove_file(files, action->fd);
                }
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
#endif

void darwin_spawn_files_close(darwin_spawn_files *files) {
    free(files->files);
#ifndef DARWIN_WORKER
    if (files->actions) {
        posix_spawn_file_actions_destroy(&files->actions);
    }
#endif
    for (size_t i = 0; i < files->count; ++i) {
        shim_close(files->temporary[i]);
    }
    free(files->temporary);
}
