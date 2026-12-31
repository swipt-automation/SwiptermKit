#include "runner/process/procinfo.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/resolve.h"
#include "runner/filesystem/vfd.h"
#include "runner/process/credentials.h"
#include "runner/runtime.h"
#include "runner/services/xpc_connection.h"
#include "runner/shim.h"
#include "shared/fs_client.h"
#include "shared/ports.h"
#include "shared/proc_info.h"
#ifdef DARWIN_WORKER
#include "worker/program.h"
#endif

#include <stdlib.h>
#include <string.h>
#include <mach/mach_types.h>
#include <netinet/in.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern int __proc_info(int call, int pid, int flavor, uint64_t argument, void *buffer, int size);

// iOS exports the proc_info entry points without the macOS libproc headers.
enum {
    XNU_PROC_INFO_CALL_LISTPIDS = 1,
    XNU_PROC_INFO_CALL_PIDINFO = 2,
    XNU_PROC_INFO_CALL_PIDFDINFO = 3,
    XNU_PROC_INFO_CALL_SETCONTROL = 5,
    XNU_PROC_INFO_CALL_PIDFILEPORTINFO = 6,
    XNU_PROC_INFO_CALL_TERMINATE = 7,
    XNU_PROC_INFO_CALL_DIRTYCONTROL = 8,
    XNU_PROC_INFO_CALL_PIDRUSAGE = 9,
    XNU_PROC_INFO_CALL_PIDORIGINATORINFO = 10,
    XNU_PROC_INFO_CALL_CANUSEFGHW = 12,
    XNU_PROC_INFO_CALL_PIDDYNKQUEUEINFO = 13,
    XNU_PROC_INFO_CALL_UDATA_INFO = 14,
    XNU_PROC_INFO_CALL_SET_DYLD_IMAGES = 15,
    XNU_PROC_INFO_CALL_TERMINATE_RSR = 16,

    XNU_PROC_ALL_PIDS = 1,
    XNU_PROC_PGRP_ONLY = 2,
    XNU_PROC_TTY_ONLY = 3,
    XNU_PROC_UID_ONLY = 4,
    XNU_PROC_RUID_ONLY = 5,
    XNU_PROC_PPID_ONLY = 6,

    XNU_PROC_FLAG_CONTROLT = 0x80,
    XNU_PROC_FLAG_PSUGID = 0x2000,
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

_Static_assert(sizeof(struct xnu_proc_bsdinfo) == 136);
_Static_assert(sizeof(struct xnu_proc_bsdshortinfo) == 64);

// Fetches what the kernel or, for a virtual process, the broker knows.
static int process_info(const darwin_slot *slot, pid_t pid, int flavor, uint64_t argument, void *buffer, int size) {
    pid_t host_pid = darwin_host_pid(slot, pid);
#ifdef DARWIN_WORKER
    int saved = errno;
    int bytes = host_pid == (getpid)()
                    ? __proc_info(XNU_PROC_INFO_CALL_PIDINFO, host_pid, flavor, argument, buffer, size)
                    : shim_fail(EPERM);
    bool brief = flavor == XNU_PROC_PIDT_SHORTBSDINFO;
    int needed = brief ? (int)sizeof(struct xnu_proc_bsdshortinfo) : (int)sizeof(struct xnu_proc_bsdinfo);
    if ((!brief && flavor != XNU_PROC_PIDTBSDINFO && flavor != XNU_PROC_PIDTASKALLINFO) || !buffer || size < needed) {
        return bytes;
    }
    darwin_process_info process;
    if (!darwin_describe_process(pid, &process) || (bytes <= 0 && flavor == XNU_PROC_PIDTASKALLINFO)) {
        return bytes;
    }
    if (bytes <= 0) {
        // The sandbox hides other processes.
        errno = saved;
        memset(buffer, 0, (size_t)needed);
        bytes = needed;
    }
    uint32_t status = process.zombie ? SZOMB : process.stopped ? SSTOP : SRUN;
    if (brief) {
        struct xnu_proc_bsdshortinfo *info = buffer;
        info->pbsi_pid = (uint32_t)pid;
        info->pbsi_ppid = (uint32_t)process.parent;
        info->pbsi_pgid = (uint32_t)process.group;
        info->pbsi_status = status;
        return bytes;
    }
    struct xnu_proc_bsdinfo *info = buffer;
    info->pbi_pid = (uint32_t)pid;
    info->pbi_ppid = (uint32_t)process.parent;
    info->pbi_pgid = (uint32_t)process.group;
    info->pbi_status = status;
    info->pbi_flags = (info->pbi_flags & ~XNU_PROC_FLAG_CONTROLT) | (process.pty ? XNU_PROC_FLAG_CONTROLT : 0);
    info->e_tdev = process.pty ? (uint32_t)makedev(16, process.pty) : (uint32_t)NODEV;
    info->e_tpgid = (uint32_t)process.foreground;
    info->pbi_nice = slot->priority;
    return bytes;
#else
    return __proc_info(XNU_PROC_INFO_CALL_PIDINFO, host_pid, flavor, argument, buffer, size);
#endif
}

static bool pid_selected(const darwin_slot *slot, pid_t pid, int type, int argument) {
    switch (type) {
    case XNU_PROC_ALL_PIDS:
        return true;
    case XNU_PROC_PGRP_ONLY:
        return getpgid(pid) == argument;
    case XNU_PROC_TTY_ONLY: {
        struct xnu_proc_bsdinfo info;
        return process_info(slot, pid, XNU_PROC_PIDTBSDINFO, 1, &info, sizeof(info)) == sizeof(info) &&
               (info.pbi_flags & XNU_PROC_FLAG_CONTROLT) && info.e_tdev == (uint32_t)argument;
    }
    case XNU_PROC_UID_ONLY:
    case XNU_PROC_RUID_ONLY: {
        darwin_cred cred;
        return darwin_slot_cred(slot, pid, &cred) &&
               (type == XNU_PROC_UID_ONLY ? cred.uid : cred.ruid) == (uid_t)argument;
    }
    case XNU_PROC_PPID_ONLY: {
        struct xnu_proc_bsdshortinfo info;
        return process_info(slot, pid, XNU_PROC_PIDT_SHORTBSDINFO, 1, &info, sizeof(info)) == sizeof(info) &&
               darwin_visible_parent((pid_t)info.pbsi_ppid) == argument;
    }
    default:
        return false;
    }
}

static int list_pids(int type, int argument, pid_t *out, int size) {
    const darwin_slot *slot = nullptr;
    pid_t pid;
    int count = 0;
    while ((!out || count < size / (int)sizeof(pid_t)) && darwin_member_next(darwin_runtime.registry, &slot, &pid)) {
        if (pid_selected(slot, pid, type, argument)) {
            if (out) {
                out[count] = pid;
            }
            ++count;
        }
    }
    return (count + (out ? 0 : 20)) * (int)sizeof(pid_t);
}

static bool fd_listed(pid_t pid, int fd) {
    return pid == (getpid)() ? darwin_fd_visible(fd) : darwin_fd_public(fd);
}

static int fd_info_compare(const void *a, const void *b) {
    int left = ((const darwin_fd_info *)a)->fd;
    int right = ((const darwin_fd_info *)b)->fd;
    return (left > right) - (left < right);
}

int darwin_member_fds(pid_t pid, darwin_fd_info **out) {
    *out = nullptr;
#ifdef DARWIN_WORKER
    if (pid != (getpid)()) {
        return shim_fail(EPERM);
    }
#endif
    int capacity = 64 * (int)sizeof(**out);
    int bytes;
    for (;;) {
        *out = reallocf(*out, (size_t)capacity);
        if (!*out) {
            return -1;
        }
        bytes = __proc_info(XNU_PROC_INFO_CALL_PIDINFO, pid, XNU_PROC_PIDLISTFDS, 0, *out, capacity);
        if (bytes < 0) {
            free(*out);
            *out = nullptr;
            return -1;
        }
        if (bytes < capacity) {
            break;
        }
        capacity *= 2;
    }
    int saved = errno;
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
            *out = reallocf(files, (size_t)(visible + virtual_count) * sizeof(*files));
        } else if (virtual_count < 0) {
            free(files);
            *out = nullptr;
        }
        files = *out;
        if (!files) {
            free(virtual_fds);
            return -1;
        }
        for (int i = 0; i < virtual_count; ++i) {
            files[visible++] = (darwin_fd_info){.fd = virtual_fds[i], .type = XNU_PROX_FDTYPE_VNODE};
        }
        if (virtual_count > 0) {
            qsort(files, (size_t)visible, sizeof(*files), fd_info_compare);
        }
        free(virtual_fds);
    }
    errno = saved;
    return visible;
}

int darwin_fd_list(darwin_fd_info **out) {
    return darwin_member_fds((getpid)(), out);
}

static int list_fds(pid_t pid, void *buffer, int size) {
    darwin_fd_info *files;
    int count = darwin_member_fds(darwin_host_pid(darwin_member(darwin_runtime.registry, pid), pid), &files);
    if (count < 0) {
        return -1;
    }
    if (buffer) {
        count = MIN(count, size / (int)sizeof(*files));
        memcpy(buffer, files, count * sizeof(*files));
    } else {
        count += 20;
    }
    free(files);
    return count * (int)sizeof(*files);
}

static void guest_path(char *path) {
    char guest[DARWIN_PATH_MAX];
    if (*path && darwin_path_to_guest(path, guest)) {
        memset(path, 0, MAXPATHLEN);
        strlcpy(path, guest, MAXPATHLEN);
    }
}

static int bsd_info(pid_t pid, int flavor, void *buffer, const darwin_slot *slot) {
    darwin_cred cred;
    darwin_program program;
    if (!darwin_slot_cred(slot, pid, &cred) || darwin_proc_program(slot, pid, &program) != 0) {
        return shim_fail(ESRCH);
    }
    const char *name = darwin_proc_name(program.path);
    if (flavor == XNU_PROC_PIDT_SHORTBSDINFO) {
        struct xnu_proc_bsdshortinfo *info = buffer;
        info->pbsi_ppid = (uint32_t)darwin_visible_parent((pid_t)info->pbsi_ppid);
        info->pbsi_uid = cred.uid;
        info->pbsi_gid = cred.groups[0];
        info->pbsi_ruid = cred.ruid;
        info->pbsi_rgid = cred.rgid;
        info->pbsi_svuid = cred.svuid;
        info->pbsi_svgid = cred.svgid;
        info->pbsi_flags = (info->pbsi_flags & ~XNU_PROC_FLAG_PSUGID) | (cred.sugid ? XNU_PROC_FLAG_PSUGID : 0);
        memset(info->pbsi_comm, 0, sizeof(info->pbsi_comm));
        strlcpy(info->pbsi_comm, name, sizeof(info->pbsi_comm));
    } else {
        struct xnu_proc_bsdinfo *info = buffer;
        info->pbi_ppid = (uint32_t)darwin_visible_parent((pid_t)info->pbi_ppid);
        info->pbi_uid = cred.uid;
        info->pbi_gid = cred.groups[0];
        info->pbi_ruid = cred.ruid;
        info->pbi_rgid = cred.rgid;
        info->pbi_svuid = cred.svuid;
        info->pbi_svgid = cred.svgid;
        info->pbi_flags = (info->pbi_flags & ~XNU_PROC_FLAG_PSUGID) | (cred.sugid ? XNU_PROC_FLAG_PSUGID : 0);
        memset(info->pbi_comm, 0, sizeof(info->pbi_comm));
        memset(info->pbi_name, 0, sizeof(info->pbi_name));
        strlcpy(info->pbi_comm, name, sizeof(info->pbi_comm));
        strlcpy(info->pbi_name, name, sizeof(info->pbi_name));
        darwin_fd_info *files;
#ifdef DARWIN_WORKER
        int saved = errno;
#endif
        int count = darwin_member_fds(darwin_host_pid(slot, pid), &files);
#ifdef DARWIN_WORKER
        if (count < 0) {
            errno = saved;
        }
#else
        if (count < 0) {
            darwin_program_free(&program);
            return -1;
        }
#endif
        info->pbi_nfiles = count > 0 ? (uint32_t)files[count - 1].fd + 1 : 0;
        free(files);
    }
    darwin_program_free(&program);
    return 0;
}

static bool call_targets_pid(int call, int pid) {
    switch (call) {
    case XNU_PROC_INFO_CALL_PIDINFO:
    case XNU_PROC_INFO_CALL_PIDFDINFO:
    case XNU_PROC_INFO_CALL_SETCONTROL:
    case XNU_PROC_INFO_CALL_PIDFILEPORTINFO:
    case XNU_PROC_INFO_CALL_TERMINATE:
    case XNU_PROC_INFO_CALL_DIRTYCONTROL:
    case XNU_PROC_INFO_CALL_PIDRUSAGE:
    case XNU_PROC_INFO_CALL_CANUSEFGHW:
    case XNU_PROC_INFO_CALL_PIDDYNKQUEUEINFO:
    case XNU_PROC_INFO_CALL_UDATA_INFO:
    case XNU_PROC_INFO_CALL_SET_DYLD_IMAGES:
    case XNU_PROC_INFO_CALL_TERMINATE_RSR:
        return true;
    case XNU_PROC_INFO_CALL_PIDORIGINATORINFO:
        return pid != 0;
    default:
        return false;
    }
}

int shim___proc_info(int call, int pid, int flavor, uint64_t argument, void *buffer, int size) {
    if (call == XNU_PROC_INFO_CALL_LISTPIDS) {
        return list_pids(pid, flavor, buffer, size);
    }
    const darwin_slot *slot = nullptr;
    if (call_targets_pid(call, pid)) {
        slot = darwin_member(darwin_runtime.registry, pid);
        if (!slot) {
            return shim_fail(ESRCH);
        }
    }
    if (call == XNU_PROC_INFO_CALL_PIDFDINFO && !fd_listed(darwin_host_pid(slot, pid), (int)argument)) {
        return shim_fail(EBADF);
    }
    if (call == XNU_PROC_INFO_CALL_PIDFDINFO && darwin_host_pid(slot, pid) == (getpid)() &&
        darwin_vfd_is_virtual((int)argument)) {
        int fd = (int)argument;
        darwin_vfd_file file;
        if (!darwin_vfd_get_file(fd, &file)) {
            return shim_fail(EBADF);
        }
        if (flavor == XNU_PROC_PIDFDVNODEINFO || flavor == XNU_PROC_PIDFDVNODEPATHINFO) {
            int needed = flavor == XNU_PROC_PIDFDVNODEINFO ? (int)sizeof(darwin_vnode_fd_info)
                                                           : (int)sizeof(darwin_vnode_fd_info) + MAXPATHLEN;
            if (!buffer) {
                return needed;
            }
            if (size < needed) {
                return shim_fail(ENOMEM);
            }
            struct stat st = {};
            if (darwin_vfd_fstat(fd, &st) != 0) {
                return -1;
            }
            memset(buffer, 0, (size_t)needed);
            darwin_vnode_fd_info *vi = buffer;
            vi->file.fi_openflags = (uint32_t)darwin_vfd_get_status_flags(fd);
            vi->file.fi_offset = darwin_vfd_lseek(fd, 0, SEEK_CUR);
            vi->file.fi_type = XNU_PROX_FDTYPE_VNODE;
            vi->vnode.stat.vst_dev = (uint32_t)st.st_dev;
            vi->vnode.stat.vst_mode = st.st_mode;
            vi->vnode.stat.vst_nlink = st.st_nlink;
            vi->vnode.stat.vst_ino = st.st_ino;
            vi->vnode.stat.vst_uid = st.st_uid;
            vi->vnode.stat.vst_gid = st.st_gid;
            vi->vnode.stat.vst_size = st.st_size;
            vi->vnode.stat.vst_blocks = st.st_blocks;
            vi->vnode.stat.vst_blksize = st.st_blksize;
            vi->vnode.stat.vst_flags = st.st_flags;
            vi->vnode.fsid[0] = (int32_t)st.st_dev;
            if (flavor == XNU_PROC_PIDFDVNODEPATHINFO) {
                char guest[DARWIN_PATH_MAX];
                if (darwin_vfd_get_path(&file, guest) == 0) {
                    strlcpy((char *)buffer + sizeof(darwin_vnode_fd_info), guest, MAXPATHLEN);
                }
            }
            return needed;
        }
        return shim_fail(ENOTSUP);
    }
    if (call == XNU_PROC_INFO_CALL_PIDINFO && flavor == XNU_PROC_PIDLISTFDS) {
        if (buffer && size < (int)sizeof(darwin_fd_info)) {
            return shim_fail(ENOMEM);
        }
        return list_fds(pid, buffer, size);
    }
#ifdef DARWIN_WORKER
    int saved = errno;
#endif
    int bytes;
    if (call == XNU_PROC_INFO_CALL_PIDINFO) {
        bytes = process_info(slot, pid, flavor, argument, buffer, size);
    } else {
        pid_t target = slot ? darwin_host_pid(slot, pid) : pid;
#ifdef DARWIN_WORKER
        bytes =
            slot && target != (getpid)() ? shim_fail(EPERM) : __proc_info(call, target, flavor, argument, buffer, size);
#else
        bytes = __proc_info(call, target, flavor, argument, buffer, size);
#endif
    }
#ifdef DARWIN_WORKER
    if (bytes < 0 && buffer && call == XNU_PROC_INFO_CALL_PIDINFO && flavor == XNU_PROC_PIDPATHINFO) {
        errno = saved;
        bytes = size;
    }
#endif
    if (bytes < 0 || !buffer) {
        return bytes;
    }
    if (call != XNU_PROC_INFO_CALL_PIDINFO) {
        if ((call == XNU_PROC_INFO_CALL_PIDFDINFO || call == XNU_PROC_INFO_CALL_PIDFILEPORTINFO) &&
            flavor == XNU_PROC_PIDFDVNODEPATHINFO && bytes >= MAXPATHLEN) {
            guest_path((char *)buffer + bytes - MAXPATHLEN);
        }
        if (call == XNU_PROC_INFO_CALL_PIDFDINFO && flavor == XNU_PROC_PIDFDSOCKETINFO &&
            bytes >= (int)sizeof(struct xnu_socket_fdinfo)) {
            struct xnu_socket_fdinfo *info = buffer;
            if (info->soi_family == AF_INET || info->soi_family == AF_INET6) {
                bool self = darwin_host_pid(slot, pid) == (getpid)();
                bool external = self && (darwin_udp_flags((int)argument) & DARWIN_UDP_NATIVE);
                if (self && !external && info->insi_fport != 0) {
                    struct sockaddr_storage remote = {};
                    socklen_t remote_len = sizeof(remote);
                    external = getpeername((int)argument, (struct sockaddr *)&remote, &remote_len) == 0 &&
                               !darwin_port_is_local((struct sockaddr *)&remote);
                }
                if (!external) {
                    uint8_t proto = info->soi_kind == XNU_SOCKINFO_TCP  ? DARWIN_PORT_TCP
                                    : info->soi_kind == XNU_SOCKINFO_IN ? DARWIN_PORT_UDP
                                                                        : 0;
                    info->insi_lport =
                        htons(darwin_port_guest(&darwin_runtime, ntohs((uint16_t)info->insi_lport), proto));
                }
            }
        }
        return bytes;
    }
    switch (flavor) {
    case XNU_PROC_PIDTASKALLINFO:
    case XNU_PROC_PIDTBSDINFO:
    case XNU_PROC_PIDT_SHORTBSDINFO:
        if (bytes && bsd_info(pid, flavor, buffer, slot) != 0) {
            return -1;
        }
        break;
    case XNU_PROC_PIDPATHINFO: {
        darwin_program program;
        int error = darwin_proc_program(slot, pid, &program);
        memset(buffer, 0, (size_t)size);
        if (error) {
            return shim_fail(error);
        }
        size_t length = strlcpy(buffer, program.path, (size_t)size);
        darwin_program_free(&program);
        if (length >= (size_t)size) {
            return shim_fail(ENOSPC);
        }
        break;
    }
    case XNU_PROC_PIDVNODEPATHINFO:
        if (bytes >= 2 * MAXPATHLEN) {
            char *cwd_slot = (char *)buffer + bytes / 2 - MAXPATHLEN;
            char cwd_guest[DARWIN_PATH_MAX];
            if (darwin_host_pid(slot, pid) == (getpid)() && darwin_vfd_getcwd(cwd_guest, sizeof(cwd_guest)) == 0) {
                memset(cwd_slot, 0, MAXPATHLEN);
                strlcpy(cwd_slot, cwd_guest, MAXPATHLEN);
            } else {
                guest_path(cwd_slot);
            }
            guest_path((char *)buffer + bytes - MAXPATHLEN);
        }
        break;
    case XNU_PROC_PIDREGIONPATH:
    case XNU_PROC_PIDREGIONPATHINFO:
    case XNU_PROC_PIDTHREADPATHINFO:
        if (bytes >= MAXPATHLEN) {
            guest_path((char *)buffer + bytes - MAXPATHLEN);
        }
        break;
    }
    return bytes;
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

int shim_proc_pidfileportinfo(int pid, uint32_t fileport, int flavor, void *buffer, int size) {
    int result = shim___proc_info(XNU_PROC_INFO_CALL_PIDFILEPORTINFO, pid, flavor, fileport, buffer, size);
    return result < 0 ? 0 : result;
}
DARWIN_SHIM(proc_pidfileportinfo)

pid_t darwin_token_member(const audit_token_t *token) {
    pid_t pid = (pid_t)token->val[5];
    if (darwin_member(darwin_runtime.registry, pid)) {
        return pid;
    }
    darwin_conn_identity remote = darwin_conn_identify_host(pid);
    return remote.serial && darwin_member(darwin_runtime.registry, remote.pid) ? remote.pid : 0;
}

int shim_proc_pidpath_audittoken(audit_token_t *token, void *buffer, uint32_t size) {
    pid_t pid = darwin_token_member(token);
    if (!pid) {
        errno = ESRCH;
        return 0;
    }
    return shim_proc_pidpath(pid, buffer, size);
}
DARWIN_SHIM(proc_pidpath_audittoken)
