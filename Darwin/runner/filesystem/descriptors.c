#include "runner/filesystem/descriptors.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/kqueue.h"
#include "runner/filesystem/vfd.h"
#include "runner/kernel.h"
#include "runner/process/limits.h"
#include "runner/process/procinfo.h"
#include "runner/runtime.h"
#include "runner/system/ports.h"
#include "shared/allocation.h"
#include "shared/credentials.h"
#include "shared/gate.h"
#include "shared/lock.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <os/lock.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <unistd.h>
#ifdef DARWIN_WORKER
#include "worker/control.h"
#include "worker/process.h"
#include "worker/program.h"
#include "worker/terminal.h"

enum : int { GUEST_FD_FLOOR = 64 };
#endif

#include "shared/kernel_errno.h"

extern int __proc_info(int call, int pid, int flavor, uint64_t argument, void *buffer, int size);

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
        int flags = HOST_CALL(fcntl(fd, F_GETFD));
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
    main_stack_size = HOST_CALL(getrlimit(RLIMIT_STACK, &stack)) == 0 ? (size_t)stack.rlim_cur : 8 << 20;
#endif
    struct rlimit inherited;
    int result = HOST_CALL(getrlimit(RLIMIT_NOFILE, &inherited));
    if (result < 0) {
        return -result;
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
    result = HOST_CALL(setrlimit(RLIMIT_NOFILE, &full_limit));
    if (result < 0) {
        return -result;
    }
    host_limit = full_limit;
    host_limit_known = true;
    return 0;
}
DARWIN_ENTRY(darwin_fd_init)

int darwin_fd_enter(void) {
    struct rlimit limit = {soft_limit, full_limit.rlim_max};
    int result = HOST_CALL(setrlimit(RLIMIT_NOFILE, &limit));
    if (result < 0) {
        return -result;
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

static int unlimited_locked(int (^operation)(void)) {
    if (!host_limit_known) {
        int result = HOST_CALL(getrlimit(RLIMIT_NOFILE, &host_limit));
        if (result < 0) {
            return result;
        }
        host_limit_known = true;
    }
    if (unlimited_depth || host_limit.rlim_cur >= full_limit.rlim_cur) {
        return operation();
    }
    int result = HOST_CALL(setrlimit(RLIMIT_NOFILE, &full_limit));
    if (result < 0) {
        return result;
    }
    result = operation();
    if (HOST_CALL(setrlimit(RLIMIT_NOFILE, &host_limit))) {
        __builtin_trap();
    }
    return result;
}

int darwin_fd_replace(int source_fd, int target_fd) {
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    int result = HOST_CALL((dup2)(source_fd, target_fd));
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    HOST_CALL((close)(source_fd));
    return result;
}

void darwin_fd_unlimited_enter(void) {
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    if (unlimited_depth++ == 0 && host_limit_known && host_limit.rlim_cur < full_limit.rlim_cur) {
        HOST_CALL(setrlimit(RLIMIT_NOFILE, &full_limit));
    }
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
}
DARWIN_ENTRY(darwin_fd_unlimited_enter)

void darwin_fd_unlimited_leave(void) {
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    if (unlimited_depth > 0 && --unlimited_depth == 0 && host_limit_known &&
        host_limit.rlim_cur < full_limit.rlim_cur) {
        HOST_CALL(setrlimit(RLIMIT_NOFILE, &host_limit));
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
    int result = unlimited_locked(operation);
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    return result;
}

int darwin_fd_private(int fd) {
    if (fd < 0 || fd >= reserve_start) {
        return fd;
    }
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    int (^duplicate)(void) = ^{ return HOST_CALL(fcntl(fd, F_DUPFD_CLOEXEC, reserve_start)); };
    bool expected_full = !unlimited_depth && host_limit_known && host_limit.rlim_cur >= full_limit.rlim_cur;
    int copy = unlimited_locked(duplicate);
    if (expected_full && (copy == -EINVAL || copy == -EMFILE)) {
        struct rlimit current;
        if (!HOST_CALL(getrlimit(RLIMIT_NOFILE, &current)) && current.rlim_cur < full_limit.rlim_cur) {
            host_limit = current;
            copy = unlimited_locked(duplicate);
        }
    }
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    HOST_CALL((close)(fd));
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
        int flags = HOST_CALL(fcntl(fd, F_GETFD));
        if (flags >= 0) {
            int command = (flags & FD_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD;
            int lifted = HOST_CALL(fcntl(fd, command, GUEST_FD_FLOOR));
            if (lifted >= 0) {
                if (lifted < soft_limit) {
                    if (flags & FD_CLOFORK) {
                        HOST_CALL(fcntl(lifted, F_SETFD, flags));
                    }
                    HOST_CALL((close)(fd));
                    return lifted;
                }
                HOST_CALL((close)(lifted));
            }
        }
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

bool darwin_fd_accessible(int fd) {
    bool visible = darwin_fd_public(fd);
#ifdef DARWIN_WORKER
    visible = visible && (darwin_fd_claimed(fd) || darwin_vfd_is_virtual(fd) ||
                          (!program_host_file(fd) && !program_guarded_fd(fd)));
#endif
    return visible;
}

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

static int fd_info_compare(const void *a, const void *b) {
    int left = ((const darwin_fd_info *)a)->fd;
    int right = ((const darwin_fd_info *)b)->fd;
    return (left > right) - (left < right);
}

int darwin_member_fds(pid_t pid, darwin_fd_info **out) {
    *out = nullptr;
#ifdef DARWIN_WORKER
    if (pid != (getpid)()) {
        return -EPERM;
    }
#endif
    int capacity = 64 * (int)sizeof(**out);
    int bytes;
    for (;;) {
        HOST_CALL((*out = runtime_reallocf(*out, (size_t)capacity)) ? 0 : -1);
        if (!*out) {
            return -ENOMEM;
        }
        bytes = HOST_CALL(__proc_info(XNU_PROC_INFO_CALL_PIDINFO, pid, XNU_PROC_PIDLISTFDS, 0, *out, capacity));
        if (bytes < 0) {
            HOST_CALL((runtime_free(*out), 0));
            *out = nullptr;
            return bytes;
        }
        if (bytes < capacity) {
            break;
        }
        capacity *= 2;
    }
    darwin_fd_info *files = *out;
    int visible = 0;
    bool self = pid == (getpid)();
    for (int i = 0; i < bytes / (int)sizeof(*files); ++i) {
        if (self && darwin_vfd_is_virtual(files[i].fd)) {
            continue;
        }
        bool listed = self ? darwin_fd_listed(files[i].fd, files[i].type) : darwin_fd_public(files[i].fd);
        if (listed) {
            files[visible++] = files[i];
        }
    }
    if (self) {
        int *virtual_fds;
        int virtual_count = darwin_vfd_snapshot(&virtual_fds);
        if (virtual_count > 0) {
            size_t size = (size_t)(visible + virtual_count) * sizeof(*files);
            HOST_CALL((*out = runtime_reallocf(files, size)) ? 0 : -1);
        } else if (virtual_count < 0) {
            HOST_CALL((runtime_free(files), 0));
            *out = nullptr;
        }
        files = *out;
        if (!files) {
            HOST_CALL((runtime_free(virtual_fds), 0));
            return virtual_count < 0 ? virtual_count : -ENOMEM;
        }
        for (int i = 0; i < virtual_count; ++i) {
            files[visible++] = (darwin_fd_info){.fd = virtual_fds[i], .type = XNU_PROX_FDTYPE_VNODE};
        }
        if (virtual_count > 0) {
            HOST_CALL((qsort(files, (size_t)visible, sizeof(*files), fd_info_compare), 0));
        }
        HOST_CALL((runtime_free(virtual_fds), 0));
    }
    return visible;
}

int darwin_fd_list(darwin_fd_info **out) {
    return darwin_member_fds((getpid)(), out);
}
DARWIN_ENTRY(darwin_fd_list)

// MARK: - Beginning and end

static void forget_state(int fd) {
    darwin_resource_forget(fd);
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

int darwin_fd_discard(int fd) {
    darwin_resource_forget(fd);
    darwin_kqueue_forget(fd);
    udp_replace(fd, -1);
#ifdef DARWIN_WORKER
    disclaim(fd);
    terminal_forget(fd);
#endif
    int error;
    bool virtual = darwin_vfd_release(fd, &error);
    int result = HOST_CALL((close)(fd));
    return virtual ? error : result;
}
DARWIN_ENTRY(darwin_fd_discard)

static int set_up(int fd, darwin_fd_setup setup) {
    int error = setup ? setup(fd) : 0;
    if (error) {
        darwin_fd_discard(fd);
        return error;
    }
    return fd;
}

static int admit_fd(int fd, bool allow_lift, darwin_fd_setup setup) {
    if (fd < 0) {
        return fd;
    }
    if (allow_lift) {
        fd = lift_fd(fd);
    }
    forget_state(fd);
    if (fd >= soft_limit) {
        HOST_CALL((close)(fd));
        return -EMFILE;
    }
    return set_up(fd, setup);
}

int darwin_fd_created_with(int fd, darwin_fd_setup setup) {
    fd = admit_fd(fd, true, setup);
    if (fd < 0) {
        return fd;
    }
#ifdef DARWIN_WORKER
    terminal_mark_non_terminal(fd);
#endif
    return publish_fd(fd);
}

void darwin_fd_created_at(int fd) {
    forget_state(fd);
#ifdef DARWIN_WORKER
    terminal_mark_non_terminal(fd);
#endif
    publish_fd(fd);
}
DARWIN_ENTRY(darwin_fd_created_at)

int darwin_fd_imported_with(int fd, darwin_fd_setup setup) {
    fd = admit_fd(fd, true, setup);
    return fd < 0 ? fd : publish_fd(fd);
}

// MARK: - Copies

static int inherit_state(int source, int fd, int fd_flags) {
    if (!darwin_fd_public(source)) {
        return 0;
    }
    darwin_resource_copy(source, fd);
    if (darwin_vfd_is_virtual(source)) {
        int error = darwin_vfd_share(source, fd, (uint8_t)fd_flags);
#ifdef DARWIN_WORKER
        if (!error) {
            terminal_mark_non_terminal(fd);
        }
#endif
        return error;
    }
    udp_replace(fd, source);
    darwin_kqueue_copied(source, fd);
#ifdef DARWIN_WORKER
    terminal_inherit(source, fd);
#endif
    return 0;
}

int darwin_fd_duplicate(int source, int minimum, int fd_flags) {
    bool virtual = darwin_vfd_is_virtual(source);
    int command = (fd_flags & FD_CLOEXEC)               ? F_DUPFD_CLOEXEC
                  : (fd_flags & FD_CLOFORK) && !virtual ? F_DUPFD_CLOFORK
                                                        : F_DUPFD;
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    int fd = HOST_CALL(fcntl(source, command, minimum));
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    fd = admit_fd(fd, minimum <= STDERR_FILENO, ^int(int copy) {
        if (virtual && (fd_flags & FD_CLOFORK)) {
            HOST_CALL(fcntl(copy, F_SETFD, fd_flags));
        }
        return inherit_state(source, copy, fd_flags);
    });
    if (fd < 0) {
        return fd;
    }
    darwin_vfd_use_standard(fd);
    return publish_fd(fd);
}
DARWIN_ENTRY(darwin_fd_duplicate)

int darwin_fd_placed_with(int source, int target, int fd_flags, darwin_fd_setup setup) {
    if (!darwin_fd_accessible(target)) {
        return -EBADF;
    }
    int status = HOST_CALL(fcntl(source, F_GETFD));
    if (status < 0) {
        return status;
    }
    bool listener = darwin_ports_tracked(target);
    darwin_kqueue_forget(target);
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    int result = HOST_CALL((dup2)(source, target));
    if (result < 0) {
        os_unfair_lock_unlock(&darwin_kernel_locks.fd);
        return result;
    }
    // This only fails after another thread closed the target.
    int error = fd_flags ? HOST_CALL(fcntl(target, F_SETFD, fd_flags)) : 0;
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    forget_state(target);
    result = error ?: set_up(target, setup);
    if (result >= 0) {
        darwin_vfd_use_standard(target);
        publish_fd(target);
    }
    if (listener) {
        darwin_ports_update();
    }
    return result;
}

int darwin_fd_copy(int source, int target, int fd_flags) {
    if (source == target) {
        int status = darwin_fd_accessible(target) ? HOST_CALL(fcntl(target, F_GETFD)) : -EBADF;
        return status < 0 ? status : target;
    }
    return darwin_fd_placed_with(source, target, fd_flags,
                                 ^int(int fd) { return inherit_state(source, fd, fd_flags); });
}
DARWIN_ENTRY(darwin_fd_copy)

int darwin_limit_get(int resource, struct rlimit *limit) {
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
        return HOST_CALL(getrlimit(resource, limit));
    }
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    *limit = (struct rlimit){soft_limit, darwin_self->max_files};
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    return 0;
}

int darwin_fd_limit(void) {
    return soft_limit;
}

// As in poll_nocancel of xnu-12377.1.9, bsd/kern/sys_generic.c.
bool darwin_fd_poll_permitted(nfds_t count) {
    return count <= OPEN_MAX &&
           (count <= (nfds_t)soft_limit || (darwin_cred_current()->uid == 0 && count <= FD_SETSIZE));
}

int darwin_limit_set(int resource, const struct rlimit *limit) {
    if (resource == RLIMIT_NPROC) {
        return darwin_process_limit_set(limit);
    }
#ifdef DARWIN_WORKER
    struct rlimit current;
    if (resource != RLIMIT_NOFILE && HOST_CALL(getrlimit(resource, &current)) == 0 &&
        limit->rlim_max < current.rlim_max) {
        worker_taint();
    }
#endif
    if (resource != RLIMIT_NOFILE) {
        int status = HOST_CALL(setrlimit(resource, limit));
#ifdef DARWIN_WORKER
        if (status == 0) {
            program_limit_changed(resource, limit);
        }
#endif
        return status;
    }
    if (limit->rlim_cur > limit->rlim_max) {
        return -EINVAL;
    }
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    if (limit->rlim_max > (rlim_t)darwin_self->max_files) {
        os_unfair_lock_unlock(&darwin_kernel_locks.fd);
        return -EPERM;
    }
    struct rlimit host = {limit->rlim_cur, full_limit.rlim_max};
    int status = unlimited_depth > 0 ? 0 : HOST_CALL(setrlimit(RLIMIT_NOFILE, &host));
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
