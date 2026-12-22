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
    XNU_PROC_PIDREGIONPATH = 21,

    XNU_PROC_PIDFDVNODEPATHINFO = 2,

    XNU_PROX_FDTYPE_VNODE = 1,
};

// struct proc_fdinfo
typedef struct {
    int32_t fd;
    uint32_t type;
} darwin_fd_info;

int proc_pidinfo(int pid, int flavor, uint64_t argument, void *buffer, int size);
int proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int size);
