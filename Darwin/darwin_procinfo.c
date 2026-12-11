#include "darwin_procinfo.h"
#include "darwin_libc.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

enum : size_t {
    ARGS_MAX = 1024 * 1024,
};

static darwin_container *current_container(void) {
    return darwin_process_current()->container;
}

// MARK: - Process memory

typedef struct {
    darwin_domain *domain;
    darwin_process *process;
} memory_view;

static bool view_read_locked(const memory_view *view, uintptr_t address, void *buffer, size_t size) {
    darwin_domain *domain = view->domain;
    for (size_t index = 0; index < domain->region_count; ++index) {
        const darwin_region *region = &domain->regions[index];
        if (address < region->base || address - region->base > region->size ||
            size > region->size - (address - region->base)) {
            continue;
        }
        uintptr_t host;
        if (domain->owner == view->process) {
            host = address;
        } else if (index < view->process->version.shadow_count && view->process->version.shadows[index] != 0) {
            host = view->process->version.shadows[index] + (address - region->base);
        } else {
            return false;
        }
        vm_size_t copied = 0;
        return vm_read_overwrite(mach_task_self(), host, size, (vm_address_t)buffer, &copied) == KERN_SUCCESS &&
               copied == size;
    }
    return false;
}

// Appends the string at `address` to `out`, which holds `*length` of `capacity` bytes.
static bool view_string_locked(const memory_view *view, uintptr_t address, char *out, size_t *length,
                               size_t capacity) {
    while (*length < capacity) {
        char chunk[256];
        size_t size = sizeof(chunk);
        uintptr_t page_end = (address | (vm_page_size - 1)) + 1;
        if (page_end - address < size) {
            size = page_end - address;
        }
        if (!view_read_locked(view, address, chunk, size)) {
            return false;
        }
        for (size_t index = 0; index < size; ++index) {
            if (*length >= capacity) {
                return false;
            }
            out[(*length)++] = chunk[index];
            if (chunk[index] == '\0') {
                return true;
            }
        }
        address += size;
    }
    return false;
}

static bool view_strings_locked(const memory_view *view, uintptr_t vector, int limit, char *out, size_t *length,
                                size_t capacity, int *count) {
    *count = 0;
    for (int index = 0; limit < 0 || index < limit; ++index) {
        uintptr_t address;
        if (!view_read_locked(view, vector + (size_t)index * sizeof(uintptr_t), &address, sizeof(address))) {
            return false;
        }
        if (address == 0) {
            break;
        }
        if (!view_string_locked(view, address, out, length, capacity)) {
            return false;
        }
        (*count)++;
    }
    return true;
}

static darwin_exec_args *exec_args_build(pid_t pid, const char *path, char *const argv[], char *const envp[]) {
    size_t path_size = strlen(path) + 1;
    size_t padded = (path_size + sizeof(void *) - 1) & ~(sizeof(void *) - 1);
    size_t size = padded;
    int argc = 0;
    for (; argv != nullptr && argv[argc] != nullptr; ++argc) {
        size += strlen(argv[argc]) + 1;
    }
    for (size_t index = 0; envp != nullptr && envp[index] != nullptr; ++index) {
        size += strlen(envp[index]) + 1;
    }
    darwin_exec_args *args = calloc(1, sizeof(*args) + size);
    args->pid = pid;
    args->argc = argc;
    args->size = size;
    memcpy(args->strings, path, path_size);
    char *cursor = args->strings + padded;
    for (int index = 0; index < argc; ++index) {
        size_t length = strlen(argv[index]) + 1;
        memcpy(cursor, argv[index], length);
        cursor += length;
    }
    for (size_t index = 0; envp != nullptr && envp[index] != nullptr; ++index) {
        size_t length = strlen(envp[index]) + 1;
        memcpy(cursor, envp[index], length);
        cursor += length;
    }
    // A host command runs as the host's main image.
    const struct mach_header *host = _dyld_get_image_header(0);
    args->cputype = host->cputype;
    args->cpusubtype = host->cpusubtype;
    return args;
}

darwin_exec_args *darwin_exec_args_copy_locked(darwin_process *process) {
    if (process->state != DARWIN_PROCESS_RUNNING) {
        return nullptr;
    }
    if (process->invocation != nullptr) {
        const char *path;
        char *const *argv;
        char *const *envp;
        darwin_invocation_arguments(process->invocation, &path, &argv, &envp);
        return exec_args_build(process->pid, path, argv, envp);
    }
    darwin_domain *domain = process->domain;
    if (domain == nullptr) {
        return nullptr;
    }
    char *strings = malloc(ARGS_MAX);
    darwin_exec_args *args = nullptr;
    memory_view view = {.domain = domain, .process = process};
    pthread_mutex_lock(&domain->lock);
    darwin_libc libc;
    size_t length = 0;
    int argc = 0;
    int envc = 0;
    if (domain->main_image != nullptr && view_read_locked(&view, (uintptr_t)domain->libc, &libc, sizeof(libc)) &&
        libc.executable_path != nullptr &&
        view_string_locked(&view, (uintptr_t)libc.executable_path, strings, &length, ARGS_MAX)) {
        while (length % sizeof(void *) != 0) {
            strings[length++] = '\0';
        }
        if (view_strings_locked(&view, (uintptr_t)libc.exec_argv, libc.exec_argc, strings, &length, ARGS_MAX,
                                &argc) &&
            view_strings_locked(&view, (uintptr_t)libc.exec_envp, -1, strings, &length, ARGS_MAX, &envc)) {
            args = malloc(sizeof(*args) + length);
            args->pid = libc.exec_pid;
            args->argc = argc;
            args->cputype = (cpu_type_t)domain->main_image->header->cputype;
            args->cpusubtype = (cpu_subtype_t)domain->main_image->header->cpusubtype;
            args->size = length;
            memcpy(args->strings, strings, length);
        }
    }
    pthread_mutex_unlock(&domain->lock);
    free(strings);
    return args;
}

// MARK: - Process description

darwin_process *darwin_procinfo_find_locked(darwin_container *container, pid_t pid, bool zombies) {
    for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
        if (process->pid == pid &&
            (process->state == DARWIN_PROCESS_RUNNING || (zombies && process->state == DARWIN_PROCESS_ZOMBIE))) {
            return process;
        }
    }
    return nullptr;
}

static void time_from_ns(uint64_t ns, struct timeval *out) {
    out->tv_sec = (time_t)(ns / 1000000000);
    out->tv_usec = (suseconds_t)(ns % 1000000000 / 1000);
}

void darwin_procdesc_fill_locked(darwin_process *process, darwin_procdesc *desc) {
    darwin_container *container = process->container;
    *desc = (darwin_procdesc){};
    bool zombie = process->state == DARWIN_PROCESS_ZOMBIE;
    desc->pid = process->pid;
    desc->ppid = process->ppid;
    desc->pgid = process->pgid;
    desc->sid = process->sid;
    desc->serial = process->serial;
    desc->status = zombie ? SZOMB : process->stopped ? SSTOP : SRUN;
    desc->xstatus = zombie ? process->status : process->stopped ? process->stop_signal : 0;
    const darwin_cred *cred = darwin_process_cred(process);
    desc->uid = cred->uid;
    desc->ruid = cred->ruid;
    desc->svuid = cred->svuid;
    desc->rgid = cred->rgid;
    desc->svgid = cred->svgid;
    desc->ngroups = cred->ngroups;
    memcpy(desc->groups, cred->groups, sizeof(desc->groups));
    desc->cred_refs = atomic_load_explicit(&cred->refs, memory_order_relaxed);
    desc->start = process->start_time;
    strlcpy(desc->comm, process->name, sizeof(desc->comm));
    desc->flags = P_LP64;
    if (cred->sugid) {
        desc->flags |= P_SUGID;
    }
    darwin_exec_args *args = darwin_exec_args_copy_locked(process);
    if (args != nullptr) {
        const char *slash = strrchr(args->strings, '/');
        strlcpy(desc->name, slash == nullptr ? args->strings : slash + 1, sizeof(desc->name));
        if (args->pid == process->pid) {
            desc->flags |= P_EXEC;
        }
        free(args);
    }
    if (zombie || process->reducer != nullptr) {
        desc->flags |= P_WEXIT;
    }
    desc->tdev = NODEV;
    desc->session_leader = process->pid == process->sid;
    darwin_process *leader = darwin_process_find_locked(container, process->sid);
    if (leader != nullptr && leader->tty != nullptr) {
        desc->session_tty = true;
        desc->flags |= P_CONTROLT;
        desc->tdev = darwin_tty_device(leader->tty);
        desc->tpgid = darwin_tty_foreground_locked(leader->tty);
    }
    for (darwin_process *member = container->processes; member != nullptr; member = member->next) {
        if (member->pgid != process->pgid || member->state != DARWIN_PROCESS_RUNNING) {
            continue;
        }
        darwin_process *parent = darwin_process_find_locked(container, member->ppid);
        if (parent != nullptr && parent->pgid != member->pgid && parent->sid == member->sid) {
            desc->jobc++;
        }
    }
    for (int signal = 1; signal < NSIG; ++signal) {
        void (*handler)(int) = process->signals.actions[signal].sa_handler;
        if (handler == SIG_IGN) {
            desc->sigignore |= sigmask(signal);
        } else if (handler != SIG_DFL) {
            desc->sigcatch |= sigmask(signal);
        }
    }
    if (process->alarm_deadline != 0) {
        uint64_t now = darwin_monotonic_ns();
        time_from_ns(process->alarm_deadline > now ? process->alarm_deadline - now : 0, &desc->timer_value);
        time_from_ns(process->alarm_interval, &desc->timer_interval);
    }
    desc->nfiles = zombie ? 0 : DARWIN_MAX_FDS;
}

bool darwin_procinfo_permitted(const darwin_process *process) {
    uid_t caller = darwin_process_cred(darwin_process_current())->uid;
    return caller == 0 || caller == darwin_process_cred(process)->uid;
}

// MARK: - Task state

typedef struct {
    void (*visit)(void *context, uintptr_t address, uintptr_t host, size_t size);
    void *context;
} shared_visit;

static void shared_range(void *context, uintptr_t base, size_t size) {
    shared_visit *shared = context;
    shared->visit(shared->context, base, base, size);
}

void darwin_task_ranges_locked(darwin_process *process,
                               void (*visit)(void *context, uintptr_t address, uintptr_t host, size_t size),
                               void *context) {
    darwin_domain *domain = process->state == DARWIN_PROCESS_RUNNING ? process->domain : nullptr;
    if (domain == nullptr) {
        return;
    }
    pthread_mutex_lock(&domain->lock);
    for (size_t index = 0; index < domain->region_count; ++index) {
        const darwin_region *region = &domain->regions[index];
        uintptr_t host = 0;
        if (domain->owner == process) {
            host = region->base;
        } else if (index < process->version.shadow_count) {
            host = process->version.shadows[index];
        }
        visit(context, region->base, host, region->size);
    }
    shared_visit shared = {.visit = visit, .context = context};
    darwin_mappings_visit_locked(domain, process, shared_range, &shared);
    pthread_mutex_unlock(&domain->lock);
}

static uint64_t resident_bytes(uintptr_t base, size_t size) {
    enum : size_t {
        VECTOR = 4096,
    };
    char vector[VECTOR];
    uint64_t pages = 0;
    size_t span = VECTOR * vm_page_size;
    for (size_t offset = 0; offset < size; offset += span) {
        size_t chunk = size - offset < span ? size - offset : span;
        if (mincore((void *)(base + offset), chunk, vector) != 0) {
            continue;
        }
        for (size_t page = 0; page < (chunk + vm_page_size - 1) / vm_page_size; ++page) {
            if ((vector[page] & MINCORE_INCORE) != 0) {
                pages++;
            }
        }
    }
    return pages * vm_page_size;
}

static void usage_add_range(void *context, uintptr_t address, uintptr_t host, size_t size) {
    (void)address;
    darwin_task_usage *usage = context;
    usage->virtual_size += size;
    if (host != 0) {
        usage->resident_size += resident_bytes(host, size);
    }
}

bool darwin_task_usage_locked(darwin_process *process, darwin_task_usage *usage) {
    *usage = (darwin_task_usage){};
    if (process->state != DARWIN_PROCESS_RUNNING) {
        return false;
    }
    usage->suspend_count = process->stopped ? 1 : 0;
    darwin_domain *domain = process->domain;
    if (domain == nullptr) {
        return true;
    }
    darwin_task_ranges_locked(process, usage_add_range, usage);
    pthread_mutex_lock(&domain->lock);
    usage->exited = process->exited_time;
    for (darwin_thread *thread = process->threads; thread != nullptr; thread = thread->next) {
        if (thread->exited || thread->pthread == nullptr) {
            continue;
        }
        thread_basic_info_data_t info;
        mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
        if (thread_info(pthread_mach_thread_np(thread->pthread), THREAD_BASIC_INFO, (thread_info_t)&info, &count) !=
            KERN_SUCCESS) {
            continue;
        }
        usage->thread_count++;
        if (info.run_state == TH_STATE_RUNNING) {
            usage->running++;
        }
        usage->live.user += (uint64_t)info.user_time.seconds * 1000000000 + (uint64_t)info.user_time.microseconds * 1000;
        usage->live.system +=
            (uint64_t)info.system_time.seconds * 1000000000 + (uint64_t)info.system_time.microseconds * 1000;
    }
    pthread_mutex_unlock(&domain->lock);
    return true;
}

void darwin_task_threads_locked(darwin_process *process, bool (*visit)(void *context, thread_act_t thread),
                                void *context) {
    darwin_domain *domain = process->state == DARWIN_PROCESS_RUNNING ? process->domain : nullptr;
    if (domain == nullptr) {
        return;
    }
    pthread_mutex_lock(&domain->lock);
    for (darwin_thread *thread = process->threads; thread != nullptr; thread = thread->next) {
        if (thread->exited || thread->pthread == nullptr) {
            continue;
        }
        if (!visit(context, pthread_mach_thread_np(thread->pthread))) {
            break;
        }
    }
    pthread_mutex_unlock(&domain->lock);
}

// MARK: - kern.proc

int darwin_sysctl_out(darwin_sysctl_request *request, const void *data, size_t size) {
    size_t copied = 0;
    if (request->old != nullptr) {
        copied = request->index < request->capacity ? request->capacity - request->index : 0;
        if (copied > size) {
            copied = size;
        }
        memcpy((char *)request->old + request->index, data, copied);
    }
    request->index += size;
    return request->old != nullptr && copied != size ? ENOMEM : 0;
}

enum : u_short {
    XNU_AFORK = 0x01,
};

static void kinfo_fill(const darwin_procdesc *desc, struct kinfo_proc *info) {
    *info = (struct kinfo_proc){};
    struct extern_proc *proc = &info->kp_proc;
    proc->p_starttime = desc->start;
    proc->p_flag = desc->flags;
    proc->p_stat = desc->status;
    proc->p_pid = desc->pid;
    proc->p_sigignore = desc->sigignore;
    proc->p_sigcatch = desc->sigcatch;
    proc->p_realtimer.it_value = desc->timer_value;
    proc->p_realtimer.it_interval = desc->timer_interval;
    memcpy(proc->p_comm, desc->comm, MAXCOMLEN);
    proc->p_xstat = (u_short)(desc->xstatus > USHRT_MAX ? USHRT_MAX : desc->xstatus);
    // XNU sets AFORK (sys/acct.h) at fork and clears it at exec.
    if ((desc->flags & P_EXEC) == 0) {
        proc->p_acflag = XNU_AFORK;
    }
    struct eproc *eproc = &info->kp_eproc;
    eproc->e_pgid = desc->pgid;
    eproc->e_jobc = (short)desc->jobc;
    if (desc->session_tty) {
        eproc->e_flag = EPROC_CTTY;
    }
    if (desc->session_leader) {
        eproc->e_flag |= EPROC_SLEADER;
    }
    eproc->e_ppid = desc->ppid;
    eproc->e_pcred.p_ruid = desc->ruid;
    eproc->e_pcred.p_svuid = desc->svuid;
    eproc->e_pcred.p_rgid = desc->rgid;
    eproc->e_pcred.p_svgid = desc->svgid;
    eproc->e_ucred.cr_ref = desc->cred_refs;
    eproc->e_ucred.cr_uid = desc->uid;
    eproc->e_ucred.cr_ngroups = (short)desc->ngroups;
    memcpy(eproc->e_ucred.cr_groups, desc->groups, sizeof(eproc->e_ucred.cr_groups));
    eproc->e_tdev = desc->tdev;
    if ((desc->flags & P_CONTROLT) != 0) {
        eproc->e_tpgid = desc->tpgid;
    }
}

static bool kinfo_selected(const darwin_procdesc *desc, int selector, int argument) {
    switch (selector) {
    case KERN_PROC_PID:
        return desc->pid == argument;
    case KERN_PROC_PGRP:
        return desc->pgid == argument;
    case KERN_PROC_TTY:
        return (desc->flags & P_CONTROLT) != 0 && desc->tdev != NODEV && desc->tdev == (dev_t)argument;
    case KERN_PROC_UID:
        return desc->uid == (uid_t)argument;
    case KERN_PROC_RUID:
        return desc->ruid == (uid_t)argument;
    default:
        return true;
    }
}

int darwin_sysctl_procs(int selector, const int *name, u_int length, darwin_sysctl_request *request) {
    if (length != 1 && !(length == 0 && selector == KERN_PROC_ALL)) {
        return EINVAL;
    }
    switch (selector) {
    case KERN_PROC_ALL:
    case KERN_PROC_PID:
    case KERN_PROC_PGRP:
    case KERN_PROC_TTY:
    case KERN_PROC_UID:
    case KERN_PROC_RUID:
        break;
    default:
        return ENOTSUP;
    }
    int argument = length == 0 ? 0 : name[0];
    darwin_container *container = current_container();
    pthread_mutex_lock(&container->lock);
    size_t capacity = 0;
    for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
        capacity++;
    }
    struct kinfo_proc *list = calloc(capacity == 0 ? 1 : capacity, sizeof(*list));
    size_t count = 0;
    for (int pass = 0; pass < 2; ++pass) {
        darwin_process_state state = pass == 0 ? DARWIN_PROCESS_RUNNING : DARWIN_PROCESS_ZOMBIE;
        for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
            if (process->state != state) {
                continue;
            }
            darwin_procdesc desc;
            darwin_procdesc_fill_locked(process, &desc);
            if (kinfo_selected(&desc, selector, argument)) {
                kinfo_fill(&desc, &list[count++]);
            }
        }
    }
    pthread_mutex_unlock(&container->lock);
    size_t needed = count * sizeof(*list);
    int error = 0;
    if (request->old == nullptr) {
        request->index = needed + 5 * sizeof(*list);
    } else {
        size_t fitting = request->capacity / sizeof(*list);
        size_t copied = (fitting < count ? fitting : count) * sizeof(*list);
        memcpy(request->old, list, copied);
        request->index = copied;
        error = needed > copied ? ENOMEM : 0;
    }
    free(list);
    return error;
}

// MARK: - kern.procargs

int darwin_sysctl_procargs(const int *name, u_int length, bool with_argc, darwin_sysctl_request *request) {
    if (length < 1) {
        return EINVAL;
    }
    size_t buffer_size = request->old != nullptr ? request->capacity : 0;
    if (with_argc) {
        buffer_size -= sizeof(int);
    }
    if (request->old != nullptr && (buffer_size == 0 || buffer_size > ARGS_MAX)) {
        return EINVAL;
    }
    darwin_container *container = current_container();
    pthread_mutex_lock(&container->lock);
    darwin_process *process = darwin_procinfo_find_locked(container, name[0], false);
    darwin_exec_args *args = process == nullptr ? nullptr : darwin_exec_args_copy_locked(process);
    bool permitted = process != nullptr && darwin_procinfo_permitted(process);
    pthread_mutex_unlock(&container->lock);
    if (args == nullptr) {
        return EINVAL;
    }
    size_t size = args->size;
    if (request->old == nullptr) {
        size += with_argc ? sizeof(int) : PATH_MAX + 6 * sizeof(int);
        request->index = (size + sizeof(int) - 1) & ~(sizeof(int) - 1);
        free(args);
        return 0;
    }
    if (!permitted) {
        free(args);
        return EINVAL;
    }
    // Below the size of the strings, XNU returns their last bytes from a copy of whole pages whose tail it zeroes.
    char *data = args->strings;
    if (buffer_size < size) {
        size_t rounded = (buffer_size + vm_page_size - 1) & ~(vm_page_size - 1);
        data = args->strings + size - buffer_size;
        if (2 * buffer_size < rounded) {
            memset(data, 0, buffer_size);
        } else {
            memset(data + 2 * buffer_size - rounded, 0, rounded - buffer_size);
        }
        size = buffer_size;
    }
    char *out = request->old;
    if (with_argc) {
        memcpy(out, &args->argc, sizeof(int));
        memcpy(out + sizeof(int), data, size);
        request->index = size + sizeof(int);
        free(args);
        return 0;
    }
    memcpy(out, data, size);
    // KERN_PROCARGS appends the executable path again after a marker when the buffer has room.
    if (buffer_size > size) {
        size_t path_size = strnlen(data, size < PATH_MAX ? size : PATH_MAX);
        if (path_size < (size < PATH_MAX ? size : PATH_MAX) - 1) {
            path_size++;
        }
        size_t aligned = (path_size & (sizeof(int) - 1)) != 0 ? sizeof(int) - (path_size & (sizeof(int) - 1)) : 0;
        uintptr_t place = (uintptr_t)out + size;
        size_t skip = (place & (sizeof(int) - 1)) != 0 ? sizeof(int) - (place & (sizeof(int) - 1)) : 0;
        size_t extra = aligned + skip + path_size + 4 * sizeof(int);
        if ((buffer_size & ~(sizeof(int) - 1)) >= size + extra) {
            char *cursor = out + size + skip;
            const int marker[3] = {0, (int)0xBFFF0000, 0};
            memcpy(cursor, marker, sizeof(marker));
            cursor += sizeof(marker);
            memcpy(cursor, data, path_size);
            cursor += path_size;
            memset(cursor, 0, sizeof(int));
            size += extra;
        }
    }
    request->index = size;
    free(args);
    return 0;
}
