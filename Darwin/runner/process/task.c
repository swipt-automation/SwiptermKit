#include "runner/process/process.h"

#include "runner/filesystem/descriptors.h"
#include "runner/loader/image.h"
#include "runner/process/credentials.h"
#include "runner/process/entitlements.h"
#include "runner/process/procinfo.h"
#include "runner/runtime.h"
#include "runner/shim.h"

#include <limits.h>
#include <string.h>
#include <mach/mach.h>
#include <signal.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef DARWIN_WORKER
#include "worker/control.h"
#endif

extern int csops(pid_t pid, unsigned int operation, void *buffer, size_t size);
extern int csops_audittoken(pid_t, unsigned int, void *, size_t, audit_token_t *);
extern int proc_get_cpumon_params(pid_t, int *, int *);
extern int proc_set_wakemon_params(pid_t, int, int);
extern int proc_get_dirty(pid_t, uint32_t *);
extern int proc_list_uptrs(pid_t, uint64_t *, uint32_t);
extern int kpersona_pidinfo(pid_t pid, void *info);
extern int ptrace(int request, pid_t pid, caddr_t address, int data);
extern int task_read_for_pid(mach_port_t task, int pid, mach_port_t *target);
extern int task_inspect_for_pid(mach_port_t task, int pid, mach_port_t *target);

#ifdef DARWIN_WORKER
static pid_t host_pid(pid_t pid) {
    return pid == 0 ? 0 : darwin_host_pid(darwin_member(darwin_runtime.registry, pid), pid);
}

#define kpersona_pidinfo(pid, ...) kpersona_pidinfo(host_pid(pid), __VA_ARGS__)
#define csops(pid, ...) csops(host_pid(pid), __VA_ARGS__)
#define csops_audittoken(pid, ...) csops_audittoken(host_pid(pid), __VA_ARGS__)
#define ptrace(request, pid, ...) ptrace(request, host_pid(pid), __VA_ARGS__)
#define task_read_for_pid(task, pid, target) task_read_for_pid(task, host_pid(pid), target)
#define task_inspect_for_pid(task, pid, target) task_inspect_for_pid(task, host_pid(pid), target)
#define task_name_for_pid(task, pid, target) task_name_for_pid(task, host_pid(pid), target)
#define task_for_pid(task, pid, target) task_for_pid(task, host_pid(pid), target)
#define proc_get_cpumon_params(pid, ...) proc_get_cpumon_params(host_pid(pid), __VA_ARGS__)
#define proc_set_wakemon_params(pid, ...) proc_set_wakemon_params(host_pid(pid), __VA_ARGS__)
#define proc_get_dirty(pid, ...) proc_get_dirty(host_pid(pid), __VA_ARGS__)
#define proc_list_uptrs(pid, ...) proc_list_uptrs(host_pid(pid), __VA_ARGS__)
#define getpriority(which, who) getpriority(which, (id_t)host_pid((pid_t)(who)))
#define setpriority(which, who, value) (worker_taint(), setpriority(which, (id_t)host_pid((pid_t)(who)), value))
#endif

static bool member(pid_t pid) {
    return darwin_member(darwin_runtime.registry, pid) != nullptr;
}

static bool self_or_member(pid_t pid) {
    return pid == 0 || member(pid);
}

pid_t shim_getppid(void) {
    return darwin_visible_parent(getppid());
}
DARWIN_SHIM(getppid)

pid_t shim_getpgid(pid_t pid) {
    return self_or_member(pid) ? getpgid(pid) : shim_fail(ESRCH);
}
DARWIN_SHIM(getpgid)

pid_t shim_getsid(pid_t pid) {
    return self_or_member(pid) ? getsid(pid) : shim_fail(ESRCH);
}
DARWIN_SHIM(getsid)

int shim_setpgid(pid_t pid, pid_t group) {
    return self_or_member(pid) ? setpgid(pid, group) : shim_fail(ESRCH);
}
DARWIN_SHIM(setpgid)

static int send_signal(pid_t pid, int signal, const darwin_cred *sender, const darwin_cred *target) {
    if (!darwin_cred_can_signal(sender, target) && !(signal == SIGCONT && getsid(pid) == getsid(0))) {
        return shim_fail(EPERM);
    }
    return kill(pid, signal);
}

int shim_kill(pid_t pid, int signal) {
    if (signal < 0 || signal >= NSIG) {
        return shim_fail(EINVAL);
    }
    const darwin_cred *sender = darwin_cred_current();
    darwin_cred target;
    if (pid > 0) {
        return darwin_pid_cred(pid, &target) ? send_signal(pid, signal, sender, &target) : shim_fail(ESRCH);
    }
    if (pid == INT_MIN) {
        return shim_fail(ESRCH);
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
    return error ? shim_fail(error) : 0;
}
DARWIN_SHIM(kill)

int shim_killpg(pid_t group, int signal) {
    if (group < 0 || group == 1) {
        return shim_fail(ESRCH);
    }
    return shim_kill(-group, signal);
}
DARWIN_SHIM(killpg)

#ifdef DARWIN_WORKER
static int process_priority(pid_t pid, const int *value) {
    darwin_slot *slot = darwin_member(darwin_runtime.registry, pid);
    darwin_cred target;
    if (!slot || !darwin_slot_cred(slot, pid, &target)) {
        return shim_fail(ESRCH);
    }
    if (!value) {
        return slot->priority;
    }
    const darwin_cred *caller = darwin_cred_current();
    if (caller->uid && caller->ruid && caller->uid != target.uid && caller->ruid != target.uid) {
        return shim_fail(EPERM);
    }
    int priority = MAX(PRIO_MIN, MIN(*value, PRIO_MAX));
    if (priority < slot->priority && caller->uid) {
        return shim_fail(EACCES);
    }
    slot->priority = priority;
    return 0;
}
#else
static int process_priority(pid_t pid, const int *value) {
    return value ? setpriority(PRIO_PROCESS, (id_t)pid, *value) : getpriority(PRIO_PROCESS, (id_t)pid);
}
#endif

static int priority(int which, id_t who, const int *value) {
    if (which == PRIO_PROCESS) {
        pid_t pid = who ? (pid_t)who : getpid();
        return member(pid) ? process_priority(pid, value) : shim_fail(ESRCH);
    }
    if (which != PRIO_USER && which != PRIO_PGRP) {
        if (who != 0 && !member((pid_t)who)) {
            return shim_fail(ESRCH);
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
        int result = process_priority(pid, value);
        if (result == -1 && errno != 0) {
            error = errno;
        } else if (result < best) {
            best = result;
        }
    }
    if (best == INT_MAX) {
        return shim_fail(error);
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

#ifdef DARWIN_WORKER
int shim_nice(int increment) {
    int value = shim_getpriority(PRIO_PROCESS, 0) + increment;
    if (shim_setpriority(PRIO_PROCESS, 0, value) != 0) {
        return errno == EACCES ? shim_fail(EPERM) : -1;
    }
    return shim_getpriority(PRIO_PROCESS, 0);
}
DARWIN_SHIM(nice)
#endif

int darwin_process_apply(const darwin_program_attributes *attributes) {
    if (!attributes->present) {
        return 0;
    }
    umask(attributes->umask);
    if (attributes->priority) {
        // Only root of the host may raise the priority.
        shim_setpriority(PRIO_PROCESS, 0, attributes->priority);
    }
    for (int resource = 0; resource < RLIM_NLIMITS; ++resource) {
        bool soft = attributes->soft & (1u << resource), hard = attributes->hard & (1u << resource);
        struct rlimit limit;
        if (!soft && !hard) {
            continue;
        }
        if (shim_getrlimit(resource, &limit) != 0) {
            return errno;
        }
        if (hard) {
            limit.rlim_max = MIN(limit.rlim_max, attributes->limits[resource].rlim_max);
        }
        limit.rlim_cur = MIN(soft ? attributes->limits[resource].rlim_cur : limit.rlim_cur, limit.rlim_max);
        if (shim_setrlimit(resource, &limit) != 0) {
            return errno;
        }
    }
    return 0;
}

int shim_kpersona_pidinfo(pid_t pid, void *info) {
    return self_or_member(pid) ? kpersona_pidinfo(pid, info) : shim_fail(ESRCH);
}
DARWIN_SHIM(kpersona_pidinfo)

enum {
    CS_OPS_STATUS = 0,
    CS_OPS_ENTITLEMENTS_BLOB = 7,
    CS_OPS_IDENTITY = 11,
    CS_OPS_TEAMID = 14,
    CS_OPS_DER_ENTITLEMENTS_BLOB = 16,
};

enum { CS_INSTALLER = 0x00000008 };

static int guest_csops_result(pid_t pid, unsigned int operation, void *buffer, int result) {
    if (result != 0 || operation != CS_OPS_STATUS || !buffer || (pid != 0 && pid != getpid())) {
        return result;
    }
    uint32_t status;
    memcpy(&status, buffer, sizeof(status));
    if ((status & CS_INSTALLER) != 0) {
        xpc_object_t values = darwin_entitlements(0);
        if (!values || (!xpc_dictionary_get_bool(values, "com.apple.rootless.install") &&
                        !xpc_dictionary_get_bool(values, "com.apple.rootless.install.heritable"))) {
            status &= ~CS_INSTALLER;
            memcpy(buffer, &status, sizeof(status));
        }
        if (values) {
            xpc_release(values);
        }
    }
    return result;
}

// Answers what the kernel would tell of the runner instead of the program.
static bool program_query(pid_t pid, unsigned int operation, void *buffer, size_t size, int *result) {
    switch (operation) {
    case CS_OPS_ENTITLEMENTS_BLOB:
    case CS_OPS_DER_ENTITLEMENTS_BLOB:
        *result = darwin_entitlements_blob(pid, operation == CS_OPS_DER_ENTITLEMENTS_BLOB, buffer, size);
        return true;
    case CS_OPS_IDENTITY:
    case CS_OPS_TEAMID:
        *result = darwin_identifier_blob(pid, operation == CS_OPS_TEAMID, buffer, size);
        return true;
    default:
        return false;
    }
}

int shim_csops(pid_t pid, unsigned int operation, void *buffer, size_t size) {
    if (!self_or_member(pid)) {
        return shim_fail(ESRCH);
    }
    int result;
    if (program_query(pid, operation, buffer, size, &result)) {
        return result;
    }
    result = csops(pid, operation, buffer, size);
    return guest_csops_result(pid, operation, buffer, result);
}
DARWIN_SHIM(csops)

enum {
    XNU_PT_TRACE_ME = 0,
    XNU_PT_SIGEXC = 12,
    XNU_PT_DENY_ATTACH = 31,
};

int shim_ptrace(int request, pid_t pid, caddr_t address, int data) {
    bool self_only = request == XNU_PT_TRACE_ME || request == XNU_PT_SIGEXC || request == XNU_PT_DENY_ATTACH;
    return self_only || self_or_member(pid) ? ptrace(request, pid, address, data) : shim_fail(ESRCH);
}
DARWIN_SHIM(ptrace)

int shim_task_read_for_pid(mach_port_t task, int pid, mach_port_t *target) {
    return member(pid) ? task_read_for_pid(task, pid, target) : shim_fail(ESRCH);
}
DARWIN_SHIM(task_read_for_pid)

int shim_task_inspect_for_pid(mach_port_t task, int pid, mach_port_t *target) {
    return member(pid) ? task_inspect_for_pid(task, pid, target) : shim_fail(ESRCH);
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
#ifdef DARWIN_WORKER
    if (target == (getpid)()) {
        target = getpid();
    }
#endif
    if (!member(target)) {
        return KERN_FAILURE;
    }
    *pid = target;
    return KERN_SUCCESS;
}
DARWIN_SHIM(pid_for_task)

static int shim_csops_audittoken(pid_t pid, unsigned int operation, void *buffer, size_t size, audit_token_t *token) {
    if (!self_or_member(pid) || !token || (pid != 0 && token->val[5] != (unsigned)pid)) {
        return shim_fail(ESRCH);
    }
    int result;
    if (program_query(pid, operation, buffer, size, &result)) {
        return result;
    }
    result = csops_audittoken(pid, operation, buffer, size, token);
    return guest_csops_result(pid, operation, buffer, result);
}
DARWIN_SHIM(csops_audittoken)

static int shim_proc_get_cpumon_params(pid_t pid, int *percentage, int *interval) {
    return self_or_member(pid) ? proc_get_cpumon_params(pid, percentage, interval) : shim_fail(ESRCH);
}
DARWIN_SHIM(proc_get_cpumon_params)

static int shim_proc_set_wakemon_params(pid_t pid, int rate, int flags) {
    return self_or_member(pid) ? proc_set_wakemon_params(pid, rate, flags) : shim_fail(ESRCH);
}
DARWIN_SHIM(proc_set_wakemon_params)

static int shim_proc_get_dirty(pid_t pid, uint32_t *flags) {
    return self_or_member(pid) ? proc_get_dirty(pid, flags) : shim_fail(ESRCH);
}
DARWIN_SHIM(proc_get_dirty)

static int shim_proc_list_uptrs(pid_t pid, uint64_t *buffer, uint32_t size) {
    return self_or_member(pid) ? proc_list_uptrs(pid, buffer, size) : shim_fail(ESRCH);
}
DARWIN_SHIM(proc_list_uptrs)
