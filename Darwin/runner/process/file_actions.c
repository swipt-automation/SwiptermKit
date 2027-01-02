#include "runner/process/spawn.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/kqueue.h"
#include "runner/filesystem/vfd.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/copy.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "shared/kernel_errno.h"

#ifndef DARWIN_WORKER
// What a posix_spawn_file_actions_t points to, bsd/sys/spawn_internal.h in xnu-12377.1.9.
typedef struct {
    enum : int { HOST_CLOSE = 1, HOST_DUP2 = 2, HOST_INHERIT = 3, HOST_FCHDIR = 6 } kind;

    int fd;

    union {
        int other;

        struct {
            int flags;
            mode_t mode;
            char path[PATH_MAX];
        } open;
    };
} host_action;

typedef struct {
    int capacity;
    int count;
    host_action items[];
} host_actions;

static void add_host_action(darwin_spawn_files *files, host_action action) {
    host_actions *list = files->actions;
    list->items[list->count++] = action;
}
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
    spawn_actions *list;
    if (copy_bytes(actions, &list, sizeof(list)).number) {
        return EFAULT;
    }
    if (list->count == list->capacity) {
        size_t capacity = list->capacity ? list->capacity * 2 : 4;
        spawn_action *items;
        HOST_CALL((items = runtime_realloc(list->items, capacity * sizeof(*items))) ? 0 : -1);
        if (!items) {
            return ENOMEM;
        }
        list->items = items;
        list->capacity = capacity;
    }
    if (action.path) {
        int result = HOST_CALL((action.path = copyin_text(action.path)) ? 0 : -1);
        if (!action.path) {
            return -result;
        }
    }
    list->items[list->count++] = action;
    return 0;
}

int shim_posix_spawn_file_actions_init(posix_spawn_file_actions_t *actions) {
    spawn_actions *list;
    HOST_CALL((list = runtime_calloc(1, sizeof(*list))) ? 0 : -1);
    if (!list) {
        return ENOMEM;
    }
    if (copy_bytes(&list, actions, sizeof(list)).number) {
        HOST_CALL((runtime_free(list), 0));
        return EFAULT;
    }
    return 0;
}
DARWIN_CALL(posix_spawn_file_actions_init)

int shim_posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *actions) {
    spawn_actions *list;
    if (copy_bytes(actions, &list, sizeof(list)).number || copy_zeros(actions, sizeof(list)).number) {
        return EFAULT;
    }
    for (size_t i = 0; i < list->count; i++) {
        HOST_CALL((runtime_free(list->items[i].path), 0));
    }
    HOST_CALL((runtime_free(list->items), 0));
    HOST_CALL((runtime_free(list), 0));
    return 0;
}
DARWIN_CALL(posix_spawn_file_actions_destroy)

int shim_posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *actions, int fd, const char *path, int flags,
                                          mode_t mode) {
    return append_action(
        actions, (spawn_action){.kind = ACTION_OPEN, .fd = fd, .flags = flags, .mode = mode, .path = (char *)path});
}
DARWIN_CALL(posix_spawn_file_actions_addopen)

static int shim_posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *actions, int fd) {
    return append_action(actions, (spawn_action){.kind = ACTION_CLOSE, .fd = fd});
}
DARWIN_CALL(posix_spawn_file_actions_addclose)

int shim_posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *actions, int fd, int other) {
    return append_action(actions, (spawn_action){.kind = ACTION_DUP2, .fd = fd, .other = other});
}
DARWIN_CALL(posix_spawn_file_actions_adddup2)

int shim_posix_spawn_file_actions_addinherit_np(posix_spawn_file_actions_t *actions, int fd) {
    return append_action(actions, (spawn_action){.kind = ACTION_INHERIT, .fd = fd});
}
DARWIN_CALL(posix_spawn_file_actions_addinherit_np)

static int shim_posix_spawn_file_actions_addchdir(posix_spawn_file_actions_t *actions, const char *path) {
    return append_action(actions, (spawn_action){.kind = ACTION_CHDIR, .path = (char *)path});
}
DARWIN_CALL(posix_spawn_file_actions_addchdir)
DARWIN_CALL_AS(posix_spawn_file_actions_addchdir_np, shim_posix_spawn_file_actions_addchdir)

static int shim_posix_spawn_file_actions_addfchdir(posix_spawn_file_actions_t *actions, int fd) {
    return append_action(actions, (spawn_action){.kind = ACTION_FCHDIR, .fd = fd});
}
DARWIN_CALL(posix_spawn_file_actions_addfchdir)
DARWIN_CALL_AS(posix_spawn_file_actions_addfchdir_np, shim_posix_spawn_file_actions_addfchdir)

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

// As in fdt_fork of xnu-12377.1.9, bsd/kern/kern_descrip.c, the actions of a program that replaces the calling one do
// not find what is close-on-exec.
static void add_open_file(darwin_spawn_files *files, int fd, int fd_flags, short flags) {
    if (fd_flags < 0 || (fd_flags & (flags & POSIX_SPAWN_SETEXEC ? FD_CLOEXEC : FD_CLOFORK)) ||
        darwin_kqueue_contains(fd)) {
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

static int collect_open_files(darwin_spawn_files *files, size_t actions, short flags) {
    darwin_fd_info *open;
    int count = darwin_fd_list(&open);
    if (count < 0) {
        return -count;
    }
    HOST_CALL((files->files = runtime_malloc(((size_t)count + actions) * sizeof(*files->files))) ? 0 : -1);
    for (int i = 0; files->files && i < count; ++i) {
        add_open_file(files, open[i].fd, HOST_CALL(shim_fcntl(open[i].fd, F_GETFD)), flags);
    }
    HOST_CALL((runtime_free(open), 0));
    return files->files ? 0 : ENOMEM;
}

// Moves the descriptor to a number that no action uses.
static int temporary_fd(const spawn_actions *list, int fd, int fd_flags) {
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
        int next = darwin_fd_duplicate(fd, fd + 1, fd_flags);
        HOST_CALL(shim_close(fd));
        fd = next;
    }
    return fd;
}

#ifdef DARWIN_WORKER
static int record_action(darwin_spawn_files *files, const spawn_actions *list, const spawn_action *action) {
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
        if (action->other >= darwin_fd_limit()) {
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
        files->dirfd = action->fd;
        return -HOST_CALL(darwin_directory_permitted(files->dirfd) ? 0 : -1);
    case ACTION_CHDIR:
    case ACTION_OPEN: {
        bool directory = action->kind == ACTION_CHDIR;
        int open_flags = directory ? O_SEARCH : action->flags;
        int fd = HOST_CALL(darwin_open_at(files->dirfd, action->path, open_flags | O_CLOEXEC, action->mode));
        if (fd < 0 || (fd = temporary_fd(list, fd, FD_CLOEXEC)) < 0) {
            return -fd;
        }
        files->temporary[files->count++] = fd;
        if (directory) {
            files->dirfd = fd;
        } else if (action->fd >= darwin_fd_limit()) {
            return EBADF;
        } else {
            set_file(files, action->fd, fd);
        }
        return 0;
    }
    }
}

int darwin_spawn_files_open(const posix_spawn_file_actions_t *guest, short flags, darwin_spawn_files *files) {
    const spawn_actions *list = nullptr;
    *files = (darwin_spawn_files){.dirfd = AT_FDCWD};
    if (guest && copy_bytes(guest, &list, sizeof(list)).number) {
        return EFAULT;
    }
    size_t actions = list ? list->count : 0;
    HOST_CALL((files->temporary = runtime_malloc(actions * sizeof(int))) ? 0 : -1);
    if (!files->temporary) {
        return ENOMEM;
    }
    int error = collect_open_files(files, actions, flags);
    for (size_t i = 0; i < actions && !error; ++i) {
        error = record_action(files, list, &list->items[i]);
    }
    return error;
}
#else
int darwin_spawn_files_open(const posix_spawn_file_actions_t *guest, short flags, darwin_spawn_files *files) {
    const spawn_actions *list = nullptr;
    *files = (darwin_spawn_files){.dirfd = AT_FDCWD};
    if (guest && copy_bytes(guest, &list, sizeof(list)).number) {
        return EFAULT;
    }
    int error = collect_open_files(files, list ? list->count : 0, flags);
    if (error || !list || !list->count) {
        return error;
    }
    // An action of the program takes two of the host at most.
    int capacity = (int)list->count * 2;
    host_actions *host;
    HOST_CALL((host = runtime_malloc(sizeof(*host) + (size_t)capacity * sizeof(host_action))) ? 0 : -1);
    files->actions = host;
    HOST_CALL((files->temporary = runtime_malloc(list->count * sizeof(int))) ? 0 : -1);
    if (!host || !files->temporary) {
        return ENOMEM;
    }
    *host = (host_actions){.capacity = capacity};
    for (size_t i = 0; i < list->count; i++) {
        const spawn_action *action = &list->items[i];
        darwin_spawn_file *file = find_file(files, action->fd);
        switch (action->kind) {
        case ACTION_CLOSE:
            if (!file) {
                return EBADF;
            }
            remove_file(files, action->fd);
            add_host_action(files, (host_action){.kind = HOST_CLOSE, .fd = action->fd});
            break;
        case ACTION_DUP2:
            if (!file || action->other >= darwin_fd_limit()) {
                return EBADF;
            }
            copy_file(files, file, action->other);
            add_host_action(files, (host_action){.kind = HOST_DUP2, .fd = action->fd, .other = action->other});
            break;
        case ACTION_INHERIT:
            if (!file) {
                return EBADF;
            }
            file->close_on_exec = file->untouched = false;
            add_host_action(files, (host_action){.kind = HOST_INHERIT, .fd = action->fd});
            break;
        case ACTION_FCHDIR:
            error = -HOST_CALL(darwin_directory_permitted(action->fd) ? 0 : -1);
            if (error) {
                return error;
            }
            files->dirfd = action->fd;
            if (!darwin_vfd_is_virtual(action->fd)) {
                add_host_action(files, (host_action){.kind = HOST_FCHDIR, .fd = action->fd});
            }
            break;
        case ACTION_CHDIR:
        case ACTION_OPEN: {
            bool directory = action->kind == ACTION_CHDIR;
            // With POSIX_SPAWN_SETEXEC, XNU drops what is close-on-exec before the actions of the host use it.
            int fd_flags = flags & POSIX_SPAWN_SETEXEC ? 0 : FD_CLOEXEC;
            // The new process opens the file only after it lost what is close-on-fork.
            int open_flags = (directory ? O_SEARCH : action->flags) & ~(O_CLOEXEC | O_CLOFORK);
            int fd = HOST_CALL(
                darwin_open_at(files->dirfd, action->path, open_flags | (fd_flags ? O_CLOEXEC : 0), action->mode));
            if (fd < 0) {
                return -fd;
            }
            bool virtual = darwin_vfd_is_virtual(fd);
            if (directory && virtual) {
                // No action of the host closes it.
                fd_flags = FD_CLOEXEC;
                darwin_vfd_set_fd_flags(fd, fd_flags);
            }
            if ((fd = temporary_fd(list, fd, fd_flags)) < 0) {
                return -fd;
            }
            files->temporary[files->count++] = fd;
            if (directory) {
                files->dirfd = fd;
                if (virtual) {
                    break;
                }
                add_host_action(files, (host_action){.kind = HOST_FCHDIR, .fd = fd});
            } else if (action->fd >= darwin_fd_limit()) {
                return EBADF;
            } else {
                set_file(files, action->fd, fd);
                add_host_action(files, (host_action){.kind = HOST_DUP2, .fd = fd, .other = action->fd});
            }
            add_host_action(files, (host_action){.kind = HOST_CLOSE, .fd = fd});
            break;
        }
        }
    }
    return 0;
}
#endif

void darwin_spawn_files_close(darwin_spawn_files *files) {
    HOST_CALL((runtime_free(files->files), 0));
#ifndef DARWIN_WORKER
    HOST_CALL((runtime_free(files->actions), 0));
#endif
    for (size_t i = 0; i < files->count; ++i) {
        HOST_CALL(shim_close(files->temporary[i]));
    }
    HOST_CALL((runtime_free(files->temporary), 0));
}
