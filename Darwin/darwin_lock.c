#include "darwin_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

enum : off_t {
    LOCK_END = OFF_MAX,
};

typedef enum : uint8_t {
    OWNER_POSIX,
    OWNER_OFD,
    OWNER_FLOCK,
} owner_kind;

typedef struct {
    owner_kind kind;
    // darwin_process for OWNER_POSIX, darwin_file otherwise.
    const void *owner;
} lock_owner;

typedef struct lock_range {
    dev_t dev;
    ino_t ino;
    lock_owner owner;
    pid_t pid;
    short type;
    // Inclusive; LOCK_END reaches the end of any file.
    off_t start;
    off_t end;
    struct lock_range *next;
} lock_range;

typedef struct lock_waiter {
    darwin_thread *thread;
    lock_owner owner;
    lock_owner blocked_by;
    struct lock_waiter *next;
} lock_waiter;

static pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;
static lock_range *ranges;
static lock_waiter *waiters;

static bool owner_equal(lock_owner left, lock_owner right) {
    return left.kind == right.kind && left.owner == right.owner;
}

static void wake_waiters_locked(void) {
    for (lock_waiter *waiter = waiters; waiter != nullptr; waiter = waiter->next) {
        char byte = 0;
        (void)write(waiter->thread->wake[1], &byte, 1);
    }
}

static lock_range *conflict_locked(dev_t dev, ino_t ino, lock_owner owner, short type, off_t start, off_t end) {
    for (lock_range *range = ranges; range != nullptr; range = range->next) {
        if (range->dev == dev && range->ino == ino && !owner_equal(range->owner, owner) && range->start <= end &&
            start <= range->end && (type == F_WRLCK || range->type == F_WRLCK)) {
            return range;
        }
    }
    return nullptr;
}

static lock_range *range_insert_locked(dev_t dev, ino_t ino, lock_owner owner, pid_t pid, short type, off_t start,
                                       off_t end) {
    lock_range *range = malloc(sizeof(*range));
    *range = (lock_range){
        .dev = dev,
        .ino = ino,
        .owner = owner,
        .pid = pid,
        .type = type,
        .start = start,
        .end = end,
        .next = ranges,
    };
    ranges = range;
    return range;
}

// Applies `type` (F_UNLCK included) to [start, end] for `owner`, splitting and merging its own ranges.
static void range_set_locked(dev_t dev, ino_t ino, lock_owner owner, pid_t pid, short type, off_t start, off_t end) {
    off_t merged_start = start;
    off_t merged_end = end;
    for (lock_range **link = &ranges; *link != nullptr;) {
        lock_range *range = *link;
        if (range->dev != dev || range->ino != ino || !owner_equal(range->owner, owner)) {
            link = &range->next;
            continue;
        }
        bool overlaps = range->start <= end && start <= range->end;
        bool adjacent = (end != LOCK_END && range->start == end + 1) || (start > 0 && range->end == start - 1);
        if (type != F_UNLCK && range->type == type && (overlaps || adjacent)) {
            merged_start = range->start < merged_start ? range->start : merged_start;
            merged_end = range->end > merged_end ? range->end : merged_end;
            *link = range->next;
            free(range);
            continue;
        }
        if (!overlaps) {
            link = &range->next;
            continue;
        }
        if (range->start < start && range->end > end) {
            range_insert_locked(dev, ino, owner, range->pid, range->type, end + 1, range->end);
            range->end = start - 1;
        } else if (range->start < start) {
            range->end = start - 1;
        } else if (range->end > end) {
            range->start = end + 1;
        } else {
            *link = range->next;
            free(range);
            continue;
        }
        link = &range->next;
    }
    if (type != F_UNLCK) {
        range_insert_locked(dev, ino, owner, pid, type, merged_start, merged_end);
    }
    wake_waiters_locked();
}

// Whether waiting on `blocker` would close a cycle of POSIX owners waiting on each other.
static bool deadlocks_locked(lock_owner self, lock_owner blocker) {
    for (int depth = 0; depth < 64 && blocker.kind == OWNER_POSIX; ++depth) {
        lock_waiter *waiter = waiters;
        while (waiter != nullptr && !owner_equal(waiter->owner, blocker)) {
            waiter = waiter->next;
        }
        if (waiter == nullptr) {
            return false;
        }
        if (owner_equal(waiter->blocked_by, self)) {
            return true;
        }
        blocker = waiter->blocked_by;
    }
    return false;
}

typedef struct {
    darwin_thread *thread;
    dev_t dev;
    ino_t ino;
    lock_owner owner;
    pid_t pid;
    short type;
    off_t start;
    off_t end;
    // Absolute CLOCK_MONOTONIC deadline in nanoseconds, or 0.
    uint64_t deadline;
    int error;
} lock_request;

static bool lock_wait(void *argument) {
    lock_request *request = argument;
    darwin_thread *thread = request->thread;
    lock_waiter waiter = {.thread = thread, .owner = request->owner};
    struct pollfd wake = {.fd = thread->wake[0], .events = POLLIN};
    bool done = true;
    pthread_mutex_lock(&table_lock);
    waiter.next = waiters;
    waiters = &waiter;
    for (;;) {
        lock_range *conflict =
            conflict_locked(request->dev, request->ino, request->owner, request->type, request->start, request->end);
        if (conflict == nullptr) {
            range_set_locked(request->dev, request->ino, request->owner, request->pid, request->type, request->start,
                             request->end);
            request->error = 0;
            break;
        }
        if (request->owner.kind == OWNER_POSIX && deadlocks_locked(request->owner, conflict->owner)) {
            request->error = EDEADLK;
            break;
        }
        waiter.blocked_by = conflict->owner;
        if (darwin_signal_interrupts(thread)) {
            done = false;
            break;
        }
        int timeout = -1;
        if (request->deadline != 0) {
            uint64_t now = darwin_monotonic_ns();
            if (now >= request->deadline) {
                request->error = ETIMEDOUT;
                break;
            }
            uint64_t left = (request->deadline - now + 999999) / 1000000;
            timeout = left > INT32_MAX ? INT32_MAX : (int)left;
        }
        pthread_mutex_unlock(&table_lock);
        (void)poll(&wake, 1, timeout);
        char drain[64];
        while (read(wake.fd, drain, sizeof(drain)) > 0) {
        }
        pthread_mutex_lock(&table_lock);
    }
    for (lock_waiter **link = &waiters; *link != nullptr; link = &(*link)->next) {
        if (*link == &waiter) {
            *link = waiter.next;
            break;
        }
    }
    pthread_mutex_unlock(&table_lock);
    return done;
}

// Acquires, converts or releases a lock. Returns 0 or an errno value.
static int lock_set(lock_request *request, bool wait) {
    pthread_mutex_lock(&table_lock);
    lock_range *conflict = request->type == F_UNLCK ? nullptr
                                                    : conflict_locked(request->dev, request->ino, request->owner,
                                                                      request->type, request->start, request->end);
    if (conflict == nullptr) {
        range_set_locked(request->dev, request->ino, request->owner, request->pid, request->type, request->start,
                         request->end);
    }
    if (conflict != nullptr && wait && request->owner.kind == OWNER_FLOCK) {
        range_set_locked(request->dev, request->ino, request->owner, request->pid, F_UNLCK, 0, LOCK_END);
    }
    pthread_mutex_unlock(&table_lock);
    if (conflict == nullptr) {
        return 0;
    }
    if (!wait) {
        return request->owner.kind == OWNER_FLOCK ? EWOULDBLOCK : EAGAIN;
    }
    darwin_thread *thread = darwin_thread_current();
    request->thread = thread;
    for (;;) {
        if (darwin_block(lock_wait, request, sizeof(*request))) {
            return request->error;
        }
        if (darwin_signals_settle(true)) {
            return EINTR;
        }
    }
}

// Whether `file` is a vnode that can carry advisory locks, filling `info`.
static bool lockable(darwin_file *file, struct stat *info) {
    return file->fd >= 0 && !(file->fifo && file->path == nullptr) && fstat(file->fd, info) == 0 &&
           !S_ISSOCK(info->st_mode);
}

static int range_from_flock(darwin_file *file, const struct stat *info, const struct flock *lock, off_t *start_out,
                            off_t *end_out) {
    off_t base;
    switch (lock->l_whence) {
    case SEEK_SET:
        base = 0;
        break;
    case SEEK_CUR:
        base = lseek(file->fd, 0, SEEK_CUR);
        if (base < 0) {
            return errno;
        }
        break;
    case SEEK_END:
        base = info->st_size;
        break;
    default:
        return EINVAL;
    }
    off_t start;
    if (__builtin_add_overflow(base, lock->l_start, &start)) {
        return EOVERFLOW;
    }
    off_t end;
    if (lock->l_len == 0) {
        end = LOCK_END;
    } else if (lock->l_len > 0) {
        if (__builtin_add_overflow(start, lock->l_len - 1, &end)) {
            return EOVERFLOW;
        }
    } else {
        end = start - 1;
        start += lock->l_len;
    }
    if (start < 0 || end < start) {
        return EINVAL;
    }
    *start_out = start;
    *end_out = end;
    return 0;
}

int darwin_lock_fcntl(darwin_process *process, darwin_file *file, int command, void *argument) {
    struct flock *lock = argument;
    struct stat info;
    if (!lockable(file, &info)) {
        errno = EBADF;
        return -1;
    }
    bool ofd = command == F_OFD_GETLK || command == F_OFD_SETLK || command == F_OFD_SETLKW ||
               command == F_OFD_SETLKWTIMEOUT;
    lock_owner owner = ofd ? (lock_owner){.kind = OWNER_OFD, .owner = file}
                           : (lock_owner){.kind = OWNER_POSIX, .owner = process};
    lock_request request = {
        .dev = info.st_dev,
        .ino = info.st_ino,
        .owner = owner,
        .pid = ofd ? -1 : process->pid,
        .type = lock->l_type,
    };
    if (lock->l_type != F_RDLCK && lock->l_type != F_WRLCK && lock->l_type != F_UNLCK) {
        errno = EINVAL;
        return -1;
    }
    int error = range_from_flock(file, &info, lock, &request.start, &request.end);
    if (error != 0) {
        errno = error;
        return -1;
    }
    if (command == F_GETLK || command == F_OFD_GETLK) {
        pthread_mutex_lock(&table_lock);
        lock_range *conflict = lock->l_type == F_UNLCK ? nullptr
                                                       : conflict_locked(request.dev, request.ino, owner, lock->l_type,
                                                                         request.start, request.end);
        if (conflict == nullptr) {
            lock->l_type = F_UNLCK;
        } else {
            lock->l_type = conflict->type;
            lock->l_whence = SEEK_SET;
            lock->l_start = conflict->start;
            lock->l_len = conflict->end == LOCK_END ? 0 : conflict->end - conflict->start + 1;
            lock->l_pid = conflict->pid;
        }
        pthread_mutex_unlock(&table_lock);
        return 0;
    }
    int access = file->flags & O_ACCMODE;
    if ((lock->l_type == F_RDLCK && access == O_WRONLY) || (lock->l_type == F_WRLCK && access == O_RDONLY)) {
        errno = EBADF;
        return -1;
    }
    bool timed = command == F_SETLKWTIMEOUT || command == F_OFD_SETLKWTIMEOUT;
    if (timed) {
        const struct timespec *timeout = &((const struct flocktimeout *)argument)->timeout;
        request.deadline =
            darwin_monotonic_ns() + (uint64_t)timeout->tv_sec * 1000000000 + (uint64_t)timeout->tv_nsec;
    }
    bool wait = timed || command == F_SETLKW || command == F_OFD_SETLKW;
    error = lock_set(&request, wait);
    if (error != 0) {
        errno = error;
        return -1;
    }
    return 0;
}

static int flock_once(int fd, int operation) {
    darwin_file *file = darwin_fd_borrow(darwin_process_current(), fd);
    if (file == nullptr) {
        return -1;
    }
    struct stat info;
    if (!lockable(file, &info)) {
        darwin_file_put(file);
        errno = ENOTSUP;
        return -1;
    }
    short type;
    switch (operation & ~LOCK_NB) {
    case LOCK_SH:
        type = F_RDLCK;
        break;
    case LOCK_EX:
        type = F_WRLCK;
        break;
    case LOCK_UN:
        type = F_UNLCK;
        break;
    default:
        darwin_file_put(file);
        errno = EINVAL;
        return -1;
    }
    lock_request request = {
        .dev = info.st_dev,
        .ino = info.st_ino,
        .owner = {.kind = OWNER_FLOCK, .owner = file},
        .pid = -1,
        .type = type,
        .start = 0,
        .end = LOCK_END,
    };
    int error = lock_set(&request, (operation & LOCK_NB) == 0);
    darwin_file_put(file);
    if (error != 0) {
        errno = error;
        return -1;
    }
    return 0;
}

int shim_flock(int fd, int operation) {
    int result;
    do {
        result = flock_once(fd, operation);
    } while (darwin_call_restarts(result < 0 ? errno : 0));
    return result;
}
DARWIN_SHIM(flock)

int shim_lockf(int fd, int function, off_t size) {
    struct flock lock = {.l_whence = SEEK_CUR, .l_start = 0, .l_len = size};
    int command;
    switch (function) {
    case F_ULOCK:
        lock.l_type = F_UNLCK;
        command = F_SETLK;
        break;
    case F_LOCK:
        lock.l_type = F_WRLCK;
        command = F_SETLKW;
        break;
    case F_TLOCK:
        lock.l_type = F_WRLCK;
        command = F_SETLK;
        break;
    case F_TEST: {
        lock.l_type = F_WRLCK;
        darwin_process *process = darwin_process_current();
        darwin_file *file = darwin_fd_borrow(process, fd);
        if (file == nullptr) {
            return -1;
        }
        int result = darwin_lock_fcntl(process, file, F_GETLK, &lock);
        darwin_file_put(file);
        if (result == 0 && lock.l_type != F_UNLCK && lock.l_pid != process->pid) {
            errno = EAGAIN;
            return -1;
        }
        return result;
    }
    default:
        errno = EINVAL;
        return -1;
    }
    darwin_process *process = darwin_process_current();
    int result;
    do {
        darwin_file *file = darwin_fd_borrow(process, fd);
        if (file == nullptr) {
            return -1;
        }
        result = darwin_lock_fcntl(process, file, command, &lock);
        darwin_file_put(file);
    } while (darwin_call_restarts(result < 0 ? errno : 0));
    return result;
}
DARWIN_SHIM(lockf)

// MARK: - Release

void darwin_locks_fd_closed(darwin_process *process, darwin_file *file) {
    pthread_mutex_lock(&table_lock);
    bool held = false;
    for (lock_range *range = ranges; range != nullptr && !held; range = range->next) {
        held = range->owner.kind == OWNER_POSIX && range->owner.owner == process;
    }
    struct stat info;
    if (held && file->fd >= 0 && fstat(file->fd, &info) == 0) {
        range_set_locked(info.st_dev, info.st_ino, (lock_owner){.kind = OWNER_POSIX, .owner = process}, 0, F_UNLCK, 0,
                         LOCK_END);
    }
    pthread_mutex_unlock(&table_lock);
}

void darwin_locks_file_released(darwin_file *file) {
    pthread_mutex_lock(&table_lock);
    bool changed = false;
    for (lock_range **link = &ranges; *link != nullptr;) {
        lock_range *range = *link;
        if (range->owner.kind != OWNER_POSIX && range->owner.owner == file) {
            *link = range->next;
            free(range);
            changed = true;
        } else {
            link = &range->next;
        }
    }
    if (changed) {
        wake_waiters_locked();
    }
    pthread_mutex_unlock(&table_lock);
}
