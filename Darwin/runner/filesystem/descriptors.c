#include "runner/filesystem/descriptors.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/kqueue.h"
#include "runner/filesystem/vfd.h"
#include "runner/kernel.h"
#include "runner/process/limits.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "runner/system/ports.h"
#include "shared/allocation.h"
#include "shared/copy.h"
#include "shared/lock.h"
#include "shared/metadata.h"
#include "shared/volume.h"
#include "shared/wait.h"

#include <errno.h>
#include <fcntl.h>
#include <os/lock.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef DARWIN_WORKER
#include "worker/control.h"
#include "worker/process.h"
#include "worker/program.h"
#include "worker/terminal.h"

enum : int { GUEST_FD_FLOOR = 64 };
#endif

static int reserve_start;
static _Atomic int soft_limit;
static struct rlimit full_limit;
static struct rlimit host_limit;
static bool host_limit_known;
static unsigned unlimited_depth;
static size_t main_stack_size;

static _Atomic uint8_t udp_flags[DARWIN_MAX_FILES];
static uint16_t udp_next[DARWIN_MAX_FILES];
static os_unfair_lock udp_lock = OS_UNFAIR_LOCK_INIT;
#ifdef DARWIN_WORKER
// The descriptors that belong to the program. Host code can close one and use its number again without notice, so that
// this can be wrong, and nothing is remembered about the others.
static _Atomic bool claimed[DARWIN_MAX_FILES];
#endif

uint8_t darwin_udp_flags(int fd) {
    return (unsigned)fd < DARWIN_MAX_FILES ? atomic_load_explicit(&udp_flags[fd], memory_order_relaxed) : 0;
}

void darwin_udp_mark(int fd, uint8_t flags) {
    if ((unsigned)fd >= DARWIN_MAX_FILES || (darwin_udp_flags(fd) & flags) == flags) {
        return;
    }
    os_unfair_lock_lock(&udp_lock);
    int current = fd;
    do {
        udp_flags[current] |= flags;
        current = udp_next[current] - 1;
    } while (current >= 0 && current != fd);
    os_unfair_lock_unlock(&udp_lock);
}
DARWIN_ENTRY(darwin_udp_mark)

static void udp_replace(int fd, int source) {
    if ((unsigned)fd >= DARWIN_MAX_FILES || fd == source || (!darwin_udp_flags(fd) && !darwin_udp_flags(source))) {
        return;
    }
    os_unfair_lock_lock(&udp_lock);
    if (udp_next[fd]) {
        int previous = udp_next[fd] - 1;
        while (udp_next[previous] != fd + 1) {
            previous = udp_next[previous] - 1;
        }
        udp_next[previous] = udp_next[fd] == previous + 1 ? 0 : udp_next[fd];
        udp_next[fd] = 0;
    }
    udp_flags[fd] = darwin_udp_flags(source);
    if (udp_flags[fd]) {
        udp_next[fd] = udp_next[source] ?: source + 1;
        udp_next[source] = fd + 1;
    }
    os_unfair_lock_unlock(&udp_lock);
}

darwin_fd_state darwin_fd_state_export(int fd) {
    darwin_fd_state state = {};
#ifdef DARWIN_WORKER
    state.non_terminal = terminal_is_non_terminal(fd);
#endif
    if (!darwin_udp_flags(fd)) {
        return state;
    }
    os_unfair_lock_lock(&udp_lock);
    int first = fd;
    for (int next = udp_next[fd] - 1; next >= 0 && next != fd; next = udp_next[next] - 1) {
        first = MIN(first, next);
    }
    state.udp_socket = (uint16_t)first;
    state.udp_flags = udp_flags[fd];
    os_unfair_lock_unlock(&udp_lock);
    return state;
}
DARWIN_ENTRY(darwin_fd_state_export)

uint32_t darwin_fd_states_collect(launch_fd fds[]) {
    uint32_t count = 0;
    for (int fd = 0; fd < DARWIN_MAX_FILES; ++fd) {
        if ((!darwin_udp_flags(fd) && !darwin_fd_claimed(fd)) || darwin_vfd_is_virtual(fd) ||
            darwin_kqueue_contains(fd)) {
            continue;
        }
        int flags = fcntl(fd, F_GETFD);
        if (flags >= 0) {
            fds[count++] = (launch_fd){.fd = fd,
                                       .fd_flags = (uint8_t)(flags & (FD_CLOEXEC | FD_CLOFORK)),
                                       .state = darwin_fd_state_export(fd)};
        }
    }
    return count;
}
DARWIN_ENTRY(darwin_fd_states_collect)

void darwin_fd_states_import(const launch_fd *fds, size_t count) {
    for (size_t index = 0; index < count; ++index) {
        int fd = fds[index].fd;
        const darwin_fd_state *state = &fds[index].state;
        int shared_with = -1;
        for (size_t earlier = 0; state->udp_flags && shared_with < 0 && earlier < index; ++earlier) {
            if (fds[earlier].state.udp_flags && fds[earlier].state.udp_socket == state->udp_socket) {
                shared_with = fds[earlier].fd;
            }
        }
        udp_replace(fd, shared_with);
        darwin_udp_mark(fd, state->udp_flags);
#ifdef DARWIN_WORKER
        darwin_fd_claim(fd);
        if (state->non_terminal) {
            terminal_mark_non_terminal(fd);
        }
#endif
    }
}
DARWIN_ENTRY(darwin_fd_states_import)

void darwin_fd_state_reset(void) {
    udp_lock = OS_UNFAIR_LOCK_INIT;
    memset((void *)udp_flags, 0, sizeof(udp_flags));
    memset(udp_next, 0, sizeof(udp_next));
#ifdef DARWIN_WORKER
    memset((void *)claimed, 0, sizeof(claimed));
#endif
}
DARWIN_ENTRY(darwin_fd_state_reset)

int darwin_fd_init(void) {
#ifdef DARWIN_WORKER
    main_stack_size = 8 << 20;
#else
    struct rlimit stack;
    main_stack_size = getrlimit(RLIMIT_STACK, &stack) == 0 ? (size_t)stack.rlim_cur : 8 << 20;
#endif
    struct rlimit inherited;
    if (getrlimit(RLIMIT_NOFILE, &inherited)) {
        return errno;
    }
    rlim_t maximum = darwin_runtime.registry->max_files + DARWIN_RESERVED_FDS;
#ifdef DARWIN_WORKER
    // The system may give an extension less than the app that hosts the container.
    maximum = MIN(maximum, inherited.rlim_max);
    if (maximum <= DARWIN_RESERVED_FDS) {
        return EMFILE;
    }
    if (darwin_self) {
        darwin_self->max_files = MIN(darwin_self->max_files, (int)maximum - DARWIN_RESERVED_FDS);
    }
#endif
    reserve_start = (int)maximum - DARWIN_RESERVED_FDS;
    soft_limit = darwin_guest.prepared ? (int)MIN(inherited.rlim_cur, (rlim_t)reserve_start) : reserve_start;
    full_limit = (struct rlimit){maximum, maximum};
    if (setrlimit(RLIMIT_NOFILE, &full_limit)) {
        return errno;
    }
    host_limit = full_limit;
    host_limit_known = true;
    return 0;
}
DARWIN_ENTRY(darwin_fd_init)

int darwin_fd_enter(void) {
    struct rlimit limit = {soft_limit, full_limit.rlim_max};
    if (setrlimit(RLIMIT_NOFILE, &limit)) {
        return errno;
    }
    host_limit = limit;
    host_limit_known = true;
    return 0;
}
DARWIN_ENTRY(darwin_fd_enter)

void darwin_fd_limit_updated(const struct rlimit *limit) {
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    host_limit = *limit;
    host_limit_known = true;
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
}
DARWIN_ENTRY(darwin_fd_limit_updated)

static int reserve_fd(int fd) {
    // XNU checks the soft limit for F_DUPFD and dup2, including already-open targets.
    if (!host_limit_known) {
        if (getrlimit(RLIMIT_NOFILE, &host_limit)) {
            return -1;
        }
        host_limit_known = true;
    }
    struct rlimit previous = host_limit;
    bool raise = unlimited_depth == 0 && previous.rlim_cur < full_limit.rlim_cur;
    if (raise && setrlimit(RLIMIT_NOFILE, &full_limit)) {
        return -1;
    }
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, reserve_start);
    if (copy < 0 && !raise && unlimited_depth == 0 && (errno == EINVAL || errno == EMFILE)) {
        if (getrlimit(RLIMIT_NOFILE, &previous) == 0 && previous.rlim_cur < full_limit.rlim_cur &&
            setrlimit(RLIMIT_NOFILE, &full_limit) == 0) {
            host_limit = previous;
            raise = true;
            copy = fcntl(fd, F_DUPFD_CLOEXEC, reserve_start);
        }
    }
    if (raise && setrlimit(RLIMIT_NOFILE, &previous)) {
        __builtin_trap();
    }
    return copy;
}

int darwin_fd_replace(int source_fd, int target_fd) {
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    int result = (dup2)(source_fd, target_fd);
    int saved = errno;
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    (close)(source_fd);
    errno = saved;
    return result;
}

void darwin_fd_unlimited_enter(void) {
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    if (unlimited_depth++ == 0 && host_limit_known && host_limit.rlim_cur < full_limit.rlim_cur) {
        setrlimit(RLIMIT_NOFILE, &full_limit);
    }
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
}
DARWIN_ENTRY(darwin_fd_unlimited_enter)

void darwin_fd_unlimited_leave(void) {
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    if (unlimited_depth > 0 && --unlimited_depth == 0 && host_limit_known &&
        host_limit.rlim_cur < full_limit.rlim_cur) {
        setrlimit(RLIMIT_NOFILE, &host_limit);
    }
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
}
DARWIN_ENTRY(darwin_fd_unlimited_leave)

#ifdef DARWIN_WORKER
void darwin_fd_unlimited_restored(void) {
    unlimited_depth = 0;
}
DARWIN_ENTRY(darwin_fd_unlimited_restored)
#endif

int darwin_fd_unlimited(int (^operation)(void)) {
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    int result = -1;
    if (host_limit_known || getrlimit(RLIMIT_NOFILE, &host_limit) == 0) {
        host_limit_known = true;
        struct rlimit previous = host_limit;
        bool raise = unlimited_depth == 0 && previous.rlim_cur < full_limit.rlim_cur;
        if (!raise || setrlimit(RLIMIT_NOFILE, &full_limit) == 0) {
            result = operation();
            int saved = errno;
            if (raise && setrlimit(RLIMIT_NOFILE, &previous)) {
                __builtin_trap();
            }
            errno = saved;
        }
    }
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    return result;
}

int darwin_fd_private(int fd) {
    if (fd < 0 || fd >= reserve_start) {
        return fd;
    }
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    int copy = reserve_fd(fd);
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    int saved = errno;
    (close)(fd);
    errno = saved;
    return copy;
}
DARWIN_ENTRY(darwin_fd_private)

bool darwin_fd_public(int fd) {
    return (unsigned)fd < (unsigned)reserve_start;
}
DARWIN_ENTRY(darwin_fd_public)

static int lift_fd(int fd) {
#ifdef DARWIN_WORKER
    if (fd > STDERR_FILENO && fd < GUEST_FD_FLOOR && soft_limit > GUEST_FD_FLOOR) {
        int saved = errno;
        int flags = fcntl(fd, F_GETFD);
        if (flags >= 0) {
            int command = (flags & FD_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD;
            int lifted = fcntl(fd, command, GUEST_FD_FLOOR);
            if (lifted >= 0) {
                if (lifted < soft_limit) {
                    if (flags & FD_CLOFORK) {
                        fcntl(lifted, F_SETFD, flags);
                    }
                    (close)(fd);
                    errno = saved;
                    return lifted;
                }
                (close)(lifted);
            }
        }
        errno = saved;
    }
#endif
    return fd;
}

// MARK: - Ownership

bool darwin_fd_claimed(int fd) {
#ifdef DARWIN_WORKER
    return (unsigned)fd < DARWIN_MAX_FILES && atomic_load_explicit(&claimed[fd], memory_order_relaxed);
#else
    (void)fd;
    return false;
#endif
}

void darwin_fd_claim(int fd) {
#ifdef DARWIN_WORKER
    if ((unsigned)fd < DARWIN_MAX_FILES) {
        atomic_store_explicit(&claimed[fd], true, memory_order_relaxed);
        program_host_file_closed(fd);
    }
#else
    (void)fd;
#endif
}

#ifdef DARWIN_WORKER
static void disclaim(int fd) {
    if ((unsigned)fd < DARWIN_MAX_FILES) {
        atomic_store_explicit(&claimed[fd], false, memory_order_relaxed);
    }
}
#endif

bool darwin_fd_visible(int fd) {
    bool visible = darwin_fd_public(fd);
#ifdef DARWIN_WORKER
    visible = visible && (darwin_fd_claimed(fd) || darwin_vfd_is_virtual(fd) ||
                          (!program_host_file(fd) && !program_guarded_fd(fd)));
#endif
    if (!visible) {
        errno = EBADF;
    }
    return visible;
}
DARWIN_ENTRY(darwin_fd_visible)

bool darwin_fd_listed(int fd, uint32_t type) {
    if (!darwin_fd_public(fd)) {
        return false;
    }
#ifdef DARWIN_WORKER
    if (!darwin_fd_claimed(fd)) {
        return !program_host_file(fd) && !program_guarded_fd_type(fd, type);
    }
    // Nothing of the program has a guard.
    if (program_guarded_fd(fd)) {
        disclaim(fd);
        return false;
    }
#else
    (void)type;
#endif
    return true;
}
DARWIN_ENTRY(darwin_fd_listed)

// MARK: - Beginning and end

static void forget_state(int fd) {
    darwin_kqueue_forget(fd);
    darwin_vfd_replaced(fd);
    udp_replace(fd, -1);
#ifdef DARWIN_WORKER
    disclaim(fd);
    terminal_forget(fd);
#endif
}

// Until here nobody else learns about the descriptor.
static int publish_fd(int fd) {
    darwin_fd_claim(fd);
#ifdef DARWIN_WORKER
    if (fd >= 0 && fd <= STDERR_FILENO) {
        darwin_gate_follow_up();
    }
#endif
    return fd;
}

static int end_fd(int fd) {
    darwin_kqueue_forget(fd);
    udp_replace(fd, -1);
#ifdef DARWIN_WORKER
    disclaim(fd);
    terminal_forget(fd);
#endif
    int error;
    bool virtual = darwin_vfd_release(fd, &error);
    int result = (close)(fd);
    if (!virtual) {
        return result;
    }
    return error ? shim_fail(error) : 0;
}

static int close_fd(int fd) {
    // Others can wait for what they sent, so that a fork must not wait for them.
    if (!darwin_vfd_is_virtual(fd) && darwin_udp_flags(fd) == 0) {
        return end_fd(fd);
    }
    int result = end_fd(fd);
    return result;
}

static int admit_fd(int fd, bool allow_lift) {
    if (fd < 0) {
        return -1;
    }
    if (allow_lift) {
        fd = lift_fd(fd);
    }
    forget_state(fd);
    if (fd >= soft_limit) {
        (close)(fd);
        errno = EMFILE;
        return -1;
    }
    return fd;
}

static bool set_up(int fd, darwin_fd_setup setup) {
    if (setup(fd)) {
        return true;
    }
    int saved = errno;
    end_fd(fd);
    errno = saved;
    return false;
}

int darwin_fd_created_with(int fd, darwin_fd_setup setup) {
    fd = admit_fd(fd, true);
    if (fd < 0 || (setup && !set_up(fd, setup))) {
        return -1;
    }
#ifdef DARWIN_WORKER
    terminal_mark_non_terminal(fd);
#endif
    return publish_fd(fd);
}

int darwin_fd_created(int fd) {
    return darwin_fd_created_with(fd, nullptr);
}
DARWIN_ENTRY(darwin_fd_created)

void darwin_fd_created_at(int fd) {
    forget_state(fd);
#ifdef DARWIN_WORKER
    terminal_mark_non_terminal(fd);
#endif
    publish_fd(fd);
}
DARWIN_ENTRY(darwin_fd_created_at)

int darwin_fd_imported_with(int fd, darwin_fd_setup setup) {
    fd = admit_fd(fd, true);
    return fd < 0 || (setup && !set_up(fd, setup)) ? -1 : publish_fd(fd);
}

int darwin_fd_imported(int fd) {
    return darwin_fd_imported_with(fd, nullptr);
}
DARWIN_ENTRY(darwin_fd_imported)

int shim_close(int fd) {
    if (!darwin_fd_visible(fd)) {
        return -1;
    }
    bool listener = darwin_ports_tracked(fd);
    int result = close_fd(fd);
    if (listener) {
        darwin_ports_update();
    }
    return result;
}
DARWIN_CALL_CANCELABLE(close)

void darwin_fd_discard(int fd) {
    close_fd(fd);
}
DARWIN_ENTRY(darwin_fd_discard)

// MARK: - Copies

static bool inherit_state(int source, int fd, int fd_flags) {
    if (!darwin_fd_public(source)) {
        return true;
    }
    if (darwin_vfd_is_virtual(source)) {
        if (!darwin_vfd_share(source, fd, (uint8_t)fd_flags)) {
            return false;
        }
#ifdef DARWIN_WORKER
        terminal_mark_non_terminal(fd);
#endif
        return true;
    }
    udp_replace(fd, source);
    darwin_kqueue_copied(source, fd);
#ifdef DARWIN_WORKER
    terminal_inherit(source, fd);
#endif
    return true;
}

int darwin_fd_duplicate(int source, int minimum, int fd_flags) {
    bool virtual = darwin_vfd_is_virtual(source);
    int command = (fd_flags & FD_CLOEXEC)               ? F_DUPFD_CLOEXEC
                  : (fd_flags & FD_CLOFORK) && !virtual ? F_DUPFD_CLOFORK
                                                        : F_DUPFD;
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    int fd = fcntl(source, command, minimum);
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    fd = admit_fd(fd, minimum <= STDERR_FILENO);
    if (fd >= 0 && virtual && (fd_flags & FD_CLOFORK)) {
        fcntl(fd, F_SETFD, fd_flags);
    }
    if (fd >= 0 && !set_up(fd, ^bool(int copy) { return inherit_state(source, copy, fd_flags); })) {
        fd = -1;
    }
    if (fd < 0) {
        return -1;
    }
    darwin_vfd_use_standard(fd);
    return publish_fd(fd);
}
DARWIN_ENTRY(darwin_fd_duplicate)

int darwin_fd_placed_with(int source, int target, int fd_flags, darwin_fd_setup setup) {
    if (!darwin_fd_visible(target) || fcntl(source, F_GETFD) < 0) {
        return -1;
    }
    bool listener = darwin_ports_tracked(target);
    darwin_kqueue_forget(target);
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    int error = (dup2)(source, target) < 0 ? errno : 0;
    if (error) {
        os_unfair_lock_unlock(&darwin_kernel_locks.fd);
        return shim_fail(error);
    }
    // This only fails after another thread closed the target.
    error = fd_flags && fcntl(target, F_SETFD, fd_flags) < 0 ? errno : 0;
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    forget_state(target);
    if (!error && !set_up(target, setup)) {
        error = errno;
    }
    if (!error) {
        darwin_vfd_use_standard(target);
        publish_fd(target);
    }
    if (listener) {
        darwin_ports_update();
    }
    return error ? shim_fail(error) : target;
}

int darwin_fd_copy(int source, int target, int fd_flags) {
    if (source == target) {
        return darwin_fd_visible(target) && fcntl(target, F_GETFD) >= 0 ? target : -1;
    }
    return darwin_fd_placed_with(source, target, fd_flags,
                                 ^bool(int fd) { return inherit_state(source, fd, fd_flags); });
}
DARWIN_ENTRY(darwin_fd_copy)

int shim_dup(int fd) {
    return darwin_fd_visible(fd) ? darwin_fd_duplicate(fd, 0, 0) : -1;
}
DARWIN_CALL(dup)

int shim_dup2(int fd, int target) {
    return darwin_fd_visible(fd) ? darwin_fd_copy(fd, target, 0) : -1;
}
DARWIN_CALL(dup2)

static int shim_dup3(int source, int target, int flags) {
    if (source == target || (flags & ~O_CLOEXEC)) {
        errno = EINVAL;
        return -1;
    }
    return darwin_fd_visible(source) ? darwin_fd_copy(source, target, flags & O_CLOEXEC ? FD_CLOEXEC : 0) : -1;
}
DARWIN_CALL(dup3)

// MARK: - New descriptors

static int finish_fd_pair(const int pair[2], int out[2]) {
    int first = darwin_fd_created(pair[0]);
    if (first < 0) {
        int saved = errno;
        (close)(pair[1]);
        errno = saved;
        return -1;
    }
    int second = darwin_fd_created(pair[1]);
    if (second < 0) {
        darwin_close_keep_errno(first);
        return -1;
    }
    if (!copyout((int[]){first, second}, out, 2 * sizeof(*out))) {
        darwin_close_keep_errno(first);
        darwin_close_keep_errno(second);
        return -1;
    }
    return 0;
}

int darwin_pipe(int fds[2]) {
    int pair[2];
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    int result = pipe(pair);
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    return result == 0 ? finish_fd_pair(pair, fds) : -1;
}
DARWIN_ENTRY(darwin_pipe)

static int shim_pipe2(int fds[2], int flags) {
    if (flags & ~(O_CLOEXEC | O_NONBLOCK)) {
        errno = EINVAL;
        return -1;
    }
    int pair[2];
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    int result = pipe(pair);
    if (!result) {
        for (unsigned i = 0; i < 2; ++i) {
            if (((flags & O_CLOEXEC) && fcntl(pair[i], F_SETFD, FD_CLOEXEC) < 0) ||
                ((flags & O_NONBLOCK) && fcntl(pair[i], F_SETFL, O_NONBLOCK) < 0)) {
                int saved = errno;
                (close)(pair[0]);
                (close)(pair[1]);
                errno = saved;
                result = -1;
                break;
            }
        }
    }
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    return result == 0 ? finish_fd_pair(pair, fds) : -1;
}
DARWIN_CALL(pipe2)

static int shim_socket(int domain, int type, int protocol) {
    bool udp = (domain == AF_INET || domain == AF_INET6) && type == SOCK_DGRAM;
    int result = darwin_fd_created_with(socket(domain, type, protocol), ^bool(int fd) {
        darwin_udp_mark(fd, udp ? DARWIN_UDP_SOCKET : 0);
        return true;
    });
    return result;
}
DARWIN_CALL(socket)

int shim_socketpair(int domain, int type, int protocol, int fds[2]) {
    int pair[2];
    if (socketpair(domain, type, protocol, pair) != 0) {
        return -1;
    }
    return finish_fd_pair(pair, fds);
}
DARWIN_CALL(socketpair)

int shim_kqueue(void) {
    return darwin_fd_created_with(kqueue(), ^bool(int fd) { return darwin_kqueue_created(fd); });
}
DARWIN_CALL(kqueue)

static int get_limit(int resource, struct rlimit *limit) {
    if (resource == RLIMIT_STACK) {
        // The host reports the limit of its own programs, while the runner is linked with a stack of the size that
        // macOS gives to programs, which XNU then keeps fixed.
        *limit = (struct rlimit){main_stack_size, main_stack_size};
        return 0;
    }
    if (resource == RLIMIT_NPROC) {
        return darwin_process_limit_get(limit);
    }
    if (resource != RLIMIT_NOFILE) {
        return getrlimit(resource, limit);
    }
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    *limit = (struct rlimit){soft_limit, darwin_self->max_files};
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    return 0;
}

int shim_getrlimit(int resource, struct rlimit *limit) {
    struct rlimit current;
    return get_limit(resource, &current) == 0 && copyout(&current, limit, sizeof(current)) ? 0 : -1;
}
DARWIN_CALL(getrlimit)

int shim_getdtablesize(void) {
    return soft_limit;
}
DARWIN_CALL(getdtablesize)

// As in poll_nocancel of xnu-12377.1.9, bsd/kern/sys_generic.c.
bool darwin_fd_poll_permitted(nfds_t count) {
    if (count > OPEN_MAX || (count > (nfds_t)soft_limit && (darwin_cred_current()->uid != 0 || count > FD_SETSIZE))) {
        errno = EINVAL;
        return false;
    }
    return true;
}

static int set_limit(int resource, const struct rlimit *limit) {
    if (resource == RLIMIT_NPROC) {
        return darwin_process_limit_set(limit);
    }
#ifdef DARWIN_WORKER
    struct rlimit current;
    if (resource != RLIMIT_NOFILE && getrlimit(resource, &current) == 0 && limit->rlim_max < current.rlim_max) {
        worker_taint();
    }
#endif
    if (resource != RLIMIT_NOFILE) {
        int status = setrlimit(resource, limit);
#ifdef DARWIN_WORKER
        if (status == 0) {
            program_limit_changed(resource, limit);
        }
#endif
        return status;
    }
    if (limit->rlim_cur > limit->rlim_max) {
        errno = EINVAL;
        return -1;
    }
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    if (limit->rlim_max > (rlim_t)darwin_self->max_files) {
        os_unfair_lock_unlock(&darwin_kernel_locks.fd);
        errno = EPERM;
        return -1;
    }
    struct rlimit host = {limit->rlim_cur, full_limit.rlim_max};
    int status = unlimited_depth > 0 ? 0 : setrlimit(RLIMIT_NOFILE, &host);
    if (!status) {
        soft_limit = (int)limit->rlim_cur;
        darwin_self->max_files = (int)limit->rlim_max;
        host_limit = host;
        host_limit_known = true;
#ifdef DARWIN_WORKER
        program_limit_changed(RLIMIT_NOFILE, &host);
#endif
    }
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    return status;
}

int shim_setrlimit(int resource, const struct rlimit *limit) {
    struct rlimit wanted;
    return copyin(limit, &wanted, sizeof(wanted)) ? set_limit(resource, &wanted) : -1;
}
DARWIN_CALL(setrlimit)

void shim_closefrom(int first) {
    darwin_fd_info *files;
    int count = darwin_fd_list(&files);
    for (int i = 0; i < count; ++i) {
        if (files[i].fd >= first) {
            darwin_fd_discard(files[i].fd);
        }
    }
    runtime_free(files);
    darwin_ports_start();
}
DARWIN_CALL(closefrom)

int shim_fcntl(int fd, int command, ...) {
    if (!darwin_fd_visible(fd)) {
        return -1;
    }
    va_list arguments;
    va_start(arguments, command);
    intptr_t argument = va_arg(arguments, intptr_t);
    va_end(arguments);
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_fcntl(fd, command, argument);
    }
    switch (command) {
    case F_DUPFD:
        return darwin_fd_duplicate(fd, (int)argument, 0);
    case F_DUPFD_CLOEXEC:
        return darwin_fd_duplicate(fd, (int)argument, FD_CLOEXEC);
    case F_DUPFD_CLOFORK:
        return darwin_fd_duplicate(fd, (int)argument, FD_CLOFORK);
    case F_GETPATH:
    case F_GETPATH_MTMINFO:
    case F_GETPATH_NOFIRMLINK: {
        char guest[DARWIN_PATH_MAX];
#ifdef DARWIN_WORKER
        if (terminal_path(fd, guest)) {
            return copyout(guest, (char *)argument, strlen(guest) + 1) ? 0 : -1;
        }
#endif
        char host[PATH_MAX];
        if (fcntl(fd, command, host) != 0) {
            return -1;
        }
        bool mapped = darwin_host_path_to_guest(host, guest);
        if (!mapped && command == F_GETPATH_NOFIRMLINK) {
            char logical[PATH_MAX];
            mapped = fcntl(fd, F_GETPATH, logical) == 0 && darwin_host_path_to_guest(logical, guest);
        }
        const char *path = mapped ? guest : host;
        return copyout(path, (char *)argument, strlen(path) + 1) ? 0 : -1;
    }
#ifdef DARWIN_WORKER
    case F_GETLK:
    case F_OFD_GETLK: {
        struct flock range;
        if (!copyin((const void *)argument, &range, sizeof(range)) || fcntl(fd, command, &range) != 0) {
            return -1;
        }
        if (range.l_type != F_UNLCK && range.l_pid > 0) {
            darwin_client_process_of_worker(worker_process.broker, range.l_pid, &range.l_pid);
        }
        return copyout(&range, (void *)argument, sizeof(range)) ? 0 : -1;
    }
#endif
    }
    return wait_fcntl(fd, command, (uintptr_t)argument);
}
DARWIN_CALL_CANCELABLE(fcntl)

static int describe(int fd, struct stat *info) {
    if (darwin_fd_public(fd) && darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_fstat(fd, info);
    }
    if (!darwin_fd_visible(fd) || fstat(fd, info) != 0) {
        return -1;
    }
    int saved = errno;
#ifdef DARWIN_WORKER
    terminal_stat(fd, info);
#endif
    DARWIN_NODE(node);
    if (darwin_fd_resolve(fd, &node, true)) {
        if (node.mount->ops->host_files) {
            darwin_meta_stat(node.mount, fd, node.rel, info);
        } else {
            *info = node.host;
        }
    } else {
        const darwin_cred *cred = darwin_cred_current();
        info->st_uid = cred->uid;
        info->st_gid = cred->groups[0];
    }
    errno = saved;
    return 0;
}

int shim_fstat(int fd, struct stat *info) {
    struct stat found;
    return describe(fd, &found) == 0 && copyout(&found, info, sizeof(found)) ? 0 : -1;
}
DARWIN_CALL(fstat)
DARWIN_CALL_AS(fstat64, shim_fstat)
