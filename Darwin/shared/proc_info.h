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

// struct vnode_fdinfo
typedef struct {
    struct xnu_proc_fileinfo file;

    struct {
        uint32_t vst_dev;
        uint16_t vst_mode;
        uint16_t vst_nlink;
        uint64_t vst_ino;
        uid_t vst_uid;
        gid_t vst_gid;
        int64_t vst_times[8];
        off_t vst_size;
        int64_t vst_blocks;
        int32_t vst_blksize;
        uint32_t vst_flags;
        uint32_t vst_gen;
        uint32_t vst_rdev;
        int64_t vst_qspare[2];
    } stat;

    int32_t type;
    int32_t pad;
    int32_t fsid[2];
} darwin_vnode_fd_info;

static_assert(sizeof(darwin_vnode_fd_info) == 176);

// The start of struct socket_fdinfo as far as sockets of the Internet protocols need it.
struct xnu_socket_fdinfo {
    struct xnu_proc_fileinfo pfi;
    uint8_t reserved[160];
    int32_t soi_family;
    uint8_t options[68];
    int32_t soi_kind;
    uint32_t rfu;
    int32_t insi_fport;
    int32_t insi_lport;
};

static_assert(offsetof(struct xnu_socket_fdinfo, soi_family) == 184);
static_assert(offsetof(struct xnu_socket_fdinfo, soi_kind) == 256);
static_assert(offsetof(struct xnu_socket_fdinfo, insi_lport) == 268);

int proc_pidinfo(int pid, int flavor, uint64_t argument, void *buffer, int size);
int proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int size);
