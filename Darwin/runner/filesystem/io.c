#include "runner/filesystem/vfd.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/kqueue.h"
#include "runner/filesystem/resolve.h"
#include "runner/process/process.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/copy.h"
#include "shared/fs_client.h"
#include "shared/volume.h"
#include "shared/wait.h"

#include <fcntl.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/select.h>
#include <unistd.h>

extern int fdatasync(int);

// MARK: - Any descriptor

ssize_t darwin_fd_read(int fd, void *buffer, size_t size) {
    return darwin_vfd_is_virtual(fd) ? shim_result(darwin_vfd_read(fd, buffer, size)) : wait_read(fd, buffer, size);
}
DARWIN_ENTRY(darwin_fd_read)

ssize_t darwin_fd_write(int fd, const void *buffer, size_t size) {
    return darwin_vfd_is_virtual(fd) ? shim_result(darwin_vfd_write(fd, buffer, size)) : wait_write(fd, buffer, size);
}
DARWIN_ENTRY(darwin_fd_write)

ssize_t darwin_fd_pread(int fd, void *buffer, size_t size, off_t offset) {
    return darwin_vfd_is_virtual(fd) ? shim_result(darwin_vfd_pread(fd, buffer, size, offset))
                                     : wait_pread(fd, buffer, size, offset);
}
DARWIN_ENTRY(darwin_fd_pread)

off_t darwin_fd_seek(int fd, off_t offset, int whence) {
    return darwin_vfd_is_virtual(fd) ? shim_result(darwin_vfd_lseek(fd, offset, whence)) : lseek(fd, offset, whence);
}
DARWIN_ENTRY(darwin_fd_seek)

int darwin_fd_truncate(int fd, off_t size) {
    return darwin_vfd_is_virtual(fd) ? shim_result(darwin_vfd_ftruncate(fd, size)) : ftruncate(fd, size);
}
DARWIN_ENTRY(darwin_fd_truncate)

// MARK: - Calls

int darwin_vfd_ioctl(int fd, unsigned long request, void *argument) {
    return copy_ioctl(request, argument,
                      ^int(void *copy) { return shim_result(darwin_vfd_control(fd, request, copy)); });
}
DARWIN_ENTRY(darwin_vfd_ioctl)

// A worker has its own of those that it leaves out.

static ssize_t shim_read(int fd, void *buffer, size_t size) {
    if (darwin_vfd_is_virtual(fd)) {
        return shim_result(darwin_vfd_read(fd, buffer, size));
    }
    return darwin_fd_visible(fd) ? wait_read(fd, buffer, size) : -1;
}
DARWIN_CALL_CANCELABLE(read)

static ssize_t shim_write(int fd, const void *buffer, size_t size) {
    if (darwin_vfd_is_virtual(fd)) {
        return shim_result(darwin_vfd_write(fd, buffer, size));
    }
    if (!darwin_fd_visible(fd)) {
        return -1;
    }
    return wait_write(fd, buffer, size);
}
DARWIN_CALL_CANCELABLE(write)

static ssize_t shim_pread(int fd, void *buffer, size_t size, off_t offset) {
    if (darwin_vfd_is_virtual(fd)) {
        return shim_result(darwin_vfd_pread(fd, buffer, size, offset));
    }
    return darwin_fd_visible(fd) ? wait_pread(fd, buffer, size, offset) : -1;
}
DARWIN_CALL_CANCELABLE(pread)

static ssize_t shim_pwrite(int fd, const void *buffer, size_t size, off_t offset) {
    if (darwin_vfd_is_virtual(fd)) {
        return shim_result(darwin_vfd_pwrite(fd, buffer, size, offset));
    }
    return darwin_fd_visible(fd) ? wait_pwrite(fd, buffer, size, offset) : -1;
}
#ifndef DARWIN_WORKER
DARWIN_CALL_CANCELABLE(pwrite)

static ssize_t shim_readv(int fd, const struct iovec *vectors, int count) {
    if (darwin_vfd_is_virtual(fd)) {
        return shim_result(darwin_vfd_readv(fd, vectors, count));
    }
    return darwin_fd_visible(fd) ? wait_readv(fd, vectors, count) : -1;
}
DARWIN_CALL_CANCELABLE(readv)
#endif

static ssize_t shim_writev(int fd, const struct iovec *vectors, int count) {
    if (darwin_vfd_is_virtual(fd)) {
        return shim_result(darwin_vfd_writev(fd, vectors, count));
    }
    if (!darwin_fd_visible(fd)) {
        return -1;
    }
    return wait_writev(fd, vectors, count);
}
#ifndef DARWIN_WORKER
DARWIN_CALL_CANCELABLE(writev)
#endif

// The guard is only a check.
static ssize_t shim_guarded_write_np(int fd, const void *, const void *buffer, size_t size) {
    return shim_write(fd, buffer, size);
}
DARWIN_CALL(guarded_write_np)

static ssize_t shim_guarded_pwrite_np(int fd, const void *, const void *buffer, size_t size, off_t offset) {
    return shim_pwrite(fd, buffer, size, offset);
}
DARWIN_CALL(guarded_pwrite_np)

static ssize_t shim_guarded_writev_np(int fd, const void *, const struct iovec *vectors, int count) {
    return shim_writev(fd, vectors, count);
}
DARWIN_CALL(guarded_writev_np)

static ssize_t shim_preadv(int fd, const struct iovec *vectors, int count, off_t offset) {
    if (darwin_vfd_is_virtual(fd)) {
        return shim_result(darwin_vfd_preadv(fd, vectors, count, offset));
    }
    return darwin_fd_visible(fd) ? wait_preadv(fd, vectors, count, offset) : -1;
}
DARWIN_CALL_CANCELABLE(preadv)

static ssize_t shim_pwritev(int fd, const struct iovec *vectors, int count, off_t offset) {
    if (darwin_vfd_is_virtual(fd)) {
        return shim_result(darwin_vfd_pwritev(fd, vectors, count, offset));
    }
    return darwin_fd_visible(fd) ? wait_pwritev(fd, vectors, count, offset) : -1;
}
DARWIN_CALL_CANCELABLE(pwritev)

static off_t shim_lseek(int fd, off_t offset, int whence) {
    if (darwin_vfd_is_virtual(fd)) {
        return shim_result(darwin_vfd_lseek(fd, offset, whence));
    }
    return darwin_fd_visible(fd) ? (lseek)(fd, offset, whence) : -1;
}
DARWIN_CALL(lseek)

static int shim_ftruncate(int fd, off_t length) {
    if (darwin_vfd_is_virtual(fd)) {
        return shim_result(darwin_vfd_ftruncate(fd, length));
    }
    return darwin_fd_visible(fd) ? (ftruncate)(fd, length) : -1;
}
DARWIN_CALL(ftruncate)

static int shim_fsync(int fd) {
    if (darwin_vfd_is_virtual(fd)) {
        return shim_result(darwin_vfd_fsync(fd, false));
    }
    return darwin_fd_visible(fd) ? wait_fsync(fd) : -1;
}
DARWIN_CALL_CANCELABLE(fsync)

static int shim_fdatasync(int fd) {
    if (darwin_vfd_is_virtual(fd)) {
        return shim_result(darwin_vfd_fsync(fd, false));
    }
    return darwin_fd_visible(fd) ? wait_fdatasync(fd) : -1;
}
DARWIN_CALL(fdatasync)

static int shim_flock(int fd, int operation) {
    if (darwin_vfd_is_virtual(fd)) {
        return shim_result(darwin_vfd_flock(fd, operation));
    }
    if (!darwin_fd_visible(fd)) {
        return -1;
    }
    return wait_flock(fd, operation);
}
DARWIN_CALL(flock)

static int control(int fd, int command, intptr_t argument) {
    return darwin_vfd_is_virtual(fd) ? shim_result(darwin_vfd_fcntl(fd, command, argument))
                                     : wait_fcntl(fd, command, (uintptr_t)argument);
}

static int shim_lockf(int fd, int operation, off_t size) {
    if (!darwin_fd_visible(fd)) {
        return -1;
    }
    struct flock range = {.l_type = operation == F_ULOCK ? F_UNLCK : F_WRLCK, .l_whence = SEEK_CUR, .l_len = size};
    switch (operation) {
    case F_ULOCK:
    case F_TLOCK:
        return control(fd, F_SETLK, (intptr_t)&range);
    case F_LOCK:
        return control(fd, F_SETLKW, (intptr_t)&range);
    case F_TEST:
        if (control(fd, F_GETLK, (intptr_t)&range) != 0) {
            return -1;
        }
        return range.l_type == F_UNLCK ? 0 : shim_fail(EAGAIN);
    default:
        return shim_fail(EINVAL);
    }
}
DARWIN_CALL_CANCELABLE(lockf)

static long shim_fpathconf(int fd, int name) {
    DARWIN_NODE(node);
    return darwin_fd_find(fd, &node, false) ? darwin_node_ops(&node)->pathconf(&node, fd, name) : -1;
}
DARWIN_CALL(fpathconf)

#ifndef DARWIN_WORKER
// MARK: - Waiting

static int poll_files(struct pollfd *files, nfds_t count, int timeout) {
    bool any_virtual = false;
    bool any_ready = false;
    for (nfds_t i = 0; i < count; ++i) {
        if (files[i].fd >= 0 && darwin_vfd_is_virtual(files[i].fd)) {
            any_virtual = true;
            if (darwin_vfd_poll_events(files[i].fd, files[i].events) != 0) {
                any_ready = true;
            }
        }
    }
    if (!any_virtual) {
        return wait_poll(files, count, timeout);
    }
    struct pollfd *host;
    HOST_CALL((host = runtime_calloc(count, sizeof(*host))) ? 0 : -1);
    if (!host) {
        errno = ENOMEM;
        return -1;
    }
    for (nfds_t i = 0; i < count; ++i) {
        host[i] = files[i];
        if (host[i].fd >= 0 && darwin_vfd_is_virtual(host[i].fd)) {
            host[i].fd = -1;
            host[i].revents = 0;
        }
    }
    int n = HOST_CALL(wait_poll(host, count, any_ready ? 0 : timeout));
    if (n < 0) {
        runtime_free(host);
        return shim_result(n);
    }
    int ready = 0;
    for (nfds_t i = 0; i < count; ++i) {
        if (files[i].fd >= 0 && darwin_vfd_is_virtual(files[i].fd)) {
            files[i].revents = darwin_vfd_poll_events(files[i].fd, files[i].events);
        } else {
            files[i].revents = host[i].revents;
        }
        if (files[i].revents != 0) {
            ++ready;
        }
    }
    runtime_free(host);
    return ready;
}

static int shim_poll(struct pollfd *files, nfds_t count, int timeout) {
    if (!darwin_fd_poll_permitted(count)) {
        return shim_fail(EINVAL);
    }
    return copy_poll(files, count, ^int(struct pollfd *copy) { return poll_files(copy, count, timeout); });
}
DARWIN_CALL_CANCELABLE(poll)

static int runner_pselect(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds,
                          const struct timespec *timeout, const sigset_t *mask) {
    size_t words = (size_t)howmany(nfds, NFDBITS);
    bool any_virtual = false;
    bool any_ready = false;
    for (int fd = 0; fd < nfds; ++fd) {
        if (!darwin_vfd_is_virtual(fd)) {
            continue;
        }
        bool r = readfds && FD_ISSET(fd, readfds);
        bool w = writefds && FD_ISSET(fd, writefds);
        bool e = exceptfds && FD_ISSET(fd, exceptfds);
        if (r || w || e) {
            any_virtual = true;
            if (r || w) {
                any_ready = true;
            }
        }
    }
    if (!any_virtual) {
        return wait_pselect(nfds, readfds, writefds, exceptfds, timeout, mask);
    }
    fd_mask *ar = runtime_calloc(words, sizeof(fd_mask));
    fd_mask *aw = runtime_calloc(words, sizeof(fd_mask));
    if (!ar || !aw) {
        runtime_free(ar);
        runtime_free(aw);
        errno = ENOMEM;
        return -1;
    }
    int host_max = 0;
    for (int fd = 0; fd < nfds; ++fd) {
        if (darwin_vfd_is_virtual(fd)) {
            if (readfds && FD_ISSET(fd, readfds)) {
                FD_SET(fd, (fd_set *)ar);
                FD_CLR(fd, readfds);
            }
            if (writefds && FD_ISSET(fd, writefds)) {
                FD_SET(fd, (fd_set *)aw);
                FD_CLR(fd, writefds);
            }
            if (exceptfds && FD_ISSET(fd, exceptfds)) {
                FD_CLR(fd, exceptfds);
            }
        } else if ((readfds && FD_ISSET(fd, readfds)) || (writefds && FD_ISSET(fd, writefds)) ||
                   (exceptfds && FD_ISSET(fd, exceptfds))) {
            host_max = fd + 1;
        }
    }
    struct timespec zero = {};
    int total = 0;
    if (host_max > 0 || !any_ready) {
        total = wait_pselect(host_max, readfds, writefds, exceptfds, any_ready ? &zero : timeout, mask);
        if (total < 0) {
            runtime_free(ar);
            runtime_free(aw);
            return -1;
        }
    }
    for (int fd = 0; fd < nfds; ++fd) {
        if (readfds && FD_ISSET(fd, (fd_set *)ar)) {
            FD_SET(fd, readfds);
            ++total;
        }
        if (writefds && FD_ISSET(fd, (fd_set *)aw)) {
            FD_SET(fd, writefds);
            ++total;
        }
    }
    runtime_free(ar);
    runtime_free(aw);
    return total;
}

static int shim_select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, struct timeval *timeout) {
    struct timeval interval;
    struct timespec ts;
    if (timeout) {
        if (!copyin(timeout, &interval, sizeof(interval))) {
            return -1;
        }
        if (interval.tv_sec < 0 || interval.tv_usec < 0 || interval.tv_usec >= 1000000) {
            errno = EINVAL;
            return -1;
        }
        TIMEVAL_TO_TIMESPEC(&interval, &ts);
    }
    const struct timespec *limit = timeout ? &ts : nullptr;
    return copy_select(nfds, readfds, writefds, exceptfds,
                       ^int(int count, fd_set *readable, fd_set *writable, fd_set *failed) {
                           return runner_pselect(count, readable, writable, failed, limit, nullptr);
                       });
}
DARWIN_CALL_CANCELABLE(select)

static int shim_pselect(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, const struct timespec *timeout,
                        const sigset_t *mask) {
    struct timespec ts;
    sigset_t blocked;
    if ((timeout && !copyin(timeout, &ts, sizeof(ts))) || (mask && !copyin(mask, &blocked, sizeof(blocked)))) {
        return -1;
    }
    if (mask) {
        blocked = darwin_blockable(blocked);
    }
    const struct timespec *limit = timeout ? &ts : nullptr;
    const sigset_t *waiting = mask ? &blocked : nullptr;
    return copy_select(nfds, readfds, writefds, exceptfds,
                       ^int(int count, fd_set *readable, fd_set *writable, fd_set *failed) {
                           return runner_pselect(count, readable, writable, failed, limit, waiting);
                       });
}
DARWIN_CALL_CANCELABLE(pselect)

#endif

// MARK: - Memory mappings

void *darwin_vfd_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset) {
    void *mapped;
    int result = darwin_vfd_map(address, size, protection, flags, fd, offset, &mapped);
    return shim_result(result) < 0 ? MAP_FAILED : mapped;
}
DARWIN_ENTRY(darwin_vfd_mmap)

void *darwin_vfd_map_host(void *address, size_t size, int protection, int flags, int fd, off_t offset) {
    void *mapped;
    int result = darwin_map_host(address, size, protection, flags, fd, offset, &mapped);
    return shim_result(result) < 0 ? MAP_FAILED : mapped;
}

static bool single_extent(int fd, size_t size, int *image_fd_out, off_t *offset_out) {
    darwin_vfd_file file;
    return darwin_vfd_get_file(fd, &file) &&
           fs_client_single_extent(file.client, file.ino, size, image_fd_out, offset_out);
}

void *darwin_fd_map(int fd, size_t size) {
    int image_fd = -1;
    off_t offset = 0;
    if (single_extent(fd, size, &image_fd, &offset)) {
        return darwin_vfd_map_host(nullptr, size, PROT_READ, MAP_PRIVATE, image_fd, offset);
    }
    return darwin_vfd_is_virtual(fd) ? darwin_vfd_mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0)
                                     : darwin_vfd_map_host(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
}
DARWIN_ENTRY(darwin_fd_map)

#ifndef DARWIN_WORKER
static int shim_munmap(void *address, size_t size) {
    return shim_result(darwin_unmap_host(address, size));
}
DARWIN_CALL(munmap)
#endif

static int shim_msync(void *address, size_t size, int flags) {
    return shim_result(darwin_vfd_msync(address, size, flags));
}
DARWIN_CALL_CANCELABLE(msync)

// MARK: - Kernel events

int shim_kevent(int fd, const struct kevent *changes, int change_count, struct kevent *events, int event_count,
                const struct timespec *timeout) {
    struct timespec interval;
    if (timeout && !copyin(timeout, &interval, sizeof(interval))) {
        return -1;
    }
    kevent_call call = {.fd = fd, .type = KEVENT_LEGACY};
    return shim_result(darwin_kevent(&call, (const uint8_t *)changes, change_count, (uint8_t *)events, event_count,
                                     timeout ? &interval : nullptr));
}
DARWIN_CALL(kevent)

static int shim_kevent64(int fd, const struct kevent64_s *changes, int change_count, struct kevent64_s *events,
                         int event_count, unsigned flags, const struct timespec *timeout) {
    struct timespec interval;
    if (timeout && !copyin(timeout, &interval, sizeof(interval))) {
        return -1;
    }
    kevent_call call = {.fd = fd, .type = KEVENT_64, .flags = flags};
    return shim_result(darwin_kevent(&call, (const uint8_t *)changes, change_count, (uint8_t *)events, event_count,
                                     timeout ? &interval : nullptr));
}
DARWIN_CALL(kevent64)

static int shim_kevent_qos(int fd, const void *changes, int change_count, void *events, int event_count, void *data_out,
                           size_t *data_available, unsigned flags) {
    kevent_call call = {
        .fd = fd, .type = KEVENT_QOS, .flags = flags, .data_out = data_out, .data_available = data_available};
    return shim_result(darwin_kevent(&call, changes, change_count, events, event_count, nullptr));
}
DARWIN_CALL(kevent_qos)
