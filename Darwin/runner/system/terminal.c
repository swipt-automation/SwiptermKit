#ifndef DARWIN_WORKER

#include "runner/process/procinfo.h"
#include "runner/runtime.h"
#include "runner/sandbox/sandbox.h"
#include "shared/allocation.h"
#include "shared/gate.h"

#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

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
                S_ISCHR(info.vnode.stat.vst_mode) && (dev_t)info.vnode.stat.vst_rdev == makedev(MASTER_MAJOR, number);
    }
    runtime_free(files);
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

void darwin_terminal_opened(int slave) {
    int saved = errno;
    struct stat info;
    if (fstat(slave, &info) == 0) {
        darwin_sandbox_issue_pty(&info);
    }
    errno = saved;
}
DARWIN_ENTRY(darwin_terminal_opened)

void darwin_terminal_granted(int master) {
    int saved = errno;
    char name[128];
    struct stat info;
    if (ioctl(master, TIOCPTYGNAME, name) == 0 && stat(name, &info) == 0) {
        darwin_sandbox_issue_pty(&info);
    }
    errno = saved;
}
DARWIN_ENTRY(darwin_terminal_granted)

#endif
