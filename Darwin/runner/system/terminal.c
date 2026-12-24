#ifndef DARWIN_WORKER

#include "runner/process/procinfo.h"
#include "runner/runtime.h"
#include "runner/sandbox/sandbox.h"
#include "runner/shim.h"

#include <stdarg.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <util.h>

enum : int {
    MASTER_MAJOR = 15,
    SLAVE_MAJOR = 16,
};

static bool holds_master(pid_t pid, int number) {
    darwin_fd_info *files;
    int count = darwin_member_fds(pid, &files);
    if (count < 0) {
        return errno != ESRCH;
    }
    bool found = false;
    for (int i = 0; i < count && !found; ++i) {
        darwin_vnode_fd_info info;
        found = files[i].type == XNU_PROX_FDTYPE_VNODE &&
                proc_pidfdinfo(pid, files[i].fd, XNU_PROC_PIDFDVNODEINFO, &info, sizeof(info)) == sizeof(info) &&
                S_ISCHR(info.stat.vst_mode) && (dev_t)info.stat.vst_rdev == makedev(MASTER_MAJOR, number);
    }
    free(files);
    return found;
}

bool darwin_terminal_identity(const struct stat *slave, uint32_t *identity) {
    if (major(slave->st_rdev) != SLAVE_MAJOR) {
        return false;
    }
    // The kernel makes the node of a slave again for each terminal, but keeps it as long as a slave is open.
    *identity = (uint32_t)slave->st_ino;
    int saved = errno;
    const darwin_slot *slot = nullptr;
    pid_t pid;
    bool found = false;
    while (!found && darwin_member_next(darwin_runtime.registry, &slot, &pid)) {
        found = holds_master(pid, minor(slave->st_rdev));
    }
    errno = saved;
    return found;
}

static void issue_extension(int fd, bool master) {
    int saved = errno;
    char name[128];
    struct stat info;
    if (master ? ptsname_r(fd, name, sizeof(name)) == 0 && stat(name, &info) == 0 : fstat(fd, &info) == 0) {
        darwin_sandbox_issue_pty(&info);
    }
    errno = saved;
}

static int shim_grantpt(int fd) {
    int result = grantpt(fd);
    if (result == 0) {
        issue_extension(fd, true);
    }
    return result;
}
DARWIN_SHIM(grantpt)

static int shim_ioctl(int fd, unsigned long request, ...) {
    va_list arguments;
    va_start(arguments, request);
    void *argument = va_arg(arguments, void *);
    va_end(arguments);
    int result = ioctl(fd, request, argument);
    if (result == 0 && request == TIOCPTYGRANT) {
        issue_extension(fd, true);
    }
    return result;
}
DARWIN_SHIM(ioctl)

static int shim_openpty(int *master, int *slave, char *name, struct termios *termios, struct winsize *size) {
    int result = openpty(master, slave, name, termios, size);
    if (result == 0) {
        issue_extension(*slave, false);
    }
    return result;
}
DARWIN_SHIM(openpty)

static pid_t shim_forkpty(int *master, char *name, struct termios *termios, struct winsize *size) {
    pid_t pid = forkpty(master, name, termios, size);
    if (pid == 0) {
        issue_extension(STDIN_FILENO, false);
    } else if (pid > 0) {
        issue_extension(*master, true);
    }
    return pid;
}
DARWIN_SHIM(forkpty)

#endif
