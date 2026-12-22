#include "runner/filesystem/descriptors.h"

#include "runner/filesystem/filesystem.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/files.h"
#include "shared/metadata.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <unistd.h>

static int reserve_start;
static _Atomic int soft_limit;
static struct rlimit full_limit;
static size_t main_stack_size;

int darwin_fd_init(void) {
    main_stack_size = pthread_get_stacksize_np(pthread_self());
    struct rlimit inherited;
    if (getrlimit(RLIMIT_NOFILE, &inherited)) {
        return errno;
    }
    reserve_start = darwin_runtime.registry->max_files;
    soft_limit = darwin_guest.prepared ? (int)inherited.rlim_cur : reserve_start;
    rlim_t maximum = reserve_start + DARWIN_RESERVED_FDS;
    full_limit = (struct rlimit){maximum, maximum};
    return setrlimit(RLIMIT_NOFILE, &full_limit) ? errno : 0;
}

int darwin_fd_enter(void) {
    struct rlimit limit = {soft_limit, full_limit.rlim_max};
    return setrlimit(RLIMIT_NOFILE, &limit) ? errno : 0;
}

static int reserve_fd(int fd) {
    // XNU checks the soft limit for F_DUPFD and dup2, including already-open targets.
    struct rlimit previous;
    if (getrlimit(RLIMIT_NOFILE, &previous)) {
        return -1;
    }
    bool raise = previous.rlim_cur < full_limit.rlim_cur;
    if (raise && setrlimit(RLIMIT_NOFILE, &full_limit)) {
        return -1;
    }
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, reserve_start);
    if (raise && setrlimit(RLIMIT_NOFILE, &previous)) {
        abort();
    }
    return copy;
}

int darwin_fd_private(int fd) {
    if (fd < 0 || fd >= reserve_start) {
        return fd;
    }
    pthread_mutex_lock(&darwin_locks.fd);
    int copy = reserve_fd(fd);
    pthread_mutex_unlock(&darwin_locks.fd);
    darwin_close(fd);
    return copy;
}

bool darwin_fd_public(int fd) {
    return (unsigned)fd < (unsigned)reserve_start;
}

int darwin_fd_created(int fd) {
    if (fd >= soft_limit) {
        close(fd);
        errno = EMFILE;
        return -1;
    }
    return fd;
}

bool darwin_fd_visible(int fd) {
    if (!darwin_fd_public(fd)) {
        errno = EBADF;
        return false;
    }
    return true;
}

int shim_close(int fd) {
    return darwin_fd_visible(fd) ? close(fd) : -1;
}
DARWIN_SHIM(close)

int shim_dup(int fd) {
    return darwin_fd_visible(fd) ? darwin_fd_created(dup(fd)) : -1;
}
DARWIN_SHIM(dup)

int shim_dup2(int fd, int target) {
    if (!darwin_fd_visible(fd) || !darwin_fd_visible(target)) {
        return -1;
    }
    pthread_mutex_lock(&darwin_locks.fd);
    int result = dup2(fd, target);
    pthread_mutex_unlock(&darwin_locks.fd);
    return result;
}
DARWIN_SHIM(dup2)

static int shim_dup3(int source, int target, int flags) {
    if (source == target || (flags & ~O_CLOEXEC)) {
        errno = EINVAL;
        return -1;
    }
    if (!darwin_fd_visible(source) || !darwin_fd_visible(target)) {
        return -1;
    }
    pthread_mutex_lock(&darwin_locks.fd);
    int result = dup2(source, target);
    if (result >= 0 && flags && fcntl(target, F_SETFD, FD_CLOEXEC) < 0) {
        darwin_close(target);
        result = -1;
    }
    pthread_mutex_unlock(&darwin_locks.fd);
    return result;
}
DARWIN_SHIM(dup3)

static int shim_pipe2(int fds[2], int flags) {
    if (flags & ~(O_CLOEXEC | O_NONBLOCK)) {
        errno = EINVAL;
        return -1;
    }
    int pair[2];
    pthread_mutex_lock(&darwin_locks.fd);
    int result = pipe(pair);
    if (!result) {
        for (unsigned i = 0; i < 2; ++i) {
            if (((flags & O_CLOEXEC) && fcntl(pair[i], F_SETFD, FD_CLOEXEC) < 0) ||
                ((flags & O_NONBLOCK) && fcntl(pair[i], F_SETFL, O_NONBLOCK) < 0)) {
                darwin_close(pair[0]);
                darwin_close(pair[1]);
                result = -1;
                break;
            }
        }
        if (!result) {
            memcpy(fds, pair, sizeof(pair));
        }
    }
    pthread_mutex_unlock(&darwin_locks.fd);
    return result;
}
DARWIN_SHIM(pipe2)

int shim_getrlimit(int resource, struct rlimit *limit) {
    if (resource == RLIMIT_STACK) {
        // The host reports the limit of its own programs, while the runner is linked with a stack of the size that
        // macOS gives to programs, which XNU then keeps fixed.
        *limit = (struct rlimit){main_stack_size, main_stack_size};
        return 0;
    }
    if (resource != RLIMIT_NOFILE) {
        return getrlimit(resource, limit);
    }
    pthread_mutex_lock(&darwin_locks.fd);
    *limit = (struct rlimit){soft_limit, darwin_self->max_files};
    pthread_mutex_unlock(&darwin_locks.fd);
    return 0;
}
DARWIN_SHIM(getrlimit)

int shim_getdtablesize(void) {
    return soft_limit;
}
DARWIN_SHIM(getdtablesize)

int shim_setrlimit(int resource, const struct rlimit *limit) {
    if (resource == RLIMIT_NPROC && darwin_cred_current()->uid == 0) {
        // XNU lowers what the superuser asks for to the maximum of the system instead of failing.
        struct rlimit host;
        if (getrlimit(RLIMIT_NPROC, &host)) {
            return -1;
        }
        host.rlim_cur = MIN(limit->rlim_cur, host.rlim_max);
        host.rlim_max = MIN(limit->rlim_max, host.rlim_max);
        return setrlimit(RLIMIT_NPROC, &host);
    }
    if (resource != RLIMIT_NOFILE) {
        return setrlimit(resource, limit);
    }
    if (limit->rlim_cur > limit->rlim_max) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&darwin_locks.fd);
    if (limit->rlim_max > (rlim_t)darwin_self->max_files) {
        pthread_mutex_unlock(&darwin_locks.fd);
        errno = EPERM;
        return -1;
    }
    struct rlimit host = {limit->rlim_cur, full_limit.rlim_max};
    int status = setrlimit(RLIMIT_NOFILE, &host);
    if (!status) {
        soft_limit = (int)limit->rlim_cur;
        darwin_self->max_files = (int)limit->rlim_max;
    }
    pthread_mutex_unlock(&darwin_locks.fd);
    return status;
}
DARWIN_SHIM(setrlimit)

void shim_closefrom(int first) {
    darwin_fd_info *files;
    int count = darwin_fd_list(&files);
    for (int i = 0; i < count; ++i) {
        if (files[i].fd >= first) {
            close(files[i].fd);
        }
    }
    free(files);
}
DARWIN_SHIM(closefrom)

int shim_fcntl(int fd, int command, ...) {
    if (!darwin_fd_visible(fd)) {
        return -1;
    }
    va_list arguments;
    va_start(arguments, command);
    intptr_t argument = va_arg(arguments, intptr_t);
    va_end(arguments);
    switch (command) {
    case F_DUPFD:
    case F_DUPFD_CLOEXEC:
    case F_DUPFD_CLOFORK: {
        pthread_mutex_lock(&darwin_locks.fd);
        int copy = fcntl(fd, command, argument);
        pthread_mutex_unlock(&darwin_locks.fd);
        return copy;
    }
    case F_GETPATH:
    case F_GETPATH_MTMINFO:
    case F_GETPATH_NOFIRMLINK: {
        char host[PATH_MAX];
        if (fcntl(fd, command, host) != 0) {
            return -1;
        }
        if (!darwin_guest_path_from_host(&darwin_runtime, host, (char *)argument)) {
            strcpy((char *)argument, host);
        }
        return 0;
    }
    }
    return fcntl(fd, command, argument);
}
DARWIN_SHIM(fcntl)

int shim_fstat(int fd, struct stat *info) {
    if (!darwin_fd_visible(fd) || fstat(fd, info) != 0) {
        return -1;
    }
    int saved = errno;
    DARWIN_NODE(node);
    if (darwin_fd_resolve(fd, &node)) {
        darwin_meta_stat(node.mount, fd, node.rel, info);
    } else {
        const darwin_cred *cred = darwin_cred_current();
        info->st_uid = cred->uid;
        info->st_gid = cred->groups[0];
    }
    errno = saved;
    return 0;
}
DARWIN_SHIM(fstat)
DARWIN_SHIM_AS(fstat64, shim_fstat)
