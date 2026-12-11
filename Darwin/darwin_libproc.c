#include "darwin_procinfo.h"

#include <errno.h>
#include <fcntl.h>
#include <mach-o/loader.h>
#include <mach/mach_time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

// MARK: - XNU ABI

enum {
    XNU_PROC_INFO_CALL_LISTPIDS = 1,
    XNU_PROC_INFO_CALL_PIDINFO = 2,
    XNU_PROC_INFO_CALL_PIDFDINFO = 3,
    XNU_PROC_INFO_CALL_PIDRUSAGE = 9,

    XNU_PROC_ALL_PIDS = 1,
    XNU_PROC_PGRP_ONLY = 2,
    XNU_PROC_TTY_ONLY = 3,
    XNU_PROC_UID_ONLY = 4,
    XNU_PROC_RUID_ONLY = 5,
    XNU_PROC_PPID_ONLY = 6,

    XNU_PROC_PIDLISTFDS = 1,
    XNU_PROC_PIDTASKALLINFO = 2,
    XNU_PROC_PIDTBSDINFO = 3,
    XNU_PROC_PIDTASKINFO = 4,
    XNU_PROC_PIDTHREADINFO = 5,
    XNU_PROC_PIDLISTTHREADS = 6,
    XNU_PROC_PIDVNODEPATHINFO = 9,
    XNU_PROC_PIDPATHINFO = 11,
    XNU_PROC_PIDT_SHORTBSDINFO = 13,
    XNU_PROC_PIDTHREADID64INFO = 15,
    XNU_PROC_PIDARCHINFO = 19,
    XNU_PROC_PIDREGIONPATH = 21,
    XNU_PROC_PIDLISTTHREADIDS = 28,

    XNU_PROC_PIDFDVNODEINFO = 1,
    XNU_PROC_PIDFDVNODEPATHINFO = 2,

    XNU_PROX_FDTYPE_VNODE = 1,
    XNU_PROX_FDTYPE_SOCKET = 2,
    XNU_PROX_FDTYPE_KQUEUE = 5,
    XNU_PROX_FDTYPE_PIPE = 6,

    XNU_PROC_FLAG_INEXIT = 4,
    XNU_PROC_FLAG_LP64 = 0x10,
    XNU_PROC_FLAG_SLEADER = 0x20,
    XNU_PROC_FLAG_CTTY = 0x40,
    XNU_PROC_FLAG_CONTROLT = 0x80,
    XNU_PROC_FLAG_PSUGID = 0x2000,
    XNU_PROC_FLAG_EXEC = 0x4000,

    XNU_PROC_FP_SHARED = 1,
    XNU_PROC_FP_CLEXEC = 2,

    XNU_VREG = 1,
    XNU_VDIR = 2,
    XNU_VBLK = 3,
    XNU_VCHR = 4,
    XNU_VLNK = 5,
    XNU_VSOCK = 6,
    XNU_VFIFO = 7,

    XNU_MAXTHREADNAMESIZE = 64,
};

struct xnu_proc_bsdinfo {
    uint32_t pbi_flags;
    uint32_t pbi_status;
    uint32_t pbi_xstatus;
    uint32_t pbi_pid;
    uint32_t pbi_ppid;
    uid_t pbi_uid;
    gid_t pbi_gid;
    uid_t pbi_ruid;
    gid_t pbi_rgid;
    uid_t pbi_svuid;
    gid_t pbi_svgid;
    uint32_t rfu_1;
    char pbi_comm[MAXCOMLEN];
    char pbi_name[2 * MAXCOMLEN];
    uint32_t pbi_nfiles;
    uint32_t pbi_pgid;
    uint32_t pbi_pjobc;
    uint32_t e_tdev;
    uint32_t e_tpgid;
    int32_t pbi_nice;
    uint64_t pbi_start_tvsec;
    uint64_t pbi_start_tvusec;
};

struct xnu_proc_bsdshortinfo {
    uint32_t pbsi_pid;
    uint32_t pbsi_ppid;
    uint32_t pbsi_pgid;
    uint32_t pbsi_status;
    char pbsi_comm[MAXCOMLEN];
    uint32_t pbsi_flags;
    uid_t pbsi_uid;
    gid_t pbsi_gid;
    uid_t pbsi_ruid;
    gid_t pbsi_rgid;
    uid_t pbsi_svuid;
    gid_t pbsi_svgid;
    uint32_t pbsi_rfu;
};

struct xnu_proc_taskinfo {
    uint64_t pti_virtual_size;
    uint64_t pti_resident_size;
    uint64_t pti_total_user;
    uint64_t pti_total_system;
    uint64_t pti_threads_user;
    uint64_t pti_threads_system;
    int32_t pti_policy;
    int32_t pti_faults;
    int32_t pti_pageins;
    int32_t pti_cow_faults;
    int32_t pti_messages_sent;
    int32_t pti_messages_received;
    int32_t pti_syscalls_mach;
    int32_t pti_syscalls_unix;
    int32_t pti_csw;
    int32_t pti_threadnum;
    int32_t pti_numrunning;
    int32_t pti_priority;
};

struct xnu_proc_taskallinfo {
    struct xnu_proc_bsdinfo pbsd;
    struct xnu_proc_taskinfo ptinfo;
};

struct xnu_proc_threadinfo {
    uint64_t pth_user_time;
    uint64_t pth_system_time;
    int32_t pth_cpu_usage;
    int32_t pth_policy;
    int32_t pth_run_state;
    int32_t pth_flags;
    int32_t pth_sleep_time;
    int32_t pth_curpri;
    int32_t pth_priority;
    int32_t pth_maxpriority;
    char pth_name[XNU_MAXTHREADNAMESIZE];
};

struct xnu_vinfo_stat {
    uint32_t vst_dev;
    uint16_t vst_mode;
    uint16_t vst_nlink;
    uint64_t vst_ino;
    uid_t vst_uid;
    gid_t vst_gid;
    int64_t vst_atime;
    int64_t vst_atimensec;
    int64_t vst_mtime;
    int64_t vst_mtimensec;
    int64_t vst_ctime;
    int64_t vst_ctimensec;
    int64_t vst_birthtime;
    int64_t vst_birthtimensec;
    off_t vst_size;
    int64_t vst_blocks;
    int32_t vst_blksize;
    uint32_t vst_flags;
    uint32_t vst_gen;
    uint32_t vst_rdev;
    int64_t vst_qspare[2];
};

struct xnu_vnode_info {
    struct xnu_vinfo_stat vi_stat;
    int vi_type;
    int vi_pad;
    fsid_t vi_fsid;
};

struct xnu_vnode_info_path {
    struct xnu_vnode_info vip_vi;
    char vip_path[MAXPATHLEN];
};

struct xnu_proc_fileinfo {
    uint32_t fi_openflags;
    uint32_t fi_status;
    off_t fi_offset;
    int32_t fi_type;
    uint32_t fi_guardflags;
};

struct xnu_vnode_fdinfo {
    struct xnu_proc_fileinfo pfi;
    struct xnu_vnode_info pvi;
};

struct xnu_vnode_fdinfowithpath {
    struct xnu_proc_fileinfo pfi;
    struct xnu_vnode_info_path pvip;
};

struct xnu_proc_vnodepathinfo {
    struct xnu_vnode_info_path pvi_cdir;
    struct xnu_vnode_info_path pvi_rdir;
};

struct xnu_proc_archinfo {
    cpu_type_t p_cputype;
    cpu_subtype_t p_cpusubtype;
};

struct xnu_proc_fdinfo {
    int32_t proc_fd;
    uint32_t proc_fdtype;
};

_Static_assert(sizeof(struct xnu_proc_bsdinfo) == 136);
_Static_assert(sizeof(struct xnu_proc_bsdshortinfo) == 64);
_Static_assert(sizeof(struct xnu_proc_taskinfo) == 96);
_Static_assert(sizeof(struct xnu_proc_taskallinfo) == 232);
_Static_assert(sizeof(struct xnu_proc_threadinfo) == 112);
_Static_assert(sizeof(struct xnu_vinfo_stat) == 136);
_Static_assert(sizeof(struct xnu_vnode_info) == 152);
_Static_assert(sizeof(struct xnu_vnode_info_path) == 1176);
_Static_assert(sizeof(struct xnu_proc_fileinfo) == 24);
_Static_assert(sizeof(struct xnu_vnode_fdinfo) == 176);
_Static_assert(sizeof(struct xnu_vnode_fdinfowithpath) == 1200);
_Static_assert(sizeof(struct xnu_proc_vnodepathinfo) == 2352);
_Static_assert(sizeof(struct rusage_info_v0) == 96);

extern int proc_pidinfo(int pid, int flavor, uint64_t argument, void *buffer, int size);

// MARK: - Helpers

static uint64_t ns_to_abs(uint64_t ns) {
    static mach_timebase_info_data_t timebase;
    if (timebase.denom == 0) {
        mach_timebase_info(&timebase);
    }
    return (uint64_t)((__uint128_t)ns * timebase.denom / timebase.numer);
}

static int32_t host_task_priority(void) {
    task_basic_info_data_t info;
    mach_msg_type_number_t count = TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_BASIC_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) {
        return 0;
    }
    policy_timeshare_base_data_t base;
    count = POLICY_TIMESHARE_BASE_COUNT;
    if (task_info(mach_task_self(), TASK_SCHED_TIMESHARE_INFO, (task_info_t)&base, &count) != KERN_SUCCESS) {
        return 0;
    }
    return base.base_priority;
}

static uint32_t bsd_flags(const darwin_procdesc *desc) {
    uint32_t flags = 0;
    if ((desc->flags & P_WEXIT) != 0) {
        flags |= XNU_PROC_FLAG_INEXIT;
    }
    if ((desc->flags & P_LP64) != 0) {
        flags |= XNU_PROC_FLAG_LP64;
    }
    if ((desc->flags & P_CONTROLT) != 0) {
        flags |= XNU_PROC_FLAG_CONTROLT;
    }
    if ((desc->flags & P_SUGID) != 0) {
        flags |= XNU_PROC_FLAG_PSUGID;
    }
    if ((desc->flags & P_EXEC) != 0) {
        flags |= XNU_PROC_FLAG_EXEC;
    }
    if (desc->session_leader) {
        flags |= XNU_PROC_FLAG_SLEADER;
    }
    if (desc->session_tty) {
        flags |= XNU_PROC_FLAG_CTTY;
    }
    return flags;
}

static void fill_bsdinfo(const darwin_procdesc *desc, struct xnu_proc_bsdinfo *info) {
    *info = (struct xnu_proc_bsdinfo){
        .pbi_flags = bsd_flags(desc),
        .pbi_status = (uint32_t)desc->status,
        .pbi_xstatus = (uint32_t)desc->xstatus,
        .pbi_pid = (uint32_t)desc->pid,
        .pbi_ppid = (uint32_t)desc->ppid,
        .pbi_uid = desc->uid,
        .pbi_gid = desc->groups[0],
        .pbi_ruid = desc->ruid,
        .pbi_rgid = desc->rgid,
        .pbi_svuid = desc->svuid,
        .pbi_svgid = desc->svgid,
        .pbi_nfiles = desc->nfiles,
        .pbi_pgid = (uint32_t)desc->pgid,
        .pbi_pjobc = desc->jobc,
        .e_tdev = (uint32_t)desc->tdev,
        .e_tpgid = (uint32_t)desc->tpgid,
        .pbi_start_tvsec = (uint64_t)desc->start.tv_sec,
        .pbi_start_tvusec = (uint64_t)desc->start.tv_usec,
    };
    memcpy(info->pbi_comm, desc->comm, MAXCOMLEN - 1);
    memcpy(info->pbi_name, desc->name, 2 * MAXCOMLEN - 1);
}

static void fill_shortinfo(const darwin_procdesc *desc, struct xnu_proc_bsdshortinfo *info) {
    *info = (struct xnu_proc_bsdshortinfo){
        .pbsi_pid = (uint32_t)desc->pid,
        .pbsi_ppid = (uint32_t)desc->ppid,
        .pbsi_pgid = (uint32_t)desc->pgid,
        .pbsi_status = (uint32_t)desc->status,
        .pbsi_flags = bsd_flags(desc),
        .pbsi_uid = desc->uid,
        .pbsi_gid = desc->groups[0],
        .pbsi_ruid = desc->ruid,
        .pbsi_rgid = desc->rgid,
        .pbsi_svuid = desc->svuid,
        .pbsi_svgid = desc->svgid,
    };
    memcpy(info->pbsi_comm, desc->comm, MAXCOMLEN - 1);
}

static void fill_taskinfo(const darwin_task_usage *usage, struct xnu_proc_taskinfo *info) {
    *info = (struct xnu_proc_taskinfo){
        .pti_virtual_size = usage->virtual_size,
        .pti_resident_size = usage->resident_size,
        .pti_total_user = ns_to_abs(usage->exited.user + usage->live.user),
        .pti_total_system = ns_to_abs(usage->exited.system + usage->live.system),
        .pti_threads_user = ns_to_abs(usage->live.user),
        .pti_threads_system = ns_to_abs(usage->live.system),
        .pti_policy = POLICY_TIMESHARE,
        .pti_threadnum = (int32_t)usage->thread_count,
        .pti_numrunning = (int32_t)usage->running,
        .pti_priority = host_task_priority(),
    };
}

static int vnode_type(mode_t mode) {
    switch (mode & S_IFMT) {
    case S_IFREG:
        return XNU_VREG;
    case S_IFDIR:
        return XNU_VDIR;
    case S_IFBLK:
        return XNU_VBLK;
    case S_IFCHR:
        return XNU_VCHR;
    case S_IFLNK:
        return XNU_VLNK;
    case S_IFSOCK:
        return XNU_VSOCK;
    case S_IFIFO:
        return XNU_VFIFO;
    default:
        return 0;
    }
}

static int fill_vnode_info(darwin_container *container, darwin_file *file, struct xnu_vnode_info *info) {
    struct stat status;
    if (darwin_file_stat(file, &status) != 0) {
        return errno;
    }
    *info = (struct xnu_vnode_info){
        .vi_stat =
            {
                .vst_dev = (uint32_t)status.st_dev,
                .vst_mode = status.st_mode,
                .vst_nlink = status.st_nlink,
                .vst_ino = status.st_ino,
                .vst_uid = status.st_uid,
                .vst_gid = status.st_gid,
                .vst_atime = status.st_atimespec.tv_sec,
                .vst_atimensec = status.st_atimespec.tv_nsec,
                .vst_mtime = status.st_mtimespec.tv_sec,
                .vst_mtimensec = status.st_mtimespec.tv_nsec,
                .vst_ctime = status.st_ctimespec.tv_sec,
                .vst_ctimensec = status.st_ctimespec.tv_nsec,
                .vst_birthtime = status.st_birthtimespec.tv_sec,
                .vst_birthtimensec = status.st_birthtimespec.tv_nsec,
                .vst_size = status.st_size,
                .vst_blocks = status.st_blocks,
                .vst_blksize = status.st_blksize,
                .vst_flags = status.st_flags,
                .vst_gen = status.st_gen,
                .vst_rdev = (uint32_t)status.st_rdev,
            },
        .vi_type = vnode_type(status.st_mode),
    };
    struct statfs fs;
    if (darwin_file_statfs(container, file, &fs) == 0) {
        info->vi_fsid = fs.f_fsid;
    }
    return 0;
}

static int fill_vnode_path(darwin_container *container, darwin_file *file, struct xnu_vnode_info_path *info) {
    int error = fill_vnode_info(container, file, &info->vip_vi);
    if (error != 0) {
        return error;
    }
    char guest[DARWIN_PATH_MAX];
    if (darwin_file_guest_path(file, guest)) {
        strlcpy(info->vip_path, guest, sizeof(info->vip_path));
    }
    return 0;
}

static void fill_root_path(darwin_container *container, struct xnu_vnode_info_path *info) {
    *info = (struct xnu_vnode_info_path){};
    darwin_node node;
    struct stat status;
    if (darwin_namespace_resolve(container, "/", true, &node) && darwin_node_stat(nullptr, &node, &status) == 0) {
        info->vip_vi.vi_stat = (struct xnu_vinfo_stat){
            .vst_dev = (uint32_t)status.st_dev,
            .vst_mode = status.st_mode,
            .vst_nlink = status.st_nlink,
            .vst_ino = status.st_ino,
            .vst_uid = status.st_uid,
            .vst_gid = status.st_gid,
            .vst_atime = status.st_atimespec.tv_sec,
            .vst_atimensec = status.st_atimespec.tv_nsec,
            .vst_mtime = status.st_mtimespec.tv_sec,
            .vst_mtimensec = status.st_mtimespec.tv_nsec,
            .vst_ctime = status.st_ctimespec.tv_sec,
            .vst_ctimensec = status.st_ctimespec.tv_nsec,
            .vst_birthtime = status.st_birthtimespec.tv_sec,
            .vst_birthtimensec = status.st_birthtimespec.tv_nsec,
            .vst_size = status.st_size,
            .vst_blocks = status.st_blocks,
            .vst_blksize = status.st_blksize,
            .vst_flags = status.st_flags,
            .vst_gen = status.st_gen,
            .vst_rdev = (uint32_t)status.st_rdev,
        };
        info->vip_vi.vi_type = XNU_VDIR;
    }
    strlcpy(info->vip_path, "/", sizeof(info->vip_path));
}

static uint32_t fd_type(darwin_file *file) {
    if (file->ops == &darwin_kqueue_ops) {
        return XNU_PROX_FDTYPE_KQUEUE;
    }
    if (file->fd >= 0 && file->mount == nullptr && file->path == nullptr) {
        struct stat status;
        if (fstat(file->fd, &status) == 0) {
            if (S_ISSOCK(status.st_mode)) {
                return XNU_PROX_FDTYPE_SOCKET;
            }
            if (S_ISFIFO(status.st_mode)) {
                return XNU_PROX_FDTYPE_PIPE;
            }
        }
    }
    return XNU_PROX_FDTYPE_VNODE;
}

// MARK: - proc_info calls

typedef struct {
    pid_t *pids;
    size_t count;
} pid_list;

static bool pid_selected(darwin_process *process, int type, uint32_t argument) {
    darwin_procdesc desc;
    switch (type) {
    case XNU_PROC_ALL_PIDS:
        return true;
    case XNU_PROC_PGRP_ONLY:
        return process->pgid == (pid_t)argument;
    case XNU_PROC_PPID_ONLY:
        return process->ppid == (pid_t)argument;
    case XNU_PROC_TTY_ONLY:
        darwin_procdesc_fill_locked(process, &desc);
        return (desc.flags & P_CONTROLT) != 0 && desc.tdev == (dev_t)argument;
    case XNU_PROC_UID_ONLY:
        return darwin_process_cred(process)->uid == (uid_t)argument;
    case XNU_PROC_RUID_ONLY:
        return darwin_process_cred(process)->ruid == (uid_t)argument;
    default:
        return false;
    }
}

static int list_pids(int type, uint32_t argument, void *buffer, int size, int *result) {
    darwin_container *container = darwin_process_current()->container;
    pthread_mutex_lock(&container->lock);
    size_t count = 0;
    for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
        if (process->state == DARWIN_PROCESS_RUNNING || process->state == DARWIN_PROCESS_ZOMBIE) {
            count++;
        }
    }
    if (buffer == nullptr) {
        pthread_mutex_unlock(&container->lock);
        *result = (int)((count + 20) * sizeof(int));
        return 0;
    }
    if ((size_t)size < sizeof(int)) {
        pthread_mutex_unlock(&container->lock);
        return ENOMEM;
    }
    size_t capacity = (size_t)size / sizeof(int);
    pid_t *pids = buffer;
    size_t filled = 0;
    for (int pass = 0; pass < 2 && filled < capacity; ++pass) {
        darwin_process_state state = pass == 0 ? DARWIN_PROCESS_RUNNING : DARWIN_PROCESS_ZOMBIE;
        for (darwin_process *process = container->processes; process != nullptr && filled < capacity;
             process = process->next) {
            if (process->state == state && pid_selected(process, type, argument)) {
                pids[filled++] = process->pid;
            }
        }
    }
    pthread_mutex_unlock(&container->lock);
    *result = (int)(filled * sizeof(int));
    return 0;
}

static int list_fds(darwin_process *process, void *buffer, int size, int *result) {
    if (buffer == nullptr) {
        *result = (int)((DARWIN_MAX_FDS + 20) * sizeof(struct xnu_proc_fdinfo));
        return 0;
    }
    size_t capacity = (size_t)size / sizeof(struct xnu_proc_fdinfo);
    struct xnu_proc_fdinfo *out = buffer;
    size_t filled = 0;
    pthread_mutex_lock(&process->fd_lock);
    for (int fd = 0; fd < DARWIN_MAX_FDS && filled < capacity && process->fds != nullptr; ++fd) {
        darwin_file *file = process->fds[fd];
        if (file != nullptr) {
            out[filled++] = (struct xnu_proc_fdinfo){.proc_fd = fd, .proc_fdtype = fd_type(file)};
        }
    }
    pthread_mutex_unlock(&process->fd_lock);
    *result = (int)(filled * sizeof(struct xnu_proc_fdinfo));
    return 0;
}

typedef struct {
    bool ids;
    uint64_t *out;
    size_t capacity;
    size_t count;
    uint64_t handle;
    bool found;
} thread_walk;

static bool walk_thread(void *context, thread_act_t thread) {
    thread_walk *walk = context;
    thread_identifier_info_data_t info;
    mach_msg_type_number_t count = THREAD_IDENTIFIER_INFO_COUNT;
    if (thread_info(thread, THREAD_IDENTIFIER_INFO, (thread_info_t)&info, &count) != KERN_SUCCESS) {
        return true;
    }
    if (walk->out == nullptr) {
        if ((walk->ids ? info.thread_id : info.thread_handle) == walk->handle) {
            walk->found = true;
            return false;
        }
        return true;
    }
    if (walk->count < walk->capacity) {
        walk->out[walk->count++] = walk->ids ? info.thread_id : info.thread_handle;
    }
    return walk->count < walk->capacity;
}

static int process_path(darwin_process *process, char *out, size_t size) {
    darwin_exec_args *args = darwin_exec_args_copy_locked(process);
    if (args == nullptr) {
        return ESRCH;
    }
    const char *path = args->strings;
    darwin_domain *domain = process->invocation == nullptr ? process->domain : nullptr;
    if (domain != nullptr && domain->main_image != nullptr && domain->main_image->path != nullptr) {
        path = domain->main_image->path;
    }
    int error = strlcpy(out, path, size) >= size ? ENOSPC : 0;
    free(args);
    return error;
}

static int pid_info(int pid, int flavor, uint64_t argument, void *buffer, int size, int *result) {
    size_t needed;
    switch (flavor) {
    case XNU_PROC_PIDLISTFDS:
    case XNU_PROC_PIDLISTTHREADS:
    case XNU_PROC_PIDLISTTHREADIDS:
        needed = flavor == XNU_PROC_PIDLISTFDS ? sizeof(struct xnu_proc_fdinfo) : sizeof(uint64_t);
        break;
    case XNU_PROC_PIDTASKALLINFO:
        needed = sizeof(struct xnu_proc_taskallinfo);
        break;
    case XNU_PROC_PIDTBSDINFO:
        needed = sizeof(struct xnu_proc_bsdinfo);
        break;
    case XNU_PROC_PIDTASKINFO:
        needed = sizeof(struct xnu_proc_taskinfo);
        break;
    case XNU_PROC_PIDTHREADINFO:
    case XNU_PROC_PIDTHREADID64INFO:
        needed = sizeof(struct xnu_proc_threadinfo);
        break;
    case XNU_PROC_PIDVNODEPATHINFO:
        needed = sizeof(struct xnu_proc_vnodepathinfo);
        break;
    case XNU_PROC_PIDPATHINFO:
        needed = MAXPATHLEN;
        if ((size_t)size > 4 * MAXPATHLEN) {
            return EOVERFLOW;
        }
        break;
    case XNU_PROC_PIDT_SHORTBSDINFO:
        needed = sizeof(struct xnu_proc_bsdshortinfo);
        break;
    case XNU_PROC_PIDARCHINFO:
        needed = sizeof(struct xnu_proc_archinfo);
        break;
    default:
        return EINVAL;
    }
    if (size < 0 || (size_t)size < needed) {
        bool listing = flavor == XNU_PROC_PIDLISTFDS || flavor == XNU_PROC_PIDLISTTHREADS ||
                       flavor == XNU_PROC_PIDLISTTHREADIDS;
        if (!listing || buffer != nullptr) {
            return ENOMEM;
        }
    }
    darwin_container *container = darwin_process_current()->container;
    pthread_mutex_lock(&container->lock);
    bool zombies = (flavor == XNU_PROC_PIDTBSDINFO || flavor == XNU_PROC_PIDT_SHORTBSDINFO) && argument != 0;
    darwin_process *process = darwin_procinfo_find_locked(container, pid, zombies);
    int error = 0;
    if (process == nullptr) {
        error = ESRCH;
    } else if (flavor != XNU_PROC_PIDT_SHORTBSDINFO && flavor != XNU_PROC_PIDPATHINFO &&
               !darwin_procinfo_permitted(process)) {
        error = EPERM;
    }
    if (error != 0) {
        pthread_mutex_unlock(&container->lock);
        return error;
    }
    darwin_procdesc desc;
    darwin_task_usage usage;
    switch (flavor) {
    case XNU_PROC_PIDLISTFDS:
        error = list_fds(process, buffer, size, result);
        break;
    case XNU_PROC_PIDTBSDINFO:
        darwin_procdesc_fill_locked(process, &desc);
        fill_bsdinfo(&desc, buffer);
        *result = (int)needed;
        break;
    case XNU_PROC_PIDT_SHORTBSDINFO:
        darwin_procdesc_fill_locked(process, &desc);
        fill_shortinfo(&desc, buffer);
        *result = (int)needed;
        break;
    case XNU_PROC_PIDTASKINFO:
        darwin_task_usage_locked(process, &usage);
        fill_taskinfo(&usage, buffer);
        *result = (int)needed;
        break;
    case XNU_PROC_PIDTASKALLINFO: {
        struct xnu_proc_taskallinfo *all = buffer;
        darwin_procdesc_fill_locked(process, &desc);
        fill_bsdinfo(&desc, &all->pbsd);
        darwin_task_usage_locked(process, &usage);
        fill_taskinfo(&usage, &all->ptinfo);
        *result = (int)needed;
        break;
    }
    case XNU_PROC_PIDLISTTHREADS:
    case XNU_PROC_PIDLISTTHREADIDS: {
        darwin_task_usage_locked(process, &usage);
        if (buffer == nullptr) {
            *result = (int)((usage.thread_count + 10) * sizeof(uint64_t));
            break;
        }
        thread_walk walk = {
            .ids = flavor == XNU_PROC_PIDLISTTHREADIDS,
            .out = buffer,
            .capacity = (size_t)size / sizeof(uint64_t),
        };
        darwin_task_threads_locked(process, walk_thread, &walk);
        *result = (int)(walk.count * sizeof(uint64_t));
        break;
    }
    case XNU_PROC_PIDTHREADINFO:
    case XNU_PROC_PIDTHREADID64INFO: {
        thread_walk walk = {.ids = flavor == XNU_PROC_PIDTHREADID64INFO, .handle = argument};
        darwin_task_threads_locked(process, walk_thread, &walk);
        if (!walk.found) {
            error = ESRCH;
            break;
        }
        pthread_mutex_unlock(&container->lock);
        int copied = proc_pidinfo(getpid(), flavor, argument, buffer, size);
        if (copied <= 0) {
            return errno;
        }
        *result = copied;
        return 0;
    }
    case XNU_PROC_PIDVNODEPATHINFO: {
        struct xnu_proc_vnodepathinfo *info = buffer;
        *info = (struct xnu_proc_vnodepathinfo){};
        pthread_mutex_lock(&process->fd_lock);
        darwin_file *cwd = process->cwd == nullptr ? nullptr : darwin_file_retain(process->cwd);
        pthread_mutex_unlock(&process->fd_lock);
        pthread_mutex_unlock(&container->lock);
        if (cwd == nullptr) {
            fill_root_path(container, &info->pvi_cdir);
        } else {
            error = fill_vnode_path(container, cwd, &info->pvi_cdir);
            darwin_file_release(cwd);
        }
        *result = (int)needed;
        return error;
    }
    case XNU_PROC_PIDPATHINFO: {
        char *out = buffer;
        memset(out, 0, (size_t)size);
        error = process_path(process, out, (size_t)size);
        *result = 0;
        break;
    }
    case XNU_PROC_PIDARCHINFO: {
        darwin_exec_args *args = darwin_exec_args_copy_locked(process);
        if (args == nullptr) {
            error = ESRCH;
            break;
        }
        *(struct xnu_proc_archinfo *)buffer =
            (struct xnu_proc_archinfo){.p_cputype = args->cputype, .p_cpusubtype = args->cpusubtype};
        free(args);
        *result = (int)needed;
        break;
    }
    default:
        break;
    }
    pthread_mutex_unlock(&container->lock);
    return error;
}

static int pid_fd_info(int pid, int flavor, int fd, void *buffer, int size, int *result) {
    size_t needed;
    switch (flavor) {
    case XNU_PROC_PIDFDVNODEINFO:
        needed = sizeof(struct xnu_vnode_fdinfo);
        break;
    case XNU_PROC_PIDFDVNODEPATHINFO:
        needed = sizeof(struct xnu_vnode_fdinfowithpath);
        break;
    default:
        return EINVAL;
    }
    if (buffer == nullptr || size < 0 || (size_t)size < needed) {
        return ENOMEM;
    }
    darwin_container *container = darwin_process_current()->container;
    pthread_mutex_lock(&container->lock);
    darwin_process *process = darwin_procinfo_find_locked(container, pid, false);
    if (process == nullptr) {
        pthread_mutex_unlock(&container->lock);
        return ESRCH;
    }
    if (!darwin_procinfo_permitted(process)) {
        pthread_mutex_unlock(&container->lock);
        return EPERM;
    }
    darwin_file *file = nullptr;
    int descriptor_flags = 0;
    if (fd >= 0 && fd < DARWIN_MAX_FDS) {
        pthread_mutex_lock(&process->fd_lock);
        if (process->fds != nullptr && process->fds[fd] != nullptr) {
            file = darwin_file_retain(process->fds[fd]);
            descriptor_flags = process->fd_flags[fd];
        }
        pthread_mutex_unlock(&process->fd_lock);
    }
    pthread_mutex_unlock(&container->lock);
    if (file == nullptr) {
        return EBADF;
    }
    if (fd_type(file) != XNU_PROX_FDTYPE_VNODE) {
        darwin_file_release(file);
        return EBADF;
    }
    struct xnu_proc_fileinfo info = {
        .fi_openflags = (uint32_t)(file->flags + 1),
        .fi_type = XNU_PROX_FDTYPE_VNODE,
    };
    if (atomic_load(&file->refs) > 2) {
        info.fi_status |= XNU_PROC_FP_SHARED;
    }
    if ((descriptor_flags & FD_CLOEXEC) != 0) {
        info.fi_status |= XNU_PROC_FP_CLEXEC;
    }
    if (file->fd >= 0) {
        off_t offset = lseek(file->fd, 0, SEEK_CUR);
        info.fi_offset = offset < 0 ? 0 : offset;
    } else if (file->ops->seek != nullptr) {
        off_t offset = file->ops->seek(file, 0, SEEK_CUR);
        info.fi_offset = offset < 0 ? 0 : offset;
    }
    int error;
    if (flavor == XNU_PROC_PIDFDVNODEINFO) {
        struct xnu_vnode_fdinfo *out = buffer;
        *out = (struct xnu_vnode_fdinfo){.pfi = info};
        error = fill_vnode_info(container, file, &out->pvi);
    } else {
        struct xnu_vnode_fdinfowithpath *out = buffer;
        *out = (struct xnu_vnode_fdinfowithpath){.pfi = info};
        error = fill_vnode_path(container, file, &out->pvip);
    }
    darwin_file_release(file);
    *result = (int)needed;
    return error;
}

static int pid_rusage(int pid, int flavor, void *buffer) {
    if (flavor > RUSAGE_INFO_CURRENT) {
        return EINVAL;
    }
    darwin_container *container = darwin_process_current()->container;
    pthread_mutex_lock(&container->lock);
    darwin_process *process = darwin_procinfo_find_locked(container, pid, false);
    int error = 0;
    if (process == nullptr) {
        error = ESRCH;
    } else if (!darwin_procinfo_permitted(process)) {
        error = EPERM;
    } else if (flavor != RUSAGE_INFO_V0) {
        error = EINVAL;
    }
    if (error != 0) {
        pthread_mutex_unlock(&container->lock);
        return error;
    }
    struct rusage_info_v0 info = {};
    darwin_task_usage usage;
    darwin_task_usage_locked(process, &usage);
    darwin_domain *domain = process->invocation == nullptr ? process->domain : nullptr;
    if (domain != nullptr && domain->main_image != nullptr) {
        const struct mach_header_64 *header = domain->main_image->header;
        const struct load_command *command = (const struct load_command *)(header + 1);
        for (uint32_t index = 0; index < header->ncmds; ++index) {
            if (command->cmd == LC_UUID) {
                memcpy(info.ri_uuid, ((const struct uuid_command *)command)->uuid, sizeof(info.ri_uuid));
                break;
            }
            command = (const struct load_command *)((const uint8_t *)command + command->cmdsize);
        }
    }
    struct timeval start = process->start_time;
    pthread_mutex_unlock(&container->lock);
    info.ri_user_time = ns_to_abs(usage.exited.user + usage.live.user);
    info.ri_system_time = ns_to_abs(usage.exited.system + usage.live.system);
    info.ri_resident_size = usage.resident_size;
    struct timeval now;
    gettimeofday(&now, nullptr);
    uint64_t age = (uint64_t)(now.tv_sec - start.tv_sec) * 1000000000 + (uint64_t)(now.tv_usec - start.tv_usec) * 1000;
    uint64_t current = mach_absolute_time();
    uint64_t age_abs = ns_to_abs(age);
    info.ri_proc_start_abstime = age_abs < current ? current - age_abs : 0;
    memcpy(buffer, &info, sizeof(info));
    return 0;
}

static int proc_info_call(int call, int pid, int flavor, uint64_t argument, void *buffer, int size, int *result) {
    *result = 0;
    switch (call) {
    case XNU_PROC_INFO_CALL_LISTPIDS:
        return list_pids(pid, (uint32_t)flavor, buffer, size, result);
    case XNU_PROC_INFO_CALL_PIDINFO:
        return pid_info(pid, flavor, argument, buffer, size, result);
    case XNU_PROC_INFO_CALL_PIDFDINFO:
        return pid_fd_info(pid, flavor, (int)argument, buffer, size, result);
    case XNU_PROC_INFO_CALL_PIDRUSAGE:
        return pid_rusage(pid, flavor, buffer);
    default:
        return EINVAL;
    }
}

// MARK: - Exports

int shim___proc_info(int call, int pid, int flavor, uint64_t argument, void *buffer, int size) {
    int result;
    int error = proc_info_call(call, pid, flavor, argument, buffer, size, &result);
    if (error != 0) {
        errno = error;
        return -1;
    }
    return result;
}
DARWIN_SHIM(__proc_info)

int shim_proc_listpids(uint32_t type, uint32_t argument, void *buffer, int size) {
    int result = shim___proc_info(XNU_PROC_INFO_CALL_LISTPIDS, (int)type, (int)argument, 0, buffer, size);
    return result == -1 ? 0 : result;
}
DARWIN_SHIM(proc_listpids)

int shim_proc_listallpids(void *buffer, int size) {
    return shim_proc_listpids(XNU_PROC_ALL_PIDS, 0, buffer, size) / (int)sizeof(int);
}
DARWIN_SHIM(proc_listallpids)

int shim_proc_listpgrppids(pid_t pgid, void *buffer, int size) {
    return shim_proc_listpids(XNU_PROC_PGRP_ONLY, (uint32_t)pgid, buffer, size) / (int)sizeof(int);
}
DARWIN_SHIM(proc_listpgrppids)

int shim_proc_listchildpids(pid_t ppid, void *buffer, int size) {
    return shim_proc_listpids(XNU_PROC_PPID_ONLY, (uint32_t)ppid, buffer, size) / (int)sizeof(int);
}
DARWIN_SHIM(proc_listchildpids)

int shim_proc_pidinfo(int pid, int flavor, uint64_t argument, void *buffer, int size) {
    int result = shim___proc_info(XNU_PROC_INFO_CALL_PIDINFO, pid, flavor, argument, buffer, size);
    return result == -1 ? 0 : result;
}
DARWIN_SHIM(proc_pidinfo)

int shim_proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int size) {
    int result = shim___proc_info(XNU_PROC_INFO_CALL_PIDFDINFO, pid, flavor, (uint64_t)fd, buffer, size);
    return result == -1 ? 0 : result;
}
DARWIN_SHIM(proc_pidfdinfo)

int shim_proc_pid_rusage(int pid, int flavor, void **buffer) {
    return shim___proc_info(XNU_PROC_INFO_CALL_PIDRUSAGE, pid, flavor, 0, buffer, 0);
}
DARWIN_SHIM(proc_pid_rusage)

int shim_proc_name(int pid, void *buffer, uint32_t size) {
    struct xnu_proc_bsdinfo info;
    if (size < sizeof(info.pbi_name)) {
        errno = ENOMEM;
        return 0;
    }
    if (shim_proc_pidinfo(pid, XNU_PROC_PIDTBSDINFO, 0, &info, sizeof(info)) == 0) {
        return 0;
    }
    if (info.pbi_name[0] != '\0') {
        memcpy(buffer, info.pbi_name, sizeof(info.pbi_name));
    } else {
        memcpy(buffer, info.pbi_comm, sizeof(info.pbi_comm));
    }
    return (int)strlen(buffer);
}
DARWIN_SHIM(proc_name)

int shim_proc_pidpath(int pid, void *buffer, uint32_t size) {
    if (size < MAXPATHLEN) {
        errno = ENOMEM;
        return 0;
    }
    if (size > 4 * MAXPATHLEN) {
        errno = EOVERFLOW;
        return 0;
    }
    if (shim___proc_info(XNU_PROC_INFO_CALL_PIDINFO, pid, XNU_PROC_PIDPATHINFO, 0, buffer, (int)size) == -1) {
        return 0;
    }
    return (int)strlen(buffer);
}
DARWIN_SHIM(proc_pidpath)

int shim_proc_regionfilename(int pid, uint64_t address, void *buffer, uint32_t size) {
    struct {
        uint64_t address;
        uint64_t length;
        char path[MAXPATHLEN];
    } region;
    if (size < MAXPATHLEN) {
        errno = ENOMEM;
        return 0;
    }
    if (shim_proc_pidinfo(pid, XNU_PROC_PIDREGIONPATH, address, &region, sizeof(region)) == 0) {
        return 0;
    }
    return (int)strlcpy(buffer, region.path, size);
}
DARWIN_SHIM(proc_regionfilename)
