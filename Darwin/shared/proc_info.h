#pragma once

#include "shared/common.h"

// <sys/proc_info.h> and <libproc.h>, which the iOS SDK lacks.
enum {
    XNU_PROC_PIDLISTFDS = 1,
    XNU_PROC_PIDTASKALLINFO = 2,
    XNU_PROC_PIDTBSDINFO = 3,
    XNU_PROC_PIDLISTTHREADS = 6,
    XNU_PROC_PIDREGIONPATHINFO = 8,
    XNU_PROC_PIDVNODEPATHINFO = 9,
    XNU_PROC_PIDTHREADPATHINFO = 10,
    XNU_PROC_PIDPATHINFO = 11,
    XNU_PROC_PIDT_SHORTBSDINFO = 13,
    XNU_PROC_PIDUNIQIDENTIFIERINFO = 17,
    XNU_PROC_PIDREGIONPATH = 31,

    XNU_PROC_PIDFDVNODEINFO = 1,
    XNU_PROC_PIDFDVNODEPATHINFO = 2,
    XNU_PROC_PIDFDSOCKETINFO = 3,
    XNU_PROC_PIDFDPSEMINFO = 4,
    XNU_PROC_PIDFDPSHMINFO = 5,
    XNU_PROC_PIDFDPIPEINFO = 6,
    XNU_PROC_PIDFDKQUEUEINFO = 7,
    XNU_PROC_PIDFDCHANNELINFO = 10,

    XNU_PROC_FP_GUARDED = 4,

    XNU_PROX_FDTYPE_ATALK = 0,
    XNU_PROX_FDTYPE_VNODE = 1,
    XNU_PROX_FDTYPE_SOCKET = 2,
    XNU_PROX_FDTYPE_PSHM = 3,
    XNU_PROX_FDTYPE_PSEM = 4,
    XNU_PROX_FDTYPE_KQUEUE = 5,
    XNU_PROX_FDTYPE_PIPE = 6,
    XNU_PROX_FDTYPE_FSEVENTS = 7,
    XNU_PROX_FDTYPE_NETPOLICY = 9,
    XNU_PROX_FDTYPE_CHANNEL = 10,
    XNU_PROX_FDTYPE_NEXUS = 11,
};

// struct proc_fdinfo
typedef struct {
    int32_t fd;
    uint32_t type;
} darwin_fd_info;

struct xnu_proc_fileinfo {
    uint32_t fi_openflags;
    uint32_t fi_status;
    off_t fi_offset;
    int32_t fi_type;
    uint32_t fi_guardflags;
};

static_assert(sizeof(struct xnu_proc_fileinfo) == 24);

int proc_pidinfo(int pid, int flavor, uint64_t argument, void *buffer, int size);
int proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int size);
