#include "runner/process/spawn.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/shim.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern int spawn_addfchdir(posix_spawn_file_actions_t *, int) __asm__("_posix_spawn_file_actions_addfchdir_np");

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

int darwin_spawn_files_open(const posix_spawn_file_actions_t *guest, darwin_spawn_files *files) {
    const spawn_actions *list = guest != nullptr ? *guest : nullptr;
    *files = (darwin_spawn_files){.dirfd = AT_FDCWD};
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

void darwin_spawn_files_close(darwin_spawn_files *files) {
    if (files->actions) {
        posix_spawn_file_actions_destroy(&files->actions);
    }
    for (size_t i = 0; i < files->count; ++i) {
        close(files->temporary[i]);
    }
    free(files->temporary);
}
