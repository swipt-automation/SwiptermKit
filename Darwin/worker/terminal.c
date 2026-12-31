#include "worker/terminal.h"

#include "broker/message.h"
#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/sandbox/sandbox.h"
#include "runner/system/usb.h"
#include "worker/control.h"
#include "worker/shim.h"
#include "worker/process.h"
#include "worker/program.h"

#include <errno.h>
#include <fcntl.h>
#include <paths.h>
#include <readpassphrase.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/filio.h>
#include <sys/param.h>
#include <sys/ttycom.h>
#include <sys/ttydefaults.h>
#include <sys/uio.h>
#include <unistd.h>

#ifndef TIOCGSID
#define TIOCGSID _IOR('t', 99, int)
#endif

enum : int {
    TERMINAL_FDS = 1 << 16,
    // The device numbers that macOS uses.
    MASTER_MAJOR = 15,
    SLAVE_MAJOR = 16,
    CONTROLLING_MAJOR = 2,
    // The slaves follow.
    CONTROLLING_INODE = 0xFFFE,
    MASTER_INODE = 0xFFFF,
    SLAVE_INODE = 0x10000,
};

typedef struct terminal {
    struct terminal *next;
    _Atomic uint32_t refs;
    darwin_pty_handle handle;
} terminal;

static terminal not_terminal;
static _Atomic(terminal *) terminals[TERMINAL_FDS];
static _Atomic int terminal_high_fd = -1;
static _Atomic(terminal *) retired;
static _Atomic uint32_t users;

// MARK: - Descriptors

static void record_high_fd(int fd) {
    int high = atomic_load_explicit(&terminal_high_fd, memory_order_relaxed);
    while (fd > high && !atomic_compare_exchange_weak_explicit(&terminal_high_fd, &high, fd, memory_order_relaxed,
                                                               memory_order_relaxed)) {}
}

static bool retain_terminal(terminal *item) {
    uint32_t count = atomic_load_explicit(&item->refs, memory_order_relaxed);
    while (count > 0) {
        if (atomic_compare_exchange_weak_explicit(&item->refs, &count, count + 1, memory_order_relaxed,
                                                  memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

static void reclaim_retired(void) {
    if (!atomic_load_explicit(&retired, memory_order_acquire)) {
        return;
    }
    // Only what was retired before the check is unreachable for sure.
    terminal *list = atomic_exchange(&retired, nullptr);
    if (users) {
        while (list) {
            terminal *next = list->next;
            list->next = retired;
            while (!atomic_compare_exchange_weak(&retired, &list->next, list)) {}
            list = next;
        }
        return;
    }
    while (list) {
        terminal *next = list->next;
        darwin_client_pty_release(&list->handle);
        free(list);
        list = next;
    }
}

static void retire_terminal(terminal *item) {
    if (atomic_fetch_sub_explicit(&item->refs, 1, memory_order_acq_rel) == 1) {
        item->next = retired;
        while (!atomic_compare_exchange_weak(&retired, &item->next, item)) {}
    }
    reclaim_retired();
}

bool terminal_is_non_terminal(int fd) {
    if ((unsigned)fd >= TERMINAL_FDS) {
        return false;
    }
    const terminal *found = atomic_load_explicit(&terminals[fd], memory_order_relaxed);
    if (found) {
        return found == &not_terminal;
    }
    int saved = errno;
    struct stat info;
    bool excluded = fstat(fd, &info) == 0 && !S_ISSOCK(info.st_mode);
    errno = saved;
    return excluded;
}

void terminal_mark_non_terminal(int fd) {
    if ((unsigned)fd >= TERMINAL_FDS) {
        return;
    }
    terminal *expected = nullptr;
    if (atomic_compare_exchange_strong_explicit(&terminals[fd], &expected, &not_terminal, memory_order_release,
                                                memory_order_relaxed)) {
        record_high_fd(fd);
    }
}

static bool enter(int fd, darwin_pty_handle *handle) {
    if ((unsigned)fd >= TERMINAL_FDS || !darwin_fd_public(fd) || darwin_vfd_is_virtual(fd)) {
        return false;
    }
    if (atomic_load_explicit(&terminals[fd], memory_order_relaxed) == &not_terminal) {
        return false;
    }
    ++users;
    terminal *found = atomic_load_explicit(&terminals[fd], memory_order_acquire);
    if (!found) {
        int saved = errno;
        if (!darwin_fd_visible(fd)) {
            errno = saved;
            --users;
            return false;
        }
        darwin_pty_handle identified;
        int error = darwin_client_pty_identify(worker_process.broker, fd, &identified);
        errno = saved;
        if (error && error != ENOTTY) {
            --users;
            return false;
        }
        found = &not_terminal;
        if (!error) {
            found = malloc(sizeof(*found));
            *found = (terminal){.refs = 1, .handle = identified};
        }
        terminal *expected = nullptr;
        if (!atomic_compare_exchange_strong_explicit(&terminals[fd], &expected, found, memory_order_release,
                                                     memory_order_acquire)) {
            if (found != &not_terminal) {
                darwin_client_pty_release(&found->handle);
                free(found);
            }
            found = expected;
        } else {
            record_high_fd(fd);
        }
    }
    if (found == &not_terminal) {
        --users;
        return false;
    }
    *handle = found->handle;
    return true;
}

bool terminal_enter(int fd, darwin_pty_handle *handle) {
    return enter(fd, handle);
}

void terminal_leave(void) {
    --users;
}

void terminal_inherit(int source, int target) {
    if (source == target || (unsigned)source >= TERMINAL_FDS || (unsigned)target >= TERMINAL_FDS ||
        !darwin_fd_public(source)) {
        return;
    }
    terminal *found = atomic_load_explicit(&terminals[source], memory_order_relaxed);
    if (found == &not_terminal) {
        terminal_mark_non_terminal(target);
        return;
    }
    if (!found) {
        darwin_pty_handle unused;
        if (enter(source, &unused)) {
            terminal_leave();
        }
        found = atomic_load_explicit(&terminals[source], memory_order_relaxed);
        if (found == &not_terminal) {
            terminal_mark_non_terminal(target);
            return;
        }
        if (!found) {
            return;
        }
    }
    ++users;
    found = atomic_load_explicit(&terminals[source], memory_order_acquire);
    terminal *retained = nullptr;
    if (found == &not_terminal) {
        retained = &not_terminal;
    } else if (found && retain_terminal(found)) {
        retained = found;
    }
    --users;
    if (!retained) {
        return;
    }
    if (retained == &not_terminal) {
        terminal_mark_non_terminal(target);
        return;
    }
    terminal *previous = atomic_exchange_explicit(&terminals[target], retained, memory_order_release);
    record_high_fd(target);
    if (previous && previous != &not_terminal) {
        retire_terminal(previous);
    }
}

void terminal_forget(int fd) {
    if ((unsigned)fd >= TERMINAL_FDS) {
        return;
    }
    terminal *found = atomic_exchange_explicit(&terminals[fd], nullptr, memory_order_acq_rel);
    if (found && found != &not_terminal) {
        retire_terminal(found);
        return;
    }
    reclaim_retired();
}

void terminals_reset(void) {
    users = 0;
    int high = atomic_exchange_explicit(&terminal_high_fd, -1, memory_order_relaxed);
    if (high >= TERMINAL_FDS) {
        high = TERMINAL_FDS - 1;
    }
    for (int fd = 0; fd <= high; ++fd) {
        if (atomic_load_explicit(&terminals[fd], memory_order_relaxed)) {
            terminal_forget(fd);
        }
    }
    reclaim_retired();
}

static int adopt(int fd, const darwin_pty_handle *handle, int flags) {
    int adopted = darwin_fd_imported_with(fd, ^bool(int number) {
        if ((flags & O_NONBLOCK) && fcntl(number, F_SETFL, O_NONBLOCK) != 0) {
            return false;
        }
        fcntl(number, F_SETFD, flags & O_CLOEXEC ? FD_CLOEXEC : 0);
        terminal *item = malloc(sizeof(*item));
        *item = (terminal){.refs = 1, .handle = *handle};
        terminal *previous = atomic_exchange_explicit(&terminals[number], item, memory_order_release);
        record_high_fd(number);
        if (previous && previous != &not_terminal) {
            retire_terminal(previous);
        }
        return true;
    });
    if (adopted < 0) {
        int saved = errno;
        darwin_pty_handle copy = *handle;
        darwin_client_pty_release(&copy);
        errno = saved;
    }
    return adopted;
}

static bool interrupted(int error, uint64_t before) {
    return error == EINTR && before != signals_interruptions();
}

// MARK: - Names

static void slave_name(uint32_t pty, char name[TERMINAL_NAME_SIZE]) {
    snprintf(name, TERMINAL_NAME_SIZE, "/dev/ttys%03u", pty);
}

static bool parse_slave(const char *path, uint32_t *pty) {
    static const char prefix[] = "/dev/ttys";
    if (strncmp(path, prefix, sizeof(prefix) - 1) != 0) {
        return false;
    }
    const char *digits = path + sizeof(prefix) - 1;
    size_t length = strspn(digits, "0123456789");
    if (length < 3 || length > 9 || digits[length]) {
        return false;
    }
    *pty = (uint32_t)strtoul(digits, nullptr, 10);
    return *pty != 0;
}

static int open_slave(uint32_t pty, int flags) {
    int fd;
    darwin_pty_handle handle;
    int error = darwin_client_pty_open_slave(worker_process.broker, pty, (flags & O_NOCTTY) != 0,
                                             darwin_cred_current()->uid == 0, &fd, &handle);
    return error ? shim_fail(error) : adopt(fd, &handle, flags);
}

static int open_master(int flags, const struct termios *termios, const struct winsize *size,
                       darwin_pty_handle *handle) {
    int fd;
    int error = darwin_client_pty_open_master(worker_process.broker, termios, size, &fd, handle);
    return error ? shim_fail(error) : adopt(fd, handle, flags);
}

bool terminal_open(const char *path, int flags, int *fd_out) {
    uint32_t pty;
    if (strcmp(path, _PATH_TTY) == 0) {
        *fd_out = worker_process.pty ? open_slave(0, flags | O_NOCTTY) : shim_fail(ENXIO);
        return true;
    }
    if (strcmp(path, "/dev/ptmx") == 0) {
        darwin_pty_handle handle;
        *fd_out = open_master(flags, nullptr, nullptr, &handle);
        return true;
    }
    if (parse_slave(path, &pty)) {
        *fd_out = open_slave(pty, flags);
        return true;
    }
    return false;
}

static void describe(struct stat *info, ino_t inode, dev_t device, mode_t permissions) {
    *info = (struct stat){
        .st_ino = inode,
        .st_mode = S_IFCHR | permissions,
        .st_rdev = device,
        .st_nlink = 1,
        .st_blksize = 65536,
    };
}

bool terminal_stat_path(const char *path, struct stat *info) {
    uint32_t pty;
    mode_t mode;
    if (strcmp(path, _PATH_TTY) == 0) {
        describe(info, CONTROLLING_INODE, makedev(CONTROLLING_MAJOR, 0), 0666);
    } else if (strcmp(path, "/dev/ptmx") == 0) {
        describe(info, MASTER_INODE, makedev(MASTER_MAJOR, 0), 0666);
    } else if (parse_slave(path, &pty) && darwin_client_pty_get_mode(worker_process.broker, pty, &mode) == 0) {
        describe(info, SLAVE_INODE + pty, makedev(SLAVE_MAJOR, pty), mode);
    } else {
        return false;
    }
    return true;
}

bool terminal_set_mode(const char *path, mode_t mode, int *error) {
    uint32_t pty;
    if (!parse_slave(path, &pty)) {
        return false;
    }
    *error = darwin_client_pty_set_mode(worker_process.broker, pty, mode);
    return true;
}

void terminal_stat(int fd, struct stat *info) {
    darwin_pty_handle handle;
    if (S_ISSOCK(info->st_mode) && enter(fd, &handle)) {
        if (handle.endpoint.master) {
            describe(info, MASTER_INODE, makedev(MASTER_MAJOR, handle.endpoint.pty), 0666);
        } else {
            describe(info, SLAVE_INODE + handle.endpoint.pty, makedev(SLAVE_MAJOR, handle.endpoint.pty),
                     (mode_t)atomic_load_explicit(&handle.page->mode, memory_order_relaxed));
        }
        terminal_leave();
    }
}

bool terminal_slave_path(int fd, char *buffer, size_t size) {
    darwin_pty_handle handle;
    if (!enter(fd, &handle)) {
        return false;
    }
    terminal_leave();
    char name[TERMINAL_NAME_SIZE];
    slave_name(handle.endpoint.pty, name);
    return !handle.endpoint.master && strlcpy(buffer, name, size) < size;
}

bool darwin_terminal_identity(const struct stat *slave, uint32_t *identity) {
    return major(slave->st_rdev) == SLAVE_MAJOR &&
           darwin_client_pty_find_master(worker_process.broker, (uint32_t)minor(slave->st_rdev), identity) == 0;
}

bool terminal_path(int fd, char path[TERMINAL_NAME_SIZE]) {
    darwin_pty_handle handle;
    if (!enter(fd, &handle)) {
        return false;
    }
    terminal_leave();
    if (handle.endpoint.master) {
        strlcpy(path, "/dev/ptmx", TERMINAL_NAME_SIZE);
    } else {
        slave_name(handle.endpoint.pty, path);
    }
    return true;
}

static int shim_ttyname_r(int fd, char *buffer, size_t size) {
    if (darwin_vfd_is_virtual(fd)) {
        return ENOTTY;
    }
    char name[TERMINAL_NAME_SIZE];
    if (!terminal_path(fd, name)) {
        return isatty(fd) ? ttyname_r(fd, buffer, size) : errno;
    }
    return strlcpy(buffer, name, size) < size ? 0 : ERANGE;
}
WORKER_SHIM(ttyname_r)

static char *shim_ttyname(int fd) {
    int error = shim_ttyname_r(fd, worker_control->libc.terminal, sizeof(worker_control->libc.terminal));
    if (error) {
        errno = error;
        return nullptr;
    }
    return worker_control->libc.terminal;
}
WORKER_SHIM(ttyname)

int shim_ptsname_r(int fd, char *buffer, size_t size) {
    darwin_pty_handle handle;
    if (!buffer) {
        return shim_fail(EINVAL);
    }
    if (darwin_vfd_is_virtual(fd)) {
        return shim_fail(ENOTTY);
    }
    if (!enter(fd, &handle)) {
        return shim_fail(fcntl(fd, F_GETFD) < 0 ? EBADF : ENOTTY);
    }
    terminal_leave();
    if (!handle.endpoint.master) {
        return shim_fail(ENOTTY);
    }
    char name[TERMINAL_NAME_SIZE];
    slave_name(handle.endpoint.pty, name);
    return strlcpy(buffer, name, size) < size ? 0 : shim_fail(ERANGE);
}
WORKER_SHIM(ptsname_r)

static char *shim_ptsname(int fd) {
    char *name = worker_control->libc.terminal;
    return shim_ptsname_r(fd, name, sizeof(worker_control->libc.terminal)) == 0 ? name : nullptr;
}
WORKER_SHIM(ptsname)

// devname(3) searches the device directory of the host, which the sandbox hides.
static char *shim_devname_r(dev_t device, mode_t type, char *buffer, int size) {
    if (type != S_IFCHR || major(device) != SLAVE_MAJOR) {
        return devname_r(device, type, buffer, size);
    }
    char name[TERMINAL_NAME_SIZE];
    slave_name(minor(device), name);
    const char *leaf = name + sizeof(_PATH_DEV) - 1;
    return strlcpy(buffer, leaf, (size_t)size) < (size_t)size ? buffer : nullptr;
}
WORKER_SHIM(devname_r)

static char *shim_devname(dev_t device, mode_t type) {
    return shim_devname_r(device, type, worker_control->libc.terminal, sizeof(worker_control->libc.terminal));
}
WORKER_SHIM(devname)

static int check_master(int fd) {
    if (darwin_vfd_is_virtual(fd)) {
        return shim_fail(ENOTTY);
    }
    darwin_pty_handle handle;
    if (!enter(fd, &handle)) {
        return shim_fail(fcntl(fd, F_GETFD) < 0 ? EBADF : ENOTTY);
    }
    terminal_leave();
    return handle.endpoint.master ? 0 : shim_fail(EINVAL);
}
WORKER_SHIM_AS(unlockpt, check_master)

static void issue_extension(uint32_t pty) {
    char name[TERMINAL_NAME_SIZE];
    struct stat info;
    slave_name(pty, name);
    terminal_stat_path(name, &info);
    darwin_sandbox_issue_pty(&info);
}

static int shim_grantpt(int fd) {
    if (check_master(fd) != 0) {
        return -1;
    }
    return guest_ioctl(fd, TIOCPTYGRANT, nullptr);
}
WORKER_SHIM(grantpt)

static int shim_posix_openpt(int flags) {
    darwin_pty_handle handle;
    return open_master(flags, nullptr, nullptr, &handle);
}
WORKER_SHIM(posix_openpt)

int guest_openpty(int *master, int *slave, char *name, const struct termios *termios, const struct winsize *size) {
    darwin_pty_handle handle;
    int primary = open_master(0, termios, size, &handle);
    if (primary < 0) {
        return -1;
    }
    int secondary = open_slave(handle.endpoint.pty, O_NOCTTY);
    if (secondary < 0) {
        int saved = errno;
        shim_close(primary);
        errno = saved;
        return -1;
    }
    issue_extension(handle.endpoint.pty);
    *master = primary;
    *slave = secondary;
    if (name) {
        slave_name(handle.endpoint.pty, name);
    }
    return 0;
}
WORKER_SHIM_AS(openpty, guest_openpty)

int guest_login_tty(int fd) {
    guest_setsid();
    if (guest_ioctl(fd, TIOCSCTTY, nullptr) != 0) {
        return -1;
    }
    for (int target = 0; target < 3; ++target) {
        shim_dup2(fd, target);
    }
    if (fd > STDERR_FILENO) {
        shim_close(fd);
    }
    return 0;
}
WORKER_SHIM_AS(login_tty, guest_login_tty)

// MARK: - Input and output

static ssize_t read_terminal(const darwin_pty_handle *handle, int fd, void *buffer, size_t size) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0) {
        return -1;
    }
    for (;;) {
        uint64_t before = signals_interruptions();
        size_t count = 0;
        int error = darwin_client_pty_read(worker_process.broker, handle, fd, buffer, size, (flags & O_NONBLOCK) != 0,
                                           signals_blocked(SIGTTIN), &count);
        if (!error) {
            return (ssize_t)count;
        }
        if (error != EINTR || interrupted(error, before)) {
            return shim_fail(error);
        }
    }
}

ssize_t guest_read(int fd, void *buffer, size_t size) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_read(fd, buffer, size);
    }
    darwin_pty_handle handle;
    if (!enter(fd, &handle)) {
        return read(fd, buffer, size);
    }
    ssize_t result = read_terminal(&handle, fd, buffer, size);
    terminal_leave();
    return result;
}
WORKER_SHIM_AS(read, guest_read)

// The bytes of a read in packet mode belong together, so one read fills all of the vectors.
static ssize_t read_vectors(const darwin_pty_handle *handle, int fd, const struct iovec *vectors, int count) {
    size_t size = 0;
    for (int index = 0; index < count; ++index) {
        size += MIN(vectors[index].iov_len, (size_t)SSIZE_MAX - size);
    }
    size = MIN(size, (size_t)BROKER_READ_MAX);
    uint8_t *bytes = malloc(size);
    if (!bytes) {
        return shim_fail(ENOMEM);
    }
    ssize_t result = read_terminal(handle, fd, bytes, size);
    size_t offset = 0;
    for (int index = 0; result > 0 && offset < (size_t)result; ++index) {
        size_t length = MIN(vectors[index].iov_len, (size_t)result - offset);
        memcpy(vectors[index].iov_base, bytes + offset, length);
        offset += length;
    }
    free(bytes);
    return result;
}

static ssize_t shim_readv(int fd, const struct iovec *vectors, int count) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_readv(fd, vectors, count);
    }
    darwin_pty_handle handle;
    if (count <= 0 || !enter(fd, &handle)) {
        return readv(fd, vectors, count);
    }
    ssize_t result = read_vectors(&handle, fd, vectors, count);
    terminal_leave();
    return result;
}
WORKER_SHIM(readv)

static bool may_write(int fd) {
    darwin_pty_handle handle;
    if (!enter(fd, &handle)) {
        return true;
    }
    int error = 0;
    while (!handle.endpoint.master) {
        uint64_t before = signals_interruptions();
        error = darwin_client_pty_prepare_write(worker_process.broker, &handle, worker_process.group,
                                                signals_blocked(SIGTTOU));
        if (error != EINTR || interrupted(error, before)) {
            break;
        }
    }
    terminal_leave();
    if (error) {
        errno = error;
    }
    return !error;
}

static ssize_t written(int fd, ssize_t result) {
    if (result < 0 && errno == EPIPE) {
        errno = guest_isatty(fd) ? EIO : EPIPE;
    }
    return result;
}

ssize_t guest_write(int fd, const void *buffer, size_t size) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_write(fd, buffer, size);
    }
    return may_write(fd) ? written(fd, write(fd, buffer, size)) : -1;
}
WORKER_SHIM_AS(write, guest_write)

static ssize_t shim_writev(int fd, const struct iovec *vectors, int count) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_writev(fd, vectors, count);
    }
    return may_write(fd) ? written(fd, writev(fd, vectors, count)) : -1;
}
WORKER_SHIM(writev)

static ssize_t shim_pwrite(int fd, const void *buffer, size_t size, off_t offset) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_pwrite(fd, buffer, size, offset);
    }
    return may_write(fd) ? pwrite(fd, buffer, size, offset) : -1;
}
WORKER_SHIM(pwrite)

// MARK: - Control

static int control(const darwin_pty_handle *handle, const darwin_pty_control *request) {
    for (;;) {
        uint64_t before = signals_interruptions();
        int error = darwin_client_pty_control(worker_process.broker, handle, request, signals_blocked(SIGTTOU));
        if (!error) {
            return 0;
        }
        if (error != EINTR || interrupted(error, before)) {
            return shim_fail(error);
        }
    }
}

static bool revoked(const darwin_pty_handle *handle) {
    return !handle->endpoint.master && handle->page->revoked_gen > handle->endpoint.revoked_gen;
}

static int terminal_control(const darwin_pty_handle *handle, unsigned long request, void *argument) {
    if (revoked(handle)) {
        return shim_fail(EIO);
    }
    const darwin_pty_page *page = handle->page;
    darwin_pty_control options = {};
    switch (request) {
    case TIOCGETA:
        darwin_pty_page_termios(page, argument);
        return 0;
    case TIOCSETA:
    case TIOCSETAW:
    case TIOCSETAF:
        options.action = DARWIN_PTY_SET_TERMIOS;
        options.argument = request == TIOCSETA ? TCSANOW : request == TIOCSETAW ? TCSADRAIN : TCSAFLUSH;
        options.termios = *(const struct termios *)argument;
        return control(handle, &options);
    case TIOCGWINSZ:
        darwin_pty_page_window(page, argument);
        return 0;
    case TIOCSWINSZ:
        options.action = DARWIN_PTY_SET_WINDOW;
        options.window = *(const struct winsize *)argument;
        return control(handle, &options);
    case TIOCGPGRP:
        if (!handle->endpoint.master && worker_process.pty != handle->endpoint.pty) {
            return shim_fail(ENOTTY);
        }
        // Unlike 0, this value is no process group that a program could send signals to by accident.
        *(int *)argument = page->foreground ?: INT32_MAX;
        return 0;
    case TIOCSPGRP:
        options.action = DARWIN_PTY_SET_FOREGROUND;
        options.group = *(const int *)argument;
        return control(handle, &options);
    case TIOCGSID:
        if (!page->session) {
            return shim_fail(ENOTTY);
        }
        *(int *)argument = page->session;
        return 0;
    case TIOCSCTTY:
        options.action = DARWIN_PTY_SET_CONTROLLING;
        if (control(handle, &options) != 0) {
            return -1;
        }
        worker_process.pty = handle->endpoint.pty;
        return 0;
    case TIOCNOTTY:
        options.action = DARWIN_PTY_DROP_CONTROLLING;
        if (control(handle, &options) != 0) {
            return -1;
        }
        worker_process.pty = 0;
        return 0;
    case TIOCDRAIN:
        options.action = DARWIN_PTY_DRAIN;
        return control(handle, &options);
    case TIOCFLUSH: {
        int which = argument ? *(const int *)argument : 0;
        options.action = DARWIN_PTY_FLUSH;
        options.argument = which == FREAD ? TCIFLUSH : which == FWRITE ? TCOFLUSH : TCIOFLUSH;
        return control(handle, &options);
    }
    case TIOCSTOP:
    case TIOCSTART:
        options.action = DARWIN_PTY_FLOW;
        options.argument = request == TIOCSTOP ? TCOOFF : TCOON;
        return control(handle, &options);
    case TIOCIXOFF:
    case TIOCIXON:
        options.action = DARWIN_PTY_FLOW;
        options.argument = request == TIOCIXOFF ? TCIOFF : TCION;
        return control(handle, &options);
    case FIONREAD:
        *(int *)argument = (int)(handle->endpoint.master ? page->master_out_avail : page->slave_in_avail);
        return 0;
    case TIOCOUTQ:
        *(int *)argument = handle->endpoint.master ? 0 : (int)page->master_out_avail;
        return 0;
    case TIOCGETD:
        *(int *)argument = TTYDISC;
        return 0;
    case TIOCPTYGNAME: {
        char name[TERMINAL_NAME_SIZE];
        slave_name(handle->endpoint.pty, name);
        strlcpy(argument, name, 128);
        return handle->endpoint.master ? 0 : shim_fail(ENOTTY);
    }
    case TIOCPTYGRANT:
        if (handle->endpoint.master) {
            issue_extension(handle->endpoint.pty);
        }
        [[fallthrough]];
    case TIOCPTYUNLK:
        return handle->endpoint.master ? 0 : shim_fail(ENOTTY);
    case TIOCSTI:
        if (darwin_cred_current()->uid && (handle->endpoint.master || worker_process.pty != handle->endpoint.pty)) {
            return shim_fail(EACCES);
        }
        options.action = DARWIN_PTY_TYPE;
        options.argument = *(const uint8_t *)argument;
        return control(handle, &options);
    case TIOCSIG:
        if (!handle->endpoint.master) {
            return shim_fail(ENOTTY);
        }
        options.action = DARWIN_PTY_SIGNAL;
        options.argument = (int)(intptr_t)argument;
        return options.argument > 0 && options.argument < NSIG ? control(handle, &options) : shim_fail(EINVAL);
    case TIOCEXCL:
    case TIOCNXCL:
        options.action = DARWIN_PTY_SET_EXCLUSIVE;
        options.argument = request == TIOCEXCL;
        return control(handle, &options);
    case TIOCSETD:
        // A pseudo terminal has no other line discipline here.
        return *(const int *)argument == TTYDISC ? 0 : shim_fail(ENXIO);
    case TIOCPKT:
    case TIOCUCNTL:
        if (!handle->endpoint.master) {
            return shim_fail(ENOTTY);
        }
        options.action = request == TIOCPKT ? DARWIN_PTY_SET_PACKET : DARWIN_PTY_SET_USER_CONTROL;
        options.argument = *(const int *)argument != 0;
        return control(handle, &options);
    case TIOCEXT:
        options.action = DARWIN_PTY_SET_EXTERNAL;
        options.argument = *(const int *)argument != 0;
        return control(handle, &options);
    case TIOCGDRAINWAIT:
        *(int *)argument = (int)page->drain_wait;
        return 0;
    case TIOCSDRAINWAIT:
        if (darwin_cred_current()->uid) {
            return shim_fail(EPERM);
        }
        if (*(const int *)argument < 0) {
            return shim_fail(EINVAL);
        }
        options.action = DARWIN_PTY_SET_DRAIN_WAIT;
        options.argument = *(const int *)argument;
        return control(handle, &options);
    case TIOCSBRK:
    case TIOCCBRK:
        return 0;
    default:
        if ((request & ~0xfful) == UIOCCMD(0)) {
            options.action = DARWIN_PTY_USER_COMMAND;
            options.argument = request & 0xff;
            return control(handle, &options);
        }
        return shim_fail(ENOTTY);
    }
}

int guest_ioctl(int fd, unsigned long request, ...) {
    va_list arguments;
    va_start(arguments, request);
    void *argument = va_arg(arguments, void *);
    va_end(arguments);
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_ioctl(fd, request, argument);
    }
    darwin_pty_handle handle;
    if (request == FIONBIO || request == FIOASYNC || request == FIOCLEX || request == FIONCLEX || !enter(fd, &handle)) {
        return ioctl(fd, request, argument);
    }
    int result;
    if (handle.endpoint.master || !darwin_serial_port(handle.endpoint.pty)) {
        result = terminal_control(&handle, request, argument);
    } else {
        const darwin_pty_handle *port = &handle;
        result = darwin_serial_ioctl(handle.endpoint.pty, request, argument, ^(unsigned long number, void *value) {
            return terminal_control(port, number, value);
        });
    }
    terminal_leave();
    return result;
}
WORKER_SHIM_AS(ioctl, guest_ioctl)

int guest_isatty(int fd) {
    if (darwin_vfd_is_virtual(fd)) {
        errno = ENOTTY;
        return 0;
    }
    darwin_pty_handle handle;
    if (enter(fd, &handle)) {
        terminal_leave();
        return 1;
    }
    return isatty(fd);
}
WORKER_SHIM_AS(isatty, guest_isatty)

int guest_tcgetattr(int fd, struct termios *termios) {
    return guest_ioctl(fd, TIOCGETA, termios);
}
WORKER_SHIM_AS(tcgetattr, guest_tcgetattr)

int guest_tcsetattr(int fd, int action, const struct termios *termios) {
    switch (action & ~TCSASOFT) {
    case TCSANOW:
        return guest_ioctl(fd, TIOCSETA, termios);
    case TCSADRAIN:
        return guest_ioctl(fd, TIOCSETAW, termios);
    case TCSAFLUSH:
        return guest_ioctl(fd, TIOCSETAF, termios);
    default:
        return shim_fail(EINVAL);
    }
}
WORKER_SHIM_AS(tcsetattr, guest_tcsetattr)

pid_t guest_tcgetpgrp(int fd) {
    int group;
    return guest_ioctl(fd, TIOCGPGRP, &group) == 0 ? group : -1;
}
WORKER_SHIM_AS(tcgetpgrp, guest_tcgetpgrp)

int guest_tcsetpgrp(int fd, pid_t group) {
    int value = group;
    return guest_ioctl(fd, TIOCSPGRP, &value);
}
WORKER_SHIM_AS(tcsetpgrp, guest_tcsetpgrp)

static pid_t shim_tcgetsid(int fd) {
    int session;
    return guest_ioctl(fd, TIOCGSID, &session) == 0 ? session : -1;
}
WORKER_SHIM(tcgetsid)

static int shim_tcgetwinsize(int fd, struct winsize *size) {
    return guest_ioctl(fd, TIOCGWINSZ, size);
}
WORKER_SHIM(tcgetwinsize)

static int shim_tcsetwinsize(int fd, const struct winsize *size) {
    return guest_ioctl(fd, TIOCSWINSZ, size);
}
WORKER_SHIM(tcsetwinsize)

static int shim_tcdrain(int fd) {
    return guest_ioctl(fd, TIOCDRAIN, nullptr);
}
WORKER_SHIM(tcdrain)

static int shim_tcflush(int fd, int queue) {
    if (queue != TCIFLUSH && queue != TCOFLUSH && queue != TCIOFLUSH) {
        return shim_fail(EINVAL);
    }
    int which = queue == TCIFLUSH ? FREAD : queue == TCOFLUSH ? FWRITE : FREAD | FWRITE;
    return guest_ioctl(fd, TIOCFLUSH, &which);
}
WORKER_SHIM(tcflush)

static int shim_tcflow(int fd, int action) {
    switch (action) {
    case TCOOFF:
        return guest_ioctl(fd, TIOCSTOP, nullptr);
    case TCOON:
        return guest_ioctl(fd, TIOCSTART, nullptr);
    case TCIOFF:
        return guest_ioctl(fd, TIOCIXOFF, nullptr);
    case TCION:
        return guest_ioctl(fd, TIOCIXON, nullptr);
    default:
        return shim_fail(EINVAL);
    }
}
WORKER_SHIM(tcflow)

static int shim_tcsendbreak(int fd, int) {
    if (darwin_vfd_is_virtual(fd)) {
        return shim_fail(ENOTTY);
    }
    darwin_pty_handle handle;
    if (!enter(fd, &handle)) {
        return isatty(fd) ? 0 : -1;
    }
    terminal_leave();
    bool serial = !handle.endpoint.master && darwin_serial_port(handle.endpoint.pty);
    return serial ? darwin_serial_send_break(handle.endpoint.pty) : 0;
}
WORKER_SHIM(tcsendbreak)

// MARK: - Passwords

static volatile sig_atomic_t received[NSIG];

static void remember_signal(int number) {
    received[number] = 1;
}

static char *read_passphrase(const char *prompt, char *buffer, size_t size, int flags) {
    static const int signals[] = {SIGALRM, SIGHUP, SIGINT, SIGPIPE, SIGQUIT, SIGTERM, SIGTSTP, SIGTTIN, SIGTTOU};

    enum { SIGNAL_COUNT = sizeof(signals) / sizeof(*signals) };

    if (!size) {
        errno = EINVAL;
        return nullptr;
    }
    for (;;) {
        struct sigaction previous[SIGNAL_COUNT], action = {.sa_handler = remember_signal};
        int input = STDIN_FILENO, output = STDERR_FILENO, terminal = -1;
        if (!(flags & RPP_STDIN)) {
            if (!terminal_open(_PATH_TTY, O_RDWR | O_CLOEXEC, &terminal) || terminal < 0) {
                if (flags & RPP_REQUIRE_TTY) {
                    errno = ENOTTY;
                    return nullptr;
                }
            } else {
                input = output = terminal;
            }
        }
        for (size_t index = 0; index < SIGNAL_COUNT; ++index) {
            received[signals[index]] = 0;
            guest_sigaction(signals[index], &action, &previous[index]);
        }
        struct termios original, silent;
        bool changed = false;
        if (guest_tcgetattr(input, &original) == 0) {
            silent = original;
            if (!(flags & RPP_ECHO_ON)) {
                silent.c_lflag &= ~(tcflag_t)(ECHO | ECHONL);
            }
            silent.c_cc[VSTATUS] = _POSIX_VDISABLE;
            changed = guest_tcsetattr(input, TCSAFLUSH | TCSASOFT, &silent) == 0;
        }
        if (!(flags & RPP_STDIN)) {
            guest_write(output, prompt, strlen(prompt));
        }
        char character;
        size_t length = 0;
        ssize_t count;
        while ((count = guest_read(input, &character, 1)) == 1 && character != '\n' && character != '\r') {
            if (length + 1 < size) {
                if (flags & RPP_SEVENBIT) {
                    character &= 0x7F;
                }
                if (flags & RPP_FORCELOWER) {
                    character = (char)tolower((unsigned char)character);
                }
                if (flags & RPP_FORCEUPPER) {
                    character = (char)toupper((unsigned char)character);
                }
                buffer[length++] = character;
            }
        }
        buffer[length] = '\0';
        int saved = errno;
        if (changed) {
            if (!(silent.c_lflag & ECHO)) {
                guest_write(output, "\n", 1);
            }
            while (guest_tcsetattr(input, TCSAFLUSH | TCSASOFT, &original) != 0 && errno == EINTR &&
                   !received[SIGTTOU]) {}
        }
        for (size_t index = 0; index < SIGNAL_COUNT; ++index) {
            guest_sigaction(signals[index], &previous[index], nullptr);
        }
        if (terminal >= 0) {
            shim_close(terminal);
        }
        bool restart = false;
        for (size_t index = 0; index < SIGNAL_COUNT; ++index) {
            int number = signals[index];
            if (received[number]) {
                guest_kill(worker_process.id, number);
                restart |= number == SIGTSTP || number == SIGTTIN || number == SIGTTOU;
            }
        }
        if (!restart) {
            errno = saved;
            return count < 0 ? nullptr : buffer;
        }
    }
}
WORKER_SHIM_AS(readpassphrase, read_passphrase)

static char *shim_getpass(const char *prompt) {
    char *buffer = worker_control->libc.password;
    if (!read_passphrase(prompt, buffer, sizeof(worker_control->libc.password), RPP_ECHO_OFF)) {
        *buffer = '\0';
    }
    return buffer;
}
WORKER_SHIM(getpass)
