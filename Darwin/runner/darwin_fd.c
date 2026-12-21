#include "darwin_namespace.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <unistd.h>

static int reserve_start;
static _Atomic int soft_limit;
static struct rlimit full_limit;

int darwin_fd_init(void) {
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
    int error = errno;
    pthread_mutex_unlock(&darwin_locks.fd);
    close(fd);
    errno = error;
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

int shim_getrlimit(int resource, struct rlimit *limit) {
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
    switch (command) {
    case F_GETFD:
    case F_GETFL:
    case F_GETOWN:
    case F_GETNOSIGPIPE:
    case F_GETPROTECTIONCLASS:
    case F_FULLFSYNC:
    case F_BARRIERFSYNC:
        return fcntl(fd, command);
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
        DARWIN_NODE(node);
        if (darwin_fd_resolve(fd, &node) != DARWIN_FD_MOUNTED) {
            return -1;
        }
        strcpy((char *)argument, node.guest);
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
    if (darwin_fd_resolve(fd, &node) == DARWIN_FD_MOUNTED) {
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
