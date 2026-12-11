#include "darwin_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// MARK: - Wait queues

void darwin_waitqueue_init(darwin_waitqueue *queue) {
    pthread_mutex_init(&queue->lock, nullptr);
    queue->head = nullptr;
}

void darwin_waitqueue_add(darwin_waitqueue *queue, darwin_waiter *waiter) {
    pthread_mutex_lock(&queue->lock);
    waiter->next = queue->head;
    queue->head = waiter;
    pthread_mutex_unlock(&queue->lock);
}

void darwin_waitqueue_remove(darwin_waitqueue *queue, darwin_waiter *waiter) {
    pthread_mutex_lock(&queue->lock);
    for (darwin_waiter **link = &queue->head; *link != nullptr; link = &(*link)->next) {
        if (*link == waiter) {
            *link = waiter->next;
            break;
        }
    }
    pthread_mutex_unlock(&queue->lock);
}

void darwin_waitqueue_wake(darwin_waitqueue *queue) {
    pthread_mutex_lock(&queue->lock);
    for (darwin_waiter *waiter = queue->head; waiter != nullptr; waiter = waiter->next) {
        char byte = 0;
        (void)write(waiter->thread->wake[1], &byte, 1);
    }
    pthread_mutex_unlock(&queue->lock);
}

// MARK: - Host files

static ssize_t host_read(darwin_file *file, void *buffer, size_t size) {
    if (file->stream && !file->host_nonblock) {
        struct pollfd descriptor = {.fd = file->fd, .events = POLLIN};
        if (poll(&descriptor, 1, 0) == 0) {
            errno = EAGAIN;
            return -1;
        }
    }
    ssize_t count = read(file->fd, buffer, size);
    if (count > 0 && file->pairing != nullptr &&
        darwin_pairing_blocks(file, true, &(struct iovec){.iov_base = buffer, .iov_len = (size_t)count}, 1,
                              (size_t)count)) {
        return -1;
    }
    return count;
}

static ssize_t host_write(darwin_file *file, const void *buffer, size_t size) {
    if (file->stream && !file->host_nonblock) {
        struct pollfd descriptor = {.fd = file->fd, .events = POLLOUT};
        if (poll(&descriptor, 1, 0) == 0) {
            errno = EAGAIN;
            return -1;
        }
    }
    if (file->fifo && size > PIPE_BUF) {
        size = PIPE_BUF;
    }
    if (file->pairing != nullptr &&
        darwin_pairing_blocks(file, false, &(struct iovec){.iov_base = (void *)buffer, .iov_len = size}, 1, size)) {
        return -1;
    }
    return write(file->fd, buffer, size);
}

static void host_release(darwin_file *file) {
    close(file->fd);
}

const darwin_file_ops darwin_host_file_ops = {
    .read = host_read,
    .write = host_write,
    .release = host_release,
};

darwin_file *darwin_file_create(int fd, int flags, darwin_mount *mount) {
    darwin_file *file = darwin_file_create_object(&darwin_host_file_ops, nullptr, flags, nullptr);
    file->fd = fd;
    file->mount = mount;
    struct stat info;
    if (fstat(fd, &info) == 0) {
        file->fifo = S_ISFIFO(info.st_mode);
        file->stream = file->fifo || S_ISSOCK(info.st_mode) || S_ISCHR(info.st_mode);
    }
    int host_flags = fcntl(fd, F_GETFL);
    file->host_nonblock = host_flags >= 0 && (host_flags & O_NONBLOCK) != 0;
    return file;
}

darwin_file *darwin_file_create_object(const darwin_file_ops *ops, void *object, int flags, const char *path) {
    darwin_file *file = calloc(1, sizeof(*file));
    atomic_init(&file->refs, 1);
    file->ops = ops;
    file->object = object;
    file->fd = -1;
    file->flags = flags;
    file->path = path == nullptr ? nullptr : strdup(path);
    file->stream = true;
    return file;
}

darwin_file *darwin_file_retain(darwin_file *file) {
    atomic_fetch_add_explicit(&file->refs, 1, memory_order_relaxed);
    return file;
}

void darwin_file_release(darwin_file *file) {
    if (atomic_fetch_sub_explicit(&file->refs, 1, memory_order_acq_rel) != 1) {
        return;
    }
    int saved = errno;
    darwin_locks_file_released(file);
    if (file->ops->release != nullptr) {
        file->ops->release(file);
    }
    free(file->path);
    free(file->pairing);
    free(file);
    errno = saved;
}

// MARK: - Descriptor table

int darwin_fd_install(darwin_process *process, darwin_file *file, int minimum, bool cloexec) {
    pthread_mutex_lock(&process->fd_lock);
    for (int fd = minimum < 0 ? 0 : minimum; fd < DARWIN_MAX_FDS; ++fd) {
        if (process->fds[fd] == nullptr) {
            process->fds[fd] = file;
            process->fd_flags[fd] = cloexec ? FD_CLOEXEC : 0;
            pthread_mutex_unlock(&process->fd_lock);
            return fd;
        }
    }
    pthread_mutex_unlock(&process->fd_lock);
    darwin_file_release(file);
    errno = EMFILE;
    return -1;
}

darwin_file *darwin_fd_get(darwin_process *process, int fd) {
    if (fd < 0 || fd >= DARWIN_MAX_FDS) {
        errno = EBADF;
        return nullptr;
    }
    pthread_mutex_lock(&process->fd_lock);
    darwin_file *file = process->fds[fd];
    if (file != nullptr) {
        darwin_file_retain(file);
    }
    pthread_mutex_unlock(&process->fd_lock);
    if (file == nullptr) {
        errno = EBADF;
        return nullptr;
    }
    return file;
}

static void file_release_held(void *file) {
    darwin_file_release(file);
}

void darwin_file_hold(darwin_file *file) {
    darwin_call_hold(file, file_release_held);
}

darwin_file *darwin_fd_borrow(darwin_process *process, int fd) {
    darwin_file *file = darwin_fd_get(process, fd);
    if (file != nullptr) {
        darwin_file_hold(file);
    }
    return file;
}

void darwin_file_put(darwin_file *file) {
    darwin_call_unhold(file);
    darwin_file_release(file);
}

// Releases the table's reference to `file`, which was descriptor `fd` of `process`.
static void fd_closed(darwin_process *process, int fd, darwin_file *file) {
    darwin_kqueues_fd_closed(process, fd);
    darwin_locks_fd_closed(process, file);
    darwin_file_release(file);
}

int darwin_fd_close_in(darwin_process *process, int fd) {
    if (fd < 0 || fd >= DARWIN_MAX_FDS) {
        errno = EBADF;
        return -1;
    }
    pthread_mutex_lock(&process->fd_lock);
    darwin_file *file = process->fds[fd];
    process->fds[fd] = nullptr;
    process->fd_flags[fd] = 0;
    pthread_mutex_unlock(&process->fd_lock);
    if (file == nullptr) {
        errno = EBADF;
        return -1;
    }
    fd_closed(process, fd, file);
    return 0;
}

static void close_matching(darwin_process *process, bool cloexec_only) {
    for (int fd = 0; fd < DARWIN_MAX_FDS; ++fd) {
        pthread_mutex_lock(&process->fd_lock);
        darwin_file *file = process->fds[fd];
        if (file != nullptr && cloexec_only && (process->fd_flags[fd] & FD_CLOEXEC) == 0) {
            file = nullptr;
        }
        if (file != nullptr) {
            process->fds[fd] = nullptr;
            process->fd_flags[fd] = 0;
        }
        pthread_mutex_unlock(&process->fd_lock);
        if (file != nullptr) {
            fd_closed(process, fd, file);
        }
    }
}

void darwin_fd_close_all(darwin_process *process) {
    close_matching(process, false);
}

void darwin_fd_close_on_exec(darwin_process *process) {
    close_matching(process, true);
}

void darwin_fd_copy(darwin_process *from, darwin_process *to) {
    pthread_mutex_lock(&from->fd_lock);
    for (int fd = 0; fd < DARWIN_MAX_FDS; ++fd) {
        if (from->fds[fd] != nullptr && from->fds[fd]->ops != &darwin_kqueue_ops) {
            to->fds[fd] = darwin_file_retain(from->fds[fd]);
            to->fd_flags[fd] = from->fd_flags[fd];
        }
    }
    pthread_mutex_unlock(&from->fd_lock);
}

int darwin_fd_dup2_in(darwin_process *process, int fd, int other) {
    if (other < 0 || other >= DARWIN_MAX_FDS) {
        return EBADF;
    }
    darwin_file *file = darwin_fd_get(process, fd);
    if (file == nullptr) {
        return EBADF;
    }
    pthread_mutex_lock(&process->fd_lock);
    darwin_file *previous = nullptr;
    if (fd != other) {
        previous = process->fds[other];
        process->fds[other] = file;
        process->fd_flags[other] = 0;
        file = nullptr;
    }
    pthread_mutex_unlock(&process->fd_lock);
    if (previous != nullptr) {
        fd_closed(process, other, previous);
    }
    if (file != nullptr) {
        darwin_file_release(file);
    }
    return 0;
}

int darwin_fd_close(int fd) {
    return darwin_fd_close_in(darwin_process_current(), fd);
}

int darwin_fd_host(int fd) {
    darwin_process *process = darwin_process_current();
    if (process == nullptr) {
        return fd;
    }
    darwin_file *file = darwin_fd_get(process, fd);
    int host = file == nullptr ? -1 : file->fd;
    if (file != nullptr) {
        darwin_file_release(file);
    }
    if (host < 0) {
        errno = EBADF;
    }
    return host;
}

int darwin_fd_host_dup(int fd) {
    darwin_process *process = darwin_process_current();
    if (process == nullptr) {
        return fcntl(fd, F_DUPFD_CLOEXEC, 0);
    }
    darwin_file *file = darwin_fd_get(process, fd);
    if (file == nullptr) {
        return -1;
    }
    int host = -1;
    if (file->fd < 0) {
        errno = EBADF;
    } else {
        host = fcntl(file->fd, F_DUPFD_CLOEXEC, 0);
    }
    darwin_file_release(file);
    return host;
}

// MARK: - Readiness

static short object_ready(darwin_file *file, short events) {
    return file->ops->poll == nullptr ? (short)(events & (POLLIN | POLLOUT)) : file->ops->poll(file, events);
}

// Fills `revents` without waiting and returns the number of ready entries. `host` has one slot per entry.
static int poll_once(darwin_poll_entry *entries, size_t count, struct pollfd *host, struct pollfd *wake, int timeout) {
    size_t host_count = 0;
    int ready = 0;
    for (size_t index = 0; index < count; ++index) {
        darwin_file *file = entries[index].file;
        entries[index].revents = 0;
        if (file == nullptr) {
            continue;
        }
        if (file->fd >= 0) {
            host[host_count++] = (struct pollfd){.fd = file->fd, .events = entries[index].events};
        } else {
            entries[index].revents = object_ready(file, entries[index].events);
            if (entries[index].revents != 0) {
                ready++;
            }
        }
    }
    if (wake != nullptr) {
        host[host_count++] = *wake;
    }
    if (ready > 0) {
        timeout = 0;
    }
    if (host_count > 0 && poll(host, (nfds_t)host_count, timeout) < 0 && errno != EINTR) {
        return -1;
    }
    size_t cursor = 0;
    for (size_t index = 0; index < count; ++index) {
        darwin_file *file = entries[index].file;
        if (file == nullptr || file->fd < 0) {
            continue;
        }
        entries[index].revents = host[cursor++].revents;
        if (entries[index].revents != 0) {
            ready++;
        }
    }
    if (wake != nullptr && (host[cursor].revents & POLLIN) != 0) {
        char drain[64];
        while (read(wake->fd, drain, sizeof(drain)) > 0) {
        }
    }
    return ready;
}

typedef struct {
    darwin_thread *thread;
    darwin_poll_entry *entries;
    size_t count;
    struct pollfd *host;
    darwin_waiter *waiters;
    int timeout;
    int ready;
} poll_request;

static bool poll_released(void *argument) {
    poll_request *request = argument;
    for (size_t index = 0; index < request->count; ++index) {
        darwin_file *file = request->entries[index].file;
        request->waiters[index] = (darwin_waiter){.thread = request->thread};
        if (file != nullptr && file->fd < 0 && file->ops->waitqueue != nullptr) {
            darwin_waitqueue_add(file->ops->waitqueue(file), &request->waiters[index]);
        }
    }
    uint64_t deadline = request->timeout < 0 ? 0 : darwin_monotonic_ns() + (uint64_t)request->timeout * 1000000;
    struct pollfd wake = {.fd = request->thread->wake[0], .events = POLLIN};
    bool done = true;
    for (;;) {
        int timeout = -1;
        if (request->timeout >= 0) {
            uint64_t now = darwin_monotonic_ns();
            timeout = now >= deadline ? 0 : (int)((deadline - now + 999999) / 1000000);
        }
        if (darwin_signal_interrupts(request->thread)) {
            done = false;
            break;
        }
        int ready = poll_once(request->entries, request->count, request->host, &wake, timeout);
        if (ready != 0 || timeout == 0) {
            request->ready = ready;
            break;
        }
    }
    for (size_t index = 0; index < request->count; ++index) {
        darwin_file *file = request->entries[index].file;
        if (file != nullptr && file->fd < 0 && file->ops->waitqueue != nullptr) {
            darwin_waitqueue_remove(file->ops->waitqueue(file), &request->waiters[index]);
        }
    }
    return done;
}

int darwin_files_poll(darwin_poll_entry *entries, size_t count, int timeout_ms) {
    struct pollfd *host = darwin_call_alloc((count + 1) * sizeof(*host));
    int ready = poll_once(entries, count, host, nullptr, 0);
    if (ready != 0 || timeout_ms == 0) {
        darwin_call_free(host);
        return ready;
    }
    // The wait runs released, so everything it touches must live in host memory.
    darwin_poll_entry *copy = darwin_call_alloc(count * sizeof(*copy));
    memcpy(copy, entries, count * sizeof(*copy));
    poll_request request = {
        .thread = darwin_thread_current(),
        .entries = copy,
        .count = count,
        .host = host,
        .waiters = darwin_call_alloc(count * sizeof(darwin_waiter)),
        .timeout = timeout_ms,
    };
    uint64_t deadline = timeout_ms < 0 ? 0 : darwin_monotonic_ns() + (uint64_t)timeout_ms * 1000000;
    bool done;
    while (!(done = darwin_block(poll_released, &request, sizeof(request))) &&
           !darwin_signal_interrupts(request.thread)) {
        if (timeout_ms >= 0) {
            uint64_t now = darwin_monotonic_ns();
            request.timeout = now >= deadline ? 0 : (int)((deadline - now + 999999) / 1000000);
        }
    }
    memcpy(entries, copy, count * sizeof(*copy));
    darwin_call_free(copy);
    darwin_call_free(host);
    darwin_call_free(request.waiters);
    if (!done) {
        errno = EINTR;
        return -1;
    }
    return request.ready;
}

// MARK: - Reads and writes

int darwin_file_wait(darwin_file *file, short events, int timeout_ms, bool restartable) {
    darwin_poll_entry entry = {.file = file, .events = events};
    int ready = darwin_files_poll(&entry, 1, timeout_ms);
    if (ready > 0) {
        return 0;
    }
    if (ready == 0) {
        errno = EAGAIN;
        return -1;
    }
    if (darwin_signals_settle(restartable)) {
        errno = EINTR;
        return -1;
    }
    return 0;
}

int darwin_file_wait_io(darwin_file *file, short events, uint64_t start) {
    int timeout = events == POLLIN ? file->receive_timeout_ms : file->send_timeout_ms;
    if (timeout > 0) {
        uint64_t elapsed = (darwin_monotonic_ns() - start) / 1000000;
        if (elapsed >= (uint64_t)timeout) {
            errno = EAGAIN;
            return -1;
        }
        timeout -= (int)elapsed;
    } else {
        timeout = -1;
    }
    return darwin_file_wait(file, events, timeout, true);
}

ssize_t darwin_file_read(darwin_file *file, void *buffer, size_t size) {
    if ((file->flags & O_ACCMODE) == O_WRONLY) {
        errno = EBADF;
        return -1;
    }
    uint64_t start = darwin_monotonic_ns();
    for (;;) {
        ssize_t count = file->ops->read(file, buffer, size);
        if (count >= 0 || errno != EAGAIN || !file->stream) {
            return count;
        }
        if ((file->flags & O_NONBLOCK) != 0 || darwin_file_wait_io(file, POLLIN, start) != 0) {
            return -1;
        }
    }
}

void darwin_file_sigpipe(darwin_file *file) {
    if (file->nosigpipe) {
        return;
    }
    darwin_thread *thread = darwin_thread_current();
    darwin_container *container = thread->process->container;
    pthread_mutex_lock(&container->lock);
    darwin_signal_post_locked(thread->process, thread, SIGPIPE);
    pthread_mutex_unlock(&container->lock);
}

ssize_t darwin_file_write(darwin_file *file, const void *buffer, size_t size) {
    if ((file->flags & O_ACCMODE) == O_RDONLY) {
        errno = EBADF;
        return -1;
    }
    size_t done = 0;
    uint64_t start = darwin_monotonic_ns();
    do {
        ssize_t count = file->ops->write(file, (const char *)buffer + done, size - done);
        if (count > 0) {
            done += (size_t)count;
            if (!file->stream) {
                break;
            }
            continue;
        }
        if (count < 0 && errno == EPIPE) {
            darwin_file_sigpipe(file);
            errno = EPIPE;
            return done > 0 ? (ssize_t)done : -1;
        }
        if (count == 0 || errno != EAGAIN || !file->stream) {
            return done > 0 ? (ssize_t)done : count;
        }
        if ((file->flags & O_NONBLOCK) != 0) {
            if (done > 0) {
                break;
            }
            errno = EAGAIN;
            return -1;
        }
        if (darwin_file_wait_io(file, POLLOUT, start) != 0) {
            return done > 0 ? (ssize_t)done : -1;
        }
    } while (done < size);
    return (ssize_t)done;
}

ssize_t darwin_fd_read(int fd, void *buffer, size_t size) {
    ssize_t result;
    do {
        darwin_file *file = darwin_fd_borrow(darwin_process_current(), fd);
        if (file == nullptr) {
            return -1;
        }
        result = darwin_file_read(file, buffer, size);
        darwin_file_put(file);
    } while (darwin_call_restarts(result < 0 ? errno : 0));
    return result;
}

ssize_t darwin_fd_write(int fd, const void *buffer, size_t size) {
    ssize_t result;
    do {
        darwin_file *file = darwin_fd_borrow(darwin_process_current(), fd);
        if (file == nullptr) {
            return -1;
        }
        result = darwin_file_write(file, buffer, size);
        darwin_file_put(file);
    } while (darwin_call_restarts(result < 0 ? errno : 0));
    return result;
}
