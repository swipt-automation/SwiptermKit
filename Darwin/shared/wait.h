#pragma once

#include "shared/gate.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/event.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>

// The system calls that block, none of which is a cancellation point. A signal ends them, and unless they are in the
// second group the entry then makes the call again where XNU would. When only the host interrupted one in a worker, the
// entry makes those of DARWIN_WAIT_RESTARTING and gate_undisturbed again, and the caller deals with the others.

#define DARWIN_WAIT_0(call, a, b, c, d, e, f, g, h, ...)                                                               \
    gate_wait((uintptr_t)(a), (uintptr_t)(b), (uintptr_t)(c), (uintptr_t)(d), (uintptr_t)(e), (uintptr_t)(f),          \
              (uintptr_t)(g), (uintptr_t)(h), call)
#define DARWIN_WAIT(call, ...) DARWIN_WAIT_0(call, __VA_ARGS__, 0, 0, 0, 0, 0, 0, 0, 0)
#define DARWIN_WAIT_RESTARTING(call, ...) gate_restarts(DARWIN_WAIT(call, __VA_ARGS__))

static inline intptr_t gate_restarts(intptr_t result) {
    if (result == -1 && errno == EINTR) {
        darwin_gate *gate = darwin_gate_current();
        if (gate) {
            gate->restarts = true;
        }
    }
    return result;
}

// Whether only the host interrupted a wait, as it does when a debugger attaches or detaches. A worker then goes on
// waiting.
static inline bool wait_interrupted_by_host(void) {
#ifdef DARWIN_WORKER
    return !gate_was_interrupted(darwin_gate_current());
#else
    return false;
#endif
}

static inline bool wait_disturbed(intptr_t result) {
    return result == -1 && errno == EINTR && wait_interrupted_by_host();
}

// For a call that XNU never makes again after a signal.
static inline intptr_t gate_undisturbed(intptr_t result) {
    return wait_disturbed(result) ? gate_restarts(result) : result;
}

// Fails like one of these.
static inline int wait_interrupted(void) {
    errno = EINTR;
    return (int)gate_restarts(-1);
}

static inline ssize_t wait_read(int fd, void *buffer, size_t size) {
    return DARWIN_WAIT_RESTARTING(SYS_read_nocancel, fd, buffer, size);
}

static inline ssize_t wait_write(int fd, const void *buffer, size_t size) {
    return DARWIN_WAIT_RESTARTING(SYS_write_nocancel, fd, buffer, size);
}

static inline ssize_t wait_pread(int fd, void *buffer, size_t size, off_t offset) {
    return DARWIN_WAIT_RESTARTING(SYS_pread_nocancel, fd, buffer, size, offset);
}

static inline ssize_t wait_pwrite(int fd, const void *buffer, size_t size, off_t offset) {
    return DARWIN_WAIT_RESTARTING(SYS_pwrite_nocancel, fd, buffer, size, offset);
}

static inline ssize_t wait_readv(int fd, const struct iovec *vectors, int count) {
    return DARWIN_WAIT_RESTARTING(SYS_readv_nocancel, fd, vectors, count);
}

static inline ssize_t wait_writev(int fd, const struct iovec *vectors, int count) {
    return DARWIN_WAIT_RESTARTING(SYS_writev_nocancel, fd, vectors, count);
}

static inline ssize_t wait_preadv(int fd, const struct iovec *vectors, int count, off_t offset) {
    return DARWIN_WAIT_RESTARTING(SYS_preadv_nocancel, fd, vectors, count, offset);
}

static inline ssize_t wait_pwritev(int fd, const struct iovec *vectors, int count, off_t offset) {
    return DARWIN_WAIT_RESTARTING(SYS_pwritev_nocancel, fd, vectors, count, offset);
}

static inline int wait_flock(int fd, int operation) {
    return (int)DARWIN_WAIT_RESTARTING(SYS_flock, fd, operation);
}

static inline int wait_fcntl(int fd, int command, uintptr_t argument) {
    return (int)DARWIN_WAIT_RESTARTING(SYS_fcntl_nocancel, fd, command, argument);
}

static inline int wait_ioctl(int fd, unsigned long request, uintptr_t argument) {
    return (int)DARWIN_WAIT_RESTARTING(SYS_ioctl, fd, request, argument);
}

static inline int wait_accept(int fd, struct sockaddr *address, socklen_t *length) {
    return (int)DARWIN_WAIT_RESTARTING(SYS_accept_nocancel, fd, address, length);
}

static inline ssize_t wait_recvfrom(int fd, void *buffer, size_t size, int flags, struct sockaddr *address,
                                    socklen_t *length) {
    return DARWIN_WAIT_RESTARTING(SYS_recvfrom_nocancel, fd, buffer, size, flags, address, length);
}

static inline ssize_t wait_recvmsg(int fd, struct msghdr *message, int flags) {
    return DARWIN_WAIT_RESTARTING(SYS_recvmsg_nocancel, fd, message, flags);
}

static inline ssize_t wait_sendto(int fd, const void *buffer, size_t size, int flags, const struct sockaddr *address,
                                  socklen_t length) {
    return DARWIN_WAIT_RESTARTING(SYS_sendto_nocancel, fd, buffer, size, flags, address, length);
}

static inline ssize_t wait_sendmsg(int fd, const struct msghdr *message, int flags) {
    return DARWIN_WAIT_RESTARTING(SYS_sendmsg_nocancel, fd, message, flags);
}

static inline pid_t wait_wait4(pid_t process, int *status, int options, struct rusage *usage) {
    return (pid_t)DARWIN_WAIT_RESTARTING(SYS_wait4_nocancel, process, status, options, usage);
}

static inline int wait_waitid(idtype_t type, id_t id, siginfo_t *info, int options) {
    return (int)DARWIN_WAIT_RESTARTING(SYS_waitid_nocancel, type, id, info, options);
}

// MARK: - Not made again

// The file can be there already when a call that has to create it is interrupted.
static inline intptr_t gate_opened(intptr_t result, int flags) {
    return (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL) ? result : gate_undisturbed(result);
}

static inline int wait_open(const char *path, int flags, mode_t mode) {
    return (int)gate_opened(DARWIN_WAIT(SYS_open_nocancel, path, flags, mode), flags);
}

static inline int wait_openat(int fd, const char *path, int flags, mode_t mode) {
    return (int)gate_opened(DARWIN_WAIT(SYS_openat_nocancel, fd, path, flags, mode), flags);
}

static inline int wait_openat_dprotected_np(int fd, const char *path, int flags, int protection_class,
                                            int protection_flags, mode_t mode) {
    intptr_t result = DARWIN_WAIT(SYS_openat_dprotected_np, fd, path, flags, protection_class, protection_flags, mode);
    return (int)gate_opened(result, flags);
}

static inline int wait_fsync(int fd) {
    return (int)gate_undisturbed(DARWIN_WAIT(SYS_fsync_nocancel, fd));
}

static inline int wait_fdatasync(int fd) {
    return (int)gate_undisturbed(DARWIN_WAIT(SYS_fdatasync, fd));
}

static inline int wait_poll(struct pollfd *files, nfds_t count, int timeout) {
    return (int)DARWIN_WAIT(SYS_poll_nocancel, files, count, timeout);
}

// The connection goes on without the call that made it, which would fail if it was made again.
static inline int gate_connected(int fd, int result) {
    if (!wait_disturbed(result)) {
        return result;
    }
    struct pollfd file = {.fd = fd, .events = POLLOUT};
    do {
        result = wait_poll(&file, 1, -1);
    } while (wait_disturbed(result));
    int error = 0;
    if (result < 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &(socklen_t){sizeof(error)}) != 0) {
        return -1;
    }
    if (error) {
        errno = error;
        return -1;
    }
    return 0;
}

static inline int wait_connect(int fd, const struct sockaddr *address, socklen_t length) {
    return gate_connected(fd, (int)DARWIN_WAIT(SYS_connect_nocancel, fd, address, length));
}

static inline int wait_connectx(int fd, const sa_endpoints_t *endpoints, sae_associd_t association, unsigned flags,
                                const struct iovec *vectors, unsigned count, size_t *sent, sae_connid_t *connection) {
    int result = (int)DARWIN_WAIT(SYS_connectx, fd, endpoints, association, flags, vectors, count, sent, connection);
    // XNU reports that it sent nothing when it was interrupted while it queued the data, even if it took some
    // (xnu-12377.121.6, bsd/netinet/tcp_usrreq.c, tcp_usr_connectx_common).
    return vectors ? result : gate_connected(fd, result);
}

static inline int wait_select(int count, fd_set *read, fd_set *write, fd_set *error, struct timeval *timeout) {
    return (int)DARWIN_WAIT(SYS_select_nocancel, count, read, write, error, timeout);
}

static inline int wait_kevent(int queue, const struct kevent *changes, int change_count, struct kevent *events,
                              int event_count, const struct timespec *timeout) {
    return (int)DARWIN_WAIT(SYS_kevent, queue, changes, change_count, events, event_count, timeout);
}

// Notes for the entry which signals the thread blocked while it waited, so that the one that ended the wait reaches
// the program.
static inline intptr_t gate_masked(intptr_t result, sigset_t mask) {
    if (result == -1 && errno == EINTR) {
        darwin_gate *gate = darwin_gate_current();
        if (gate) {
            gate->waiting = mask;
            gate->masked = true;
        }
    }
    return result;
}

static inline int wait_pselect(int count, fd_set *read, fd_set *write, fd_set *error, const struct timespec *timeout,
                               const sigset_t *mask) {
    intptr_t result = DARWIN_WAIT(SYS_pselect_nocancel, count, read, write, error, timeout, mask);
    return (int)(mask ? gate_masked(result, *mask) : result);
}

static inline int wait_sigsuspend(sigset_t mask) {
    return (int)gate_masked(DARWIN_WAIT(SYS_sigsuspend_nocancel, mask), mask);
}

// Like wait_disturbed for these two. Without a signal to deliver, XNU leaves the thread with the mask of the wait,
// which the next one would take for the one to return to (xnu-12377.121.6, pselect_nocancel and sigsuspend_nocancel).
static inline bool wait_masked_disturbed(intptr_t result, sigset_t previous) {
    if (!wait_disturbed(result)) {
        return false;
    }
    darwin_gate_current()->masked = false;
    darwin_gate_mask(SIG_SETMASK, &previous, nullptr);
    return true;
}
