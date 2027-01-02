#include "worker/program.h"

#include "shared/gate.h"
#include "shared/proc_info.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct rlimit program_limits[RLIM_NLIMITS];
DARWIN_UNGATED(program_limits)
bool program_limits_changed;
DARWIN_UNGATED(program_limits_changed)
fd_set program_host_files;
DARWIN_UNGATED(program_host_files)

bool program_host_file(int fd) {
    return (unsigned)fd < FD_SETSIZE && FD_ISSET(fd, &program_host_files);
}
DARWIN_ENTRY(program_host_file)

void program_host_file_closed(int fd) {
    if (program_host_file(fd)) {
        __atomic_fetch_and(&program_host_files.fds_bits[fd / __DARWIN_NFDBITS], ~(1U << (fd % __DARWIN_NFDBITS)),
                           __ATOMIC_RELAXED);
    }
}

void program_limit_changed(int resource, const struct rlimit *limit) {
    if ((unsigned)resource < RLIM_NLIMITS) {
        program_limits[resource] = *limit;
        program_limits_changed = true;
    }
}
DARWIN_ENTRY(program_limit_changed)

static bool fd_flavor_guarded(int fd, int flavor, bool *known) {
    union {
        struct xnu_proc_fileinfo file;
        uint8_t bytes[1280];
    } info;

    if (proc_pidfdinfo((getpid)(), fd, flavor, &info, sizeof(info)) < (int)sizeof(info.file)) {
        if (known) {
            *known = false;
        }
        return false;
    }
    if (known) {
        *known = true;
    }
    return (info.file.fi_status & XNU_PROC_FP_GUARDED) != 0;
}

bool program_guarded_fd_type(int fd, uint32_t type) {
    int flavor;
    switch (type) {
    case XNU_PROX_FDTYPE_VNODE:
        flavor = XNU_PROC_PIDFDVNODEINFO;
        break;
    case XNU_PROX_FDTYPE_SOCKET:
        flavor = XNU_PROC_PIDFDSOCKETINFO;
        break;
    case XNU_PROX_FDTYPE_PSHM:
        flavor = XNU_PROC_PIDFDPSHMINFO;
        break;
    case XNU_PROX_FDTYPE_PSEM:
        flavor = XNU_PROC_PIDFDPSEMINFO;
        break;
    case XNU_PROX_FDTYPE_KQUEUE:
        flavor = XNU_PROC_PIDFDKQUEUEINFO;
        break;
    case XNU_PROX_FDTYPE_PIPE:
        flavor = XNU_PROC_PIDFDPIPEINFO;
        break;
    case XNU_PROX_FDTYPE_CHANNEL:
        flavor = XNU_PROC_PIDFDCHANNELINFO;
        break;
    default:
        return true;
    }
    int saved = errno;
    bool guarded = fd_flavor_guarded(fd, flavor, nullptr);
    errno = saved;
    return guarded;
}
DARWIN_ENTRY(program_guarded_fd_type)

bool program_guarded_fd(int fd) {
    if (fd < 0) {
        return false;
    }
    int saved = errno;
    if (fcntl(fd, F_GETFD) < 0) {
        errno = saved;
        return false;
    }
    struct stat info;
    bool guarded = false;
    if (fstat(fd, &info) < 0) {
        guarded = errno == EBADF;
    } else if (S_ISSOCK(info.st_mode)) {
        guarded = fd_flavor_guarded(fd, XNU_PROC_PIDFDSOCKETINFO, nullptr);
    } else if (S_ISFIFO(info.st_mode)) {
        bool known = false;
        guarded = fd_flavor_guarded(fd, XNU_PROC_PIDFDPIPEINFO, &known);
        if (!known) {
            guarded = fd_flavor_guarded(fd, XNU_PROC_PIDFDKQUEUEINFO, &known);
        }
        if (!known) {
            guarded = fd_flavor_guarded(fd, XNU_PROC_PIDFDVNODEINFO, nullptr);
        }
    } else {
        bool known = false;
        guarded = fd_flavor_guarded(fd, XNU_PROC_PIDFDVNODEINFO, &known);
        if (!known) {
            guarded = fd_flavor_guarded(fd, XNU_PROC_PIDFDPSHMINFO, &known);
        }
        if (!known) {
            guarded = fd_flavor_guarded(fd, XNU_PROC_PIDFDPSEMINFO, nullptr);
        }
    }
    errno = saved;
    return guarded;
}
DARWIN_ENTRY(program_guarded_fd)
