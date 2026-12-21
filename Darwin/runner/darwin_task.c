#include "darwin_procinfo.h"

#include <errno.h>
#include <limits.h>
#include <mach/mach.h>
#include <sys/resource.h>
#include <unistd.h>

extern int csops(pid_t pid, unsigned int operation, void *buffer, size_t size);
extern int kpersona_pidinfo(pid_t pid, void *info);
extern int ptrace(int request, pid_t pid, caddr_t address, int data);
extern int task_read_for_pid(mach_port_t task, int pid, mach_port_t *target);
extern int task_inspect_for_pid(mach_port_t task, int pid, mach_port_t *target);

static int fail(int error) {
    errno = error;
    return -1;
}

static bool member(pid_t pid) {
    return darwin_member(darwin_runtime.registry, pid) != nullptr;
}

pid_t shim_getppid(void) {
    return darwin_visible_parent(getppid());
}
DARWIN_SHIM(getppid)

pid_t shim_getpgid(pid_t pid) {
    return pid == 0 || member(pid) ? getpgid(pid) : fail(ESRCH);
}
DARWIN_SHIM(getpgid)

pid_t shim_getsid(pid_t pid) {
    return pid == 0 || member(pid) ? getsid(pid) : fail(ESRCH);
}
DARWIN_SHIM(getsid)

int shim_setpgid(pid_t pid, pid_t group) {
    return pid == 0 || member(pid) ? setpgid(pid, group) : fail(ESRCH);
}
DARWIN_SHIM(setpgid)

static int send_signal(pid_t pid, int signal, const darwin_cred *sender, const darwin_cred *target) {
    if (!darwin_cred_can_signal(sender, target) && !(signal == SIGCONT && getsid(pid) == getsid(0))) {
        return fail(EPERM);
    }
    return kill(pid, signal);
}

int shim_kill(pid_t pid, int signal) {
    if (signal < 0 || signal >= NSIG) {
        return fail(EINVAL);
    }
    const darwin_cred *sender = darwin_cred_current();
    darwin_cred target;
    if (pid > 0) {
        return darwin_pid_cred(pid, &target) ? send_signal(pid, signal, sender, &target) : fail(ESRCH);
    }
    if (pid == INT_MIN) {
        return fail(ESRCH);
    }
    pid_t group = pid == 0 ? getpgrp() : -pid;
    pid_t self = getpid();
    int error = ESRCH;
    const darwin_slot *slot = nullptr;
    pid_t candidate;
    while (darwin_member_next(darwin_runtime.registry, &slot, &candidate)) {
        if (candidate == self || (pid != -1 && getpgid(candidate) != group) ||
            !darwin_slot_cred(slot, candidate, &target)) {
            continue;
        }
        if (send_signal(candidate, signal, sender, &target) == 0) {
            error = 0;
        } else if (error) {
            error = errno;
        }
    }
    if (pid != -1 && group == getpgrp() && kill(self, signal) == 0) {
        error = 0;
    }
    return error ? fail(error) : 0;
}
DARWIN_SHIM(kill)

int shim_killpg(pid_t group, int signal) {
    if (group < 0 || group == 1) {
        return fail(ESRCH);
    }
    return shim_kill(-group, signal);
}
DARWIN_SHIM(killpg)

static int priority(int which, id_t who, const int *value) {
    if (which != PRIO_USER && which != PRIO_PGRP) {
        if (who != 0 && !member((pid_t)who)) {
            return fail(ESRCH);
        }
        return value ? setpriority(which, who, *value) : getpriority(which, who);
    }
    if (who == 0) {
        who = which == PRIO_USER ? darwin_cred_current()->uid : (id_t)getpgrp();
    }
    int error = ESRCH;
    int best = INT_MAX;
    const darwin_slot *slot = nullptr;
    pid_t pid;
    while (darwin_member_next(darwin_runtime.registry, &slot, &pid)) {
        darwin_cred target;
        if (which == PRIO_USER ? !darwin_slot_cred(slot, pid, &target) || target.uid != who
                               : getpgid(pid) != (pid_t)who) {
            continue;
        }
        errno = 0;
        int result = value ? setpriority(PRIO_PROCESS, (id_t)pid, *value) : getpriority(PRIO_PROCESS, (id_t)pid);
        if (result == -1 && errno != 0) {
            error = errno;
        } else if (result < best) {
            best = result;
        }
    }
    if (best == INT_MAX) {
        return fail(error);
    }
    errno = 0;
    return best;
}

int shim_getpriority(int which, id_t who) {
    return priority(which, who, nullptr);
}
DARWIN_SHIM(getpriority)

int shim_setpriority(int which, id_t who, int value) {
    return priority(which, who, &value);
}
DARWIN_SHIM(setpriority)

int shim_kpersona_pidinfo(pid_t pid, void *info) {
    return pid == 0 || member(pid) ? kpersona_pidinfo(pid, info) : fail(ESRCH);
}
DARWIN_SHIM(kpersona_pidinfo)

int shim_csops(pid_t pid, unsigned int operation, void *buffer, size_t size) {
    return pid == 0 || member(pid) ? csops(pid, operation, buffer, size) : fail(ESRCH);
}
DARWIN_SHIM(csops)

int shim_ptrace(int request, pid_t pid, caddr_t address, int data) {
    return pid == 0 || member(pid) ? ptrace(request, pid, address, data) : fail(ESRCH);
}
DARWIN_SHIM(ptrace)

int shim_task_read_for_pid(mach_port_t task, int pid, mach_port_t *target) {
    return member(pid) ? task_read_for_pid(task, pid, target) : fail(ESRCH);
}
DARWIN_SHIM(task_read_for_pid)

int shim_task_inspect_for_pid(mach_port_t task, int pid, mach_port_t *target) {
    return member(pid) ? task_inspect_for_pid(task, pid, target) : fail(ESRCH);
}
DARWIN_SHIM(task_inspect_for_pid)

kern_return_t shim_task_name_for_pid(mach_port_t task, int pid, mach_port_t *target) {
    return member(pid) ? task_name_for_pid(task, pid, target) : KERN_FAILURE;
}
DARWIN_SHIM(task_name_for_pid)

kern_return_t shim_task_for_pid(mach_port_t task, int pid, mach_port_t *target) {
    return member(pid) ? task_for_pid(task, pid, target) : KERN_FAILURE;
}
DARWIN_SHIM(task_for_pid)

kern_return_t shim_pid_for_task(mach_port_name_t task, pid_t *pid) {
    int target;
    kern_return_t result = pid_for_task(task, &target);
    if (result != KERN_SUCCESS) {
        return result;
    }
    if (!member(target)) {
        return KERN_FAILURE;
    }
    *pid = target;
    return KERN_SUCCESS;
}
DARWIN_SHIM(pid_for_task)
