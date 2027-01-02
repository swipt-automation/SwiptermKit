#include "runner/process/procinfo.h"

#include "runner/process/credentials.h"
#include "runner/runtime.h"
#include "shared/copy.h"
#include "shared/gate.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <unistd.h>
#ifdef DARWIN_WORKER
#include "worker/process.h"
#endif

#ifdef DARWIN_WORKER
pid_t darwin_host_pid(const darwin_slot *slot, pid_t pid) {
    return pid == getpid() || slot == nullptr ? (getpid)() : (pid_t)slot->unique_id;
}
DARWIN_ENTRY(darwin_host_pid)

bool darwin_describe_process(pid_t pid, darwin_process_info *info) {
    return darwin_client_process_info(worker_process.broker, pid, info) == 0;
}
#endif

pid_t darwin_visible_parent(pid_t pid) {
    return darwin_member(darwin_runtime.registry, pid) ? pid : 1;
}

const char *darwin_proc_name(const char *path) {
    const char *leaf = strrchr(path, '/');
    return leaf ? leaf + 1 : path;
}

int darwin_proc_program(const darwin_slot *slot, pid_t pid, darwin_program *program) {
    int error = darwin_program_read(&darwin_runtime, slot, program);
    if (error == 0 && slot->pid != pid) {
        darwin_program_free(program);
        return ESRCH;
    }
    return error;
}

int darwin_sysctl_out(darwin_sysctl_request *request, const void *data, size_t size) {
    size_t copied = size;
    if (request->old) {
        size_t available = request->index < request->capacity ? request->capacity - request->index : 0;
        if (copied > available) {
            copied = available;
        }
        if (!copyout(data, (char *)request->old + request->index, copied)) {
            return EFAULT;
        }
    }
    request->index += size;
    return copied == size ? 0 : ENOMEM;
}

static bool kinfo_matches(const struct kinfo_proc *info, int selector, int argument, const darwin_cred *cred) {
    switch (selector) {
    case KERN_PROC_ALL:
    case KERN_PROC_PID:
        return true;
    case KERN_PROC_PGRP:
        return info->kp_eproc.e_pgid == argument;
    case KERN_PROC_TTY:
        return (info->kp_proc.p_flag & P_CONTROLT) && info->kp_eproc.e_tdev == (dev_t)argument;
    case KERN_PROC_UID:
        return cred->uid == (uid_t)argument;
    case KERN_PROC_RUID:
        return cred->ruid == (uid_t)argument;
    default:
        return false;
    }
}

static bool kinfo_host(const darwin_slot *slot, pid_t pid, struct kinfo_proc *info) {
    pid_t host_pid = darwin_host_pid(slot, pid);
    bool found = false;
#ifdef DARWIN_WORKER
    if (host_pid == (getpid)()) {
#endif
        int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, host_pid};
        size_t size = sizeof(*info);
        found = sysctl(mib, 4, info, &size, nullptr, 0) == 0 && size == sizeof(*info);
#ifdef DARWIN_WORKER
    }
    darwin_process_info process;
    if (!darwin_describe_process(pid, &process)) {
        return false;
    }
    if (!found) {
        // The sandbox hides other processes.
        *info = (struct kinfo_proc){};
        info->kp_proc.p_starttime.tv_sec = darwin_runtime.registry->boot_time.tv_sec;
        info->kp_proc.p_priority = info->kp_proc.p_usrpri = PUSER;
    }
    struct extern_proc *proc = &info->kp_proc;
    struct eproc *eproc = &info->kp_eproc;
    proc->p_pid = pid;
    proc->p_nice = (char)slot->priority;
    proc->p_stat = process.zombie ? SZOMB : process.stopped ? SSTOP : SRUN;
    proc->p_flag = (proc->p_flag & ~P_CONTROLT) | P_LP64 | (process.pty ? P_CONTROLT : 0);
    eproc->e_ppid = process.parent;
    eproc->e_pgid = process.group;
    eproc->e_flag = pid == process.session ? EPROC_SLEADER : 0;
    eproc->e_tdev = process.pty ? makedev(16, process.pty) : NODEV;
    eproc->e_tpgid = process.foreground;
    return true;
#else
    return found;
#endif
}

static bool kinfo_read(const darwin_slot *slot, pid_t pid, int selector, int argument, struct kinfo_proc *info) {
    darwin_cred cred;
    if (!darwin_slot_cred(slot, pid, &cred) || !kinfo_host(slot, pid, info) ||
        !kinfo_matches(info, selector, argument, &cred)) {
        return false;
    }
    darwin_program program;
    if (darwin_proc_program(slot, pid, &program)) {
        return false;
    }
    struct extern_proc *proc = &info->kp_proc;
    memset(proc->p_comm, 0, sizeof(proc->p_comm));
    strlcpy(proc->p_comm, darwin_proc_name(program.path), sizeof(proc->p_comm));
    darwin_program_free(&program);
    proc->p_flag = (proc->p_flag & ~P_SUGID) | (cred.sugid ? P_SUGID : 0);
    struct eproc *eproc = &info->kp_eproc;
    eproc->e_ppid = darwin_visible_parent(eproc->e_ppid);
    eproc->e_pcred.p_ruid = cred.ruid;
    eproc->e_pcred.p_svuid = cred.svuid;
    eproc->e_pcred.p_rgid = cred.rgid;
    eproc->e_pcred.p_svgid = cred.svgid;
    eproc->e_ucred.cr_uid = cred.uid;
    eproc->e_ucred.cr_ngroups = (short)cred.ngroups;
    memcpy(eproc->e_ucred.cr_groups, cred.groups, sizeof(eproc->e_ucred.cr_groups));
    return true;
}

int darwin_sysctl_procs(int selector, const int *name, u_int length, darwin_sysctl_request *request) {
    if (length != 1 && !(length == 0 && selector == KERN_PROC_ALL)) {
        return EINVAL;
    }
    if (selector < KERN_PROC_ALL || selector > KERN_PROC_RUID) {
        return ENOTSUP;
    }
    int argument = length ? name[0] : 0;
    struct kinfo_proc info;
    const darwin_slot *slot = nullptr;
    pid_t pid;
    while (darwin_member_next(darwin_runtime.registry, &slot, &pid)) {
        if ((selector == KERN_PROC_PID && pid != argument) || !kinfo_read(slot, pid, selector, argument, &info)) {
            continue;
        }
        if (request->old && request->capacity - request->index < sizeof(info)) {
            return ENOMEM;
        }
        int error = darwin_sysctl_out(request, &info, sizeof(info));
        if (error) {
            return error;
        }
        if (selector == KERN_PROC_PID) {
            break;
        }
    }
    if (!request->old) {
        request->index += 5 * sizeof(info);
    }
    return 0;
}

int darwin_sysctl_procargs(const int *name, u_int length, bool with_argc, darwin_sysctl_request *request) {
    if (length != 1) {
        return EINVAL;
    }
    pid_t pid = name[0];
    const darwin_slot *slot = darwin_member(darwin_runtime.registry, pid);
    darwin_cred cred;
    if (!slot || !darwin_slot_cred(slot, pid, &cred)) {
        return EINVAL;
    }
    uid_t uid = darwin_cred_current()->uid;
    if (uid != 0 && uid != cred.uid) {
        return EINVAL;
    }
    darwin_program program;
    if (darwin_proc_program(slot, pid, &program)) {
        return EINVAL;
    }
    int argc = 0;
    while (program.argv[argc]) {
        ++argc;
    }
    int error = with_argc ? darwin_sysctl_out(request, &argc, sizeof(argc)) : 0;
    size_t path_size = strlen(program.exec_path) + 1;
    if (!error) {
        error = darwin_sysctl_out(request, program.exec_path, path_size);
    }
    if (!error) {
        error = darwin_sysctl_out(request, &(uintptr_t){0}, roundup(path_size, sizeof(uintptr_t)) - path_size);
    }
    for (char **arg = program.argv; !error && *arg; ++arg) {
        error = darwin_sysctl_out(request, *arg, strlen(*arg) + 1);
    }
    for (char **env = program.envp; !error && *env; ++env) {
        error = darwin_sysctl_out(request, *env, strlen(*env) + 1);
    }
    if (!error) {
        error = darwin_sysctl_out(request, "", 1);
    }
    if (!error && !with_argc) {
        const uint32_t marker[] = {0, 0xBFFF0000, 0};
        size_t aligned = roundup(request->index, sizeof(uint32_t));
        size_t end = aligned + sizeof(marker) + roundup(path_size, sizeof(uint32_t)) + sizeof(uint32_t);
        if (!request->old || end <= request->capacity) {
            error = darwin_sysctl_out(request, &(uint32_t){0}, aligned - request->index)
                        ?: darwin_sysctl_out(request, marker, sizeof(marker))
                               ?: darwin_sysctl_out(request, program.exec_path, path_size)
                                      ?: darwin_sysctl_out(request, &(uint64_t){0}, end - request->index);
        }
    }
    darwin_program_free(&program);
    return error;
}
