#pragma once

#include "darwin_internal.h"

#include <mach/mach.h>
#include <sys/time.h>

// MARK: - Exec arguments

// `strings` holds what XNU's KERN_PROCARGS2 returns after argc: the executable path padded to a pointer boundary,
// then the arguments and the environment.
typedef struct darwin_exec_args {
    // The process that exec placed the arguments for, which a fork that has not exec'd yet inherits.
    pid_t pid;
    int argc;
    cpu_type_t cputype;
    cpu_subtype_t cpusubtype;
    size_t size;
    char strings[];
} darwin_exec_args;

// What exec placed for the process, read from its memory as XNU reads the stack. Called with the container lock held;
// the caller frees the result.
darwin_exec_args *darwin_exec_args_copy_locked(darwin_process *process);

// MARK: - Process description

typedef struct {
    pid_t pid;
    pid_t ppid;
    pid_t pgid;
    pid_t sid;
    pid_t tpgid;
    dev_t tdev;
    uint32_t jobc;
    int flags;
    bool session_leader;
    bool session_tty;
    char status;
    int xstatus;
    uid_t uid;
    uid_t ruid;
    uid_t svuid;
    gid_t rgid;
    gid_t svgid;
    uint32_t ngroups;
    gid_t groups[DARWIN_NGROUPS];
    uint32_t cred_refs;
    struct timeval start;
    char comm[MAXCOMLEN + 1];
    char name[2 * MAXCOMLEN + 1];
    uint32_t sigignore;
    uint32_t sigcatch;
    struct timeval timer_value;
    struct timeval timer_interval;
    uint32_t nfiles;
    uint64_t serial;
} darwin_procdesc;

darwin_process *darwin_procinfo_find_locked(darwin_container *container, pid_t pid, bool zombies);
void darwin_procdesc_fill_locked(darwin_process *process, darwin_procdesc *desc);
bool darwin_procinfo_permitted(const darwin_process *process);

// MARK: - Task state

typedef struct {
    uint64_t virtual_size;
    uint64_t resident_size;
    darwin_cpu_time exited;
    darwin_cpu_time live;
    uint32_t thread_count;
    uint32_t running;
    uint32_t suspend_count;
} darwin_task_usage;

// The base priority of the host task, which every container process runs in.
int32_t darwin_host_base_priority(void);
bool darwin_task_usage_locked(darwin_process *process, darwin_task_usage *usage);
void darwin_task_threads_locked(darwin_process *process, bool (*visit)(void *context, thread_act_t thread),
                                void *context);
// `address` is where the process sees the range, `host` where its pages are mapped now.
void darwin_task_ranges_locked(darwin_process *process,
                               void (*visit)(void *context, uintptr_t address, uintptr_t host, size_t size),
                               void *context);

// MARK: - sysctl handlers

typedef struct {
    void *old;
    size_t capacity;
    size_t index;
} darwin_sysctl_request;

// As XNU's SYSCTL_OUT: copies what fits, counts the whole size and fails with ENOMEM past the capacity.
int darwin_sysctl_out(darwin_sysctl_request *request, const void *data, size_t size);
int darwin_sysctl_procs(int selector, const int *name, u_int length, darwin_sysctl_request *request);
int darwin_sysctl_procargs(const int *name, u_int length, bool with_argc, darwin_sysctl_request *request);
