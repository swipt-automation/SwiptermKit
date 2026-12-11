#include "darwin_internal.h"
#include "darwin_libc.h"

#include <mach/mach_init.h>
#include <mach/mach.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <ulimit.h>
#include <unistd.h>

// MARK: - Process table

// A child of `parent`, or with `parent` nullptr a process the host spawns as `cred`, which it takes.
static darwin_process *process_create(darwin_container *container, darwin_process *parent, darwin_cred *cred) {
    darwin_process *process = calloc(1, sizeof(*process));
    process->container = container;
    process->fds = calloc(DARWIN_MAX_FDS, sizeof(darwin_file *));
    process->fd_flags = calloc(DARWIN_MAX_FDS, 1);
    pthread_mutex_init(&process->sync_lock, nullptr);
    pthread_mutex_init(&process->fd_lock, nullptr);
    darwin_fs_process_init(process, parent, cred);
    process->reaper = darwin_thread_reaper_create(process);
    if (parent != nullptr) {
        process->signals = parent->signals;
    } else {
        for (int index = 0; index < NSIG; ++index) {
            process->signals.actions[index].sa_handler = SIG_DFL;
        }
    }
    pthread_mutex_lock(&container->lock);
    process->pid = container->next_pid++;
    process->serial = darwin_process_serial_next();
    if (parent != nullptr) {
        process->ppid = parent->pid;
        process->pgid = parent->pgid;
        process->sid = parent->sid;
    } else {
        process->pgid = process->pid;
        process->sid = process->pid;
    }
    process->next = container->processes;
    container->processes = process;
    container->live_processes++;
    pthread_mutex_unlock(&container->lock);
    gettimeofday(&process->start_time, nullptr);
    if (parent != nullptr) {
        darwin_process_set_command_line(process, parent->name, parent->command_line);
    }
    return process;
}

static void process_free_locked(darwin_container *container, darwin_process *process) {
    for (darwin_process **link = &container->processes; *link != nullptr; link = &(*link)->next) {
        if (*link == process) {
            *link = process->next;
            break;
        }
    }
    if (process->reaper != nullptr) {
        darwin_thread_free(process->reaper);
    }
    darwin_semaphores_free(process);
    darwin_ports_free(process);
    darwin_fs_process_free(process);
    pthread_mutex_destroy(&process->sync_lock);
    pthread_mutex_destroy(&process->fd_lock);
    free(process->fds);
    free(process->fd_flags);
    free(process->command_line);
    free(process);
    darwin_reapers_retry_locked(container);
}

darwin_process *darwin_process_find_locked(darwin_container *container, pid_t pid) {
    for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
        if (process->pid == pid && process->state == DARWIN_PROCESS_RUNNING) {
            return process;
        }
    }
    return nullptr;
}

size_t darwin_process_ancestor_domains(darwin_process *process, darwin_domain **domains, size_t capacity) {
    darwin_container *container = process->container;
    size_t count = 0;
    pthread_mutex_lock(&container->lock);
    for (darwin_process *ancestor = darwin_process_find_locked(container, process->ppid);
         ancestor != nullptr && count < capacity; ancestor = darwin_process_find_locked(container, ancestor->ppid)) {
        domains[count++] = ancestor->domain;
    }
    pthread_mutex_unlock(&container->lock);
    return count;
}

// Removes a process that never ran.
static void process_abandon(darwin_process *process) {
    darwin_container *container = process->container;
    darwin_fs_process_exit(process);
    pthread_mutex_lock(&container->lock);
    container->live_processes--;
    process->state = DARWIN_PROCESS_ZOMBIE;
    darwin_session_exit_locked(process);
    process_free_locked(container, process);
    pthread_mutex_unlock(&container->lock);
}

// MARK: - Exit

static void reparent_children_locked(darwin_container *container, darwin_process *process) {
    for (darwin_process *child = container->processes; child != nullptr;) {
        darwin_process *next = child->next;
        if (child->ppid == process->pid && child != process) {
            child->ppid = 0;
            if (child->state == DARWIN_PROCESS_ZOMBIE && !child->host_child) {
                process_free_locked(container, child);
            }
        }
        child = next;
    }
}

// Ends the program the process runs for the host threads that run its callbacks: contexts that name it no longer
// reach it, and its queues and Foundation state go away once its other threads ended.
static void process_retire_program(darwin_process *process) {
    darwin_container *container = process->container;
    pthread_mutex_lock(&container->lock);
    process->serial = darwin_process_serial_next();
    pthread_mutex_unlock(&container->lock);
}

void objc_autoreleasePoolPop(void *token);

// The token of the outermost autorelease pool of a thread in libobjc (EMPTY_POOL_PLACEHOLDER): popping it pops every
// pool of the thread.
static void *const all_autorelease_pools = (void *)1;

static void process_release_program(darwin_process *process, bool exiting) {
    darwin_xpc_program_end(process, exiting);
    darwin_dispatch_process_exit(process);
    darwin_foundation_process_exit(process);
    darwin_objc_process_exit(process);
}

void darwin_process_finish(darwin_thread *thread, int status) {
    if (thread->exit_point != nullptr && darwin_process_reduce_elsewhere(thread, status)) {
        darwin_thread_exit();
    }
    darwin_thread_drop_held(thread);
    darwin_process *process = thread->process;
    darwin_container *container = process->container;
    process_retire_program(process);
    if (!darwin_process_reduce(thread)) {
        darwin_thread_exit();
    }
    // The objects in the autorelease pools of the thread go with the program, before the host thread outlives it.
    objc_autoreleasePoolPop(all_autorelease_pools);
    process_release_program(process, true);
    darwin_fs_process_exit(process);
    darwin_domain *domain = process->domain;
    pthread_mutex_lock(&domain->lock);
    darwin_thread_charge_locked(thread);
    darwin_thread_unlink_locked(thread);
    pthread_cond_broadcast(&domain->cond);
    pthread_mutex_unlock(&domain->lock);
    pthread_mutex_lock(&container->lock);
    process->domain = nullptr;
    pthread_mutex_unlock(&container->lock);
    darwin_domain_leave(domain, process);
    darwin_process_zombify(process, status);
    darwin_thread_retire(thread);
}

void darwin_process_zombify(darwin_process *process, int status) {
    darwin_container *container = process->container;
    pthread_mutex_lock(&container->lock);
    process->state = DARWIN_PROCESS_ZOMBIE;
    process->status = status;
    process->alarm_deadline = 0;
    darwin_event_exit_locked(process);
    darwin_dispatch_exit_locked(process);
    container->live_processes--;
    darwin_session_exit_locked(process);
    reparent_children_locked(container, process);
    darwin_process *parent = process->ppid == 0 ? nullptr : darwin_process_find_locked(container, process->ppid);
    void (*exit_callback)(void *, void *, int) = nullptr;
    void *callback_context = container->callbacks.context;
    void *process_context = process->host_context;
    if (parent != nullptr) {
        const struct sigaction *action = &parent->signals.actions[SIGCHLD];
        if (action->sa_handler == SIG_IGN || (action->sa_flags & SA_NOCLDWAIT) != 0) {
            process_free_locked(container, process);
        } else {
            darwin_signal_post_locked(parent, nullptr, SIGCHLD);
        }
    } else if (!process->host_child) {
        process_free_locked(container, process);
    } else if (process_context != nullptr) {
        exit_callback = container->callbacks.process_exit;
        process_free_locked(container, process);
    }
    pthread_cond_broadcast(&container->cond);
    pthread_mutex_unlock(&container->lock);
    if (exit_callback != nullptr) {
        exit_callback(callback_context, process_context, status);
    }
}

static void finish_on_host_stack(void *argument) {
    int status = *(int *)argument;
    darwin_process_finish(darwin_thread_current(), status);
}

void darwin_process_exit(int status) {
    int wait_status = (status & 0xFF) << 8;
    darwin_call_on_host_stack(finish_on_host_stack, &wait_status);
    __builtin_unreachable();
}

void darwin_process_terminate(int signal, const char *message) {
    if (message != nullptr) {
        darwin_log("%s\n", message);
    }
    int wait_status = signal & 0x7F;
    darwin_call_on_host_stack(finish_on_host_stack, &wait_status);
    __builtin_unreachable();
}

[[noreturn]] void shim__exit(int status) {
    darwin_process_exit(status);
}
DARWIN_SHIM(_exit)

[[noreturn]] void shim_exit(int status) {
    darwin_libc_exit();
    darwin_process_exit(status);
}
DARWIN_SHIM(exit)

[[noreturn]] void shim_abort(void) {
    darwin_thread *thread = darwin_thread_current();
    darwin_process *process = thread->process;
    sigdelset(&thread->mask, SIGABRT);
    if (process->signals.actions[SIGABRT].sa_handler != SIG_DFL &&
        process->signals.actions[SIGABRT].sa_handler != SIG_IGN) {
        atomic_fetch_or_explicit(&thread->pending, 1ULL << SIGABRT, memory_order_release);
        darwin_signals_deliver();
    }
    darwin_process_terminate(SIGABRT, nullptr);
}
DARWIN_SHIM(abort)

// MARK: - Wait

typedef struct {
    darwin_thread *thread;
    pid_t pid;
    int options;
    pid_t result;
    int status;
    int error;
    darwin_cpu_time usage;
} wait_request;

static bool wait_matches(darwin_process *parent, darwin_process *child, pid_t pid) {
    if (child->ppid != parent->pid || child == parent) {
        return false;
    }
    return pid == -1 ? true : pid > 0 ? child->pid == pid : pid == 0 ? child->pgid == parent->pgid
                                                                       : child->pgid == -pid;
}

static bool wait_poll_locked(wait_request *request) {
    darwin_process *process = request->thread->process;
    darwin_container *container = process->container;
    bool any = false;
    bool keep = (request->options & WNOWAIT) != 0;
    for (darwin_process *child = container->processes; child != nullptr; child = child->next) {
        if (!wait_matches(process, child, request->pid)) {
            continue;
        }
        any = true;
        if (child->state == DARWIN_PROCESS_ZOMBIE) {
            if ((request->options & WEXITED) == 0) {
                continue;
            }
            request->result = child->pid;
            request->status = child->status;
            request->usage = (darwin_cpu_time){
                .user = child->exited_time.user + child->children_time.user,
                .system = child->exited_time.system + child->children_time.system,
            };
            if (!keep) {
                process->children_time.user += request->usage.user;
                process->children_time.system += request->usage.system;
                process_free_locked(container, child);
            }
            return true;
        }
        if ((request->options & (WUNTRACED | WSTOPPED)) != 0 && child->stopped && !child->stop_reported) {
            child->stop_reported = !keep;
            request->result = child->pid;
            request->status = (child->stop_signal << 8) | 0x7F;
            return true;
        }
        if ((request->options & WCONTINUED) != 0 && child->continued) {
            child->continued = keep;
            request->result = child->pid;
            request->status = (SIGCONT << 8) | 0x7F;
            return true;
        }
    }
    if (!any) {
        request->result = -1;
        request->error = ECHILD;
        return true;
    }
    return false;
}

static bool wait_blocking(void *argument) {
    wait_request *request = argument;
    darwin_container *container = request->thread->process->container;
    pthread_mutex_lock(&container->lock);
    bool done = false;
    while (!(done = wait_poll_locked(request)) && !darwin_signal_interrupts(request->thread)) {
        pthread_cond_wait(&container->cond, &container->lock);
    }
    pthread_mutex_unlock(&container->lock);
    return done;
}

static void rusage_fill(struct rusage *usage, darwin_cpu_time time) {
    memset(usage, 0, sizeof(*usage));
    usage->ru_utime = (struct timeval){.tv_sec = (time_t)(time.user / 1000000000),
                                       .tv_usec = (suseconds_t)(time.user % 1000000000 / 1000)};
    usage->ru_stime = (struct timeval){.tv_sec = (time_t)(time.system / 1000000000),
                                       .tv_usec = (suseconds_t)(time.system % 1000000000 / 1000)};
}

static pid_t process_wait(pid_t pid, int *status, int options, struct rusage *usage) {
    darwin_thread *thread = darwin_thread_current();
    darwin_container *container = thread->process->container;
    for (;;) {
        wait_request request = {.thread = thread, .pid = pid, .options = options};
        pthread_mutex_lock(&container->lock);
        bool done = wait_poll_locked(&request);
        pthread_mutex_unlock(&container->lock);
        if (!done && (options & WNOHANG) != 0) {
            return 0;
        }
        if (!done) {
            done = darwin_block(wait_blocking, &request, sizeof(request));
        }
        if (done) {
            if (request.result < 0) {
                errno = request.error;
                return -1;
            }
            if (status != nullptr) {
                *status = request.status;
            }
            if (usage != nullptr) {
                rusage_fill(usage, request.usage);
            }
            darwin_signals_deliver();
            return request.result;
        }
        if (darwin_signal_interrupts(thread) && !darwin_signals_deliver()) {
            errno = EINTR;
            return -1;
        }
    }
}

pid_t shim_waitpid(pid_t pid, int *status, int options) {
    return process_wait(pid, status, options | WEXITED, nullptr);
}
DARWIN_SHIM(waitpid)

pid_t shim_wait(int *status) {
    return process_wait(-1, status, WEXITED, nullptr);
}
DARWIN_SHIM(wait)

pid_t shim_wait3(int *status, int options, struct rusage *usage) {
    return process_wait(-1, status, options | WEXITED, usage);
}
DARWIN_SHIM(wait3)

pid_t shim_wait4(pid_t pid, int *status, int options, struct rusage *usage) {
    return process_wait(pid, status, options | WEXITED, usage);
}
DARWIN_SHIM(wait4)

int shim_getrusage(int who, struct rusage *usage) {
    darwin_process *process = darwin_process_current();
    darwin_cpu_time time;
    if (who == RUSAGE_SELF) {
        time = darwin_process_cpu_time(process);
    } else if (who == RUSAGE_CHILDREN) {
        pthread_mutex_lock(&process->container->lock);
        time = process->children_time;
        pthread_mutex_unlock(&process->container->lock);
    } else {
        errno = EINVAL;
        return -1;
    }
    rusage_fill(usage, time);
    return 0;
}
DARWIN_SHIM(getrusage)

clock_t shim_times(struct tms *buffer) {
    clock_t elapsed = times(buffer);
    if (elapsed == (clock_t)-1) {
        return elapsed;
    }
    darwin_process *process = darwin_process_current();
    darwin_cpu_time self = darwin_process_cpu_time(process);
    pthread_mutex_lock(&process->container->lock);
    darwin_cpu_time children = process->children_time;
    pthread_mutex_unlock(&process->container->lock);
    uint64_t tick = 1000000000 / CLK_TCK;
    *buffer = (struct tms){
        .tms_utime = (clock_t)(self.user / tick),
        .tms_stime = (clock_t)(self.system / tick),
        .tms_cutime = (clock_t)(children.user / tick),
        .tms_cstime = (clock_t)(children.system / tick),
    };
    return elapsed;
}
DARWIN_SHIM(times)

clock_t shim_clock(void) {
    darwin_cpu_time time = darwin_process_cpu_time(darwin_process_current());
    return (clock_t)((time.user + time.system) / (1000000000 / CLOCKS_PER_SEC));
}
DARWIN_SHIM(clock)

int shim_clock_gettime(clockid_t clock, struct timespec *time) {
    if (clock != CLOCK_PROCESS_CPUTIME_ID) {
        return clock_gettime(clock, time);
    }
    darwin_cpu_time cpu = darwin_process_cpu_time(darwin_process_current());
    uint64_t total = cpu.user + cpu.system;
    *time = (struct timespec){.tv_sec = (time_t)(total / 1000000000), .tv_nsec = (long)(total % 1000000000)};
    return 0;
}
DARWIN_SHIM(clock_gettime)

uint64_t shim_clock_gettime_nsec_np(clockid_t clock) {
    if (clock != CLOCK_PROCESS_CPUTIME_ID) {
        return clock_gettime_nsec_np(clock);
    }
    darwin_cpu_time cpu = darwin_process_cpu_time(darwin_process_current());
    return cpu.user + cpu.system;
}
DARWIN_SHIM(clock_gettime_nsec_np)

int shim_waitid(idtype_t type, id_t id, siginfo_t *info, int options) {
    if ((options & (WEXITED | WSTOPPED | WCONTINUED)) == 0 || (type != P_ALL && type != P_PID && type != P_PGID)) {
        errno = EINVAL;
        return -1;
    }
    int status = 0;
    pid_t pid = process_wait(type == P_ALL ? -1 : type == P_PID ? (pid_t)id : -(pid_t)id, &status, options, nullptr);
    if (pid < 0) {
        return -1;
    }
    *info = (siginfo_t){};
    if (pid == 0) {
        return 0;
    }
    info->si_signo = SIGCHLD;
    info->si_pid = pid;
    info->si_uid = darwin_cred_current()->ruid;
    if (WIFEXITED(status)) {
        info->si_code = CLD_EXITED;
        info->si_status = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        info->si_code = WCOREDUMP(status) ? CLD_DUMPED : CLD_KILLED;
        info->si_status = WTERMSIG(status);
    } else {
        info->si_code = WIFCONTINUED(status) ? CLD_CONTINUED : CLD_STOPPED;
        info->si_status = WSTOPSIG(status);
    }
    return 0;
}
DARWIN_SHIM(waitid)

// MARK: - Process start

typedef struct {
    darwin_domain *domain;
    int argc;
    char **argv;
    char **envp;
    char **apple;
    uintptr_t stack;
    // A host command runs instead of a guest executable.
    darwin_invocation *invocation;
    // The credentials the process takes on, or nullptr when they stay.
    darwin_cred *cred;
} start_image;

static void guest_start(int argc, char **argv, char **envp, char **apple) {
    darwin_domain *domain = darwin_domain_current();
    darwin_run_initializers(domain, argc, argv, envp, apple);
    void *main_function =
        darwin_guest_function((const void *)(domain->main_image->base + domain->main_image->entry_offset));
    shim_exit(DARWIN_GUEST_CALL(int (*)(void *, int, char **, char **, char **))(main_function, argc, argv, envp, apple));
}

static char **copy_strings(darwin_domain *domain, char *const *strings, size_t extra_front, size_t *count_out) {
    size_t count = 0;
    while (strings != nullptr && strings[count] != nullptr) {
        count++;
    }
    char **copy = darwin_heap_alloc(domain, (count + extra_front + 1) * sizeof(char *), 16);
    for (size_t index = 0; index < count; ++index) {
        size_t length = strlen(strings[index]) + 1;
        copy[extra_front + index] = darwin_heap_alloc(domain, length, 1);
        memcpy(copy[extra_front + index], strings[index], length);
    }
    copy[extra_front + count] = nullptr;
    if (count_out != nullptr) {
        *count_out = count;
    }
    return copy;
}

static char *heap_string(darwin_domain *domain, const char *string) {
    size_t length = strlen(string) + 1;
    char *copy = darwin_heap_alloc(domain, length, 1);
    memcpy(copy, string, length);
    return copy;
}

static int read_shebang(const darwin_node *node, char *interpreter, size_t size, char **argument) {
    int fd = darwin_node_open_host(node, O_RDONLY);
    if (fd < 0) {
        return errno;
    }
    char buffer[DARWIN_PATH_MAX];
    ssize_t length = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (length < 2 || buffer[0] != '#' || buffer[1] != '!') {
        return -1;
    }
    buffer[length] = '\0';
    char *line = buffer + 2;
    char *newline = strchr(line, '\n');
    if (newline != nullptr) {
        *newline = '\0';
    }
    while (*line == ' ' || *line == '\t') {
        line++;
    }
    char *end = line;
    while (*end != '\0' && *end != ' ' && *end != '\t') {
        end++;
    }
    *argument = nullptr;
    if (*end != '\0') {
        *end++ = '\0';
        while (*end == ' ' || *end == '\t') {
            end++;
        }
        size_t trailing = strlen(end);
        while (trailing > 0 && (end[trailing - 1] == ' ' || end[trailing - 1] == '\t' || end[trailing - 1] == '\r')) {
            end[--trailing] = '\0';
        }
        if (*end != '\0') {
            *argument = strdup(end);
        }
    }
    snprintf(interpreter, size, "%s", line);
    return 0;
}

// Loads `path` into a new domain and prepares the initial arguments. Runs on the thread that will own the process
// or on the parent thread for spawn; strings in `argv` and `envp` may live in the caller's domain.
// Checks that `process` may execute the node at `path`, giving its guest attributes with the set-ID bits that apply.
static int exec_check(darwin_process *process, const char *path, const darwin_node *node, darwin_attr *attr,
                      char **error_message) {
    struct stat info;
    if (darwin_node_stat(process, node, &info) != 0) {
        int error = errno;
        darwin_set_error(error_message, "%s: %s", path, strerror(error));
        return error;
    }
    if (!S_ISREG(info.st_mode) || darwin_node_access(process, node, X_OK, true) != 0) {
        darwin_set_error(error_message, "%s: permission denied", path);
        return EACCES;
    }
    *attr = (darwin_attr){.uid = info.st_uid, .gid = info.st_gid, .mode = info.st_mode};
    if (node->kind != DARWIN_NODE_HOST || (node->mount->options.flags & MNT_NOSUID) != 0) {
        attr->mode &= ~(S_ISUID | S_ISGID);
    }
    return 0;
}

// Loads `path` into a new domain and prepares the initial arguments. Runs on the thread that will own the process
// or on the parent thread for spawn; strings in `argv` and `envp` may live in the caller's domain.
static int process_load(darwin_process *process, const char *path, char *const argv[], char *const envp[],
                        start_image *out, char **error_message) {
    darwin_node node;
    if (!darwin_node_resolve_at(process, AT_FDCWD, path, true, &node)) {
        int error = errno;
        darwin_set_error(error_message, "%s: %s", path, strerror(error));
        return error;
    }
    darwin_attr attr;
    int checked = exec_check(process, path, &node, &attr, error_message);
    if (checked != 0) {
        return checked;
    }
    char guest[DARWIN_PATH_MAX];
    snprintf(guest, sizeof(guest), "%s", node.guest[0] == '\0' ? "/" : node.guest);
    out->invocation = darwin_invocation_create(process->container, guest, argv, envp);
    if (out->invocation != nullptr) {
        darwin_process_set_command_line(process, guest, argv);
        out->cred = darwin_cred_exec(darwin_process_cred(process), &attr);
        return 0;
    }
    char interpreter[DARWIN_PATH_MAX];
    char *interpreter_argument = nullptr;
    char *const *arguments = argv;
    char **rewritten = nullptr;
    int shebang = node.kind == DARWIN_NODE_HOST ? read_shebang(&node, interpreter, sizeof(interpreter), &interpreter_argument) : -1;
    if (shebang == 0) {
        size_t count = 0;
        while (argv != nullptr && argv[count] != nullptr) {
            count++;
        }
        rewritten = calloc(count + 4, sizeof(char *));
        size_t index = 0;
        rewritten[index++] = interpreter;
        if (interpreter_argument != nullptr) {
            rewritten[index++] = interpreter_argument;
        }
        rewritten[index++] = (char *)path;
        for (size_t argument = 1; argument < count; ++argument) {
            rewritten[index++] = argv[argument];
        }
        arguments = rewritten;
        // Set-ID bits of scripts have no effect.
        int error = darwin_node_resolve_at(process, AT_FDCWD, interpreter, true, &node)
                        ? exec_check(process, interpreter, &node, &attr, error_message)
                        : errno;
        if (error != 0) {
            if (error_message != nullptr && *error_message == nullptr) {
                darwin_set_error(error_message, "%s: %s", interpreter, strerror(error));
            }
            free(rewritten);
            free(interpreter_argument);
            return error;
        }
        snprintf(guest, sizeof(guest), "%s", node.guest);
        out->invocation = darwin_invocation_create(process->container, guest, arguments, envp);
        if (out->invocation != nullptr) {
            darwin_process_set_command_line(process, guest, arguments);
            out->cred = darwin_cred_exec(darwin_process_cred(process), &attr);
            free(rewritten);
            free(interpreter_argument);
            return 0;
        }
    }
    darwin_domain *domain = darwin_domain_create(process->container, error_message);
    if (domain == nullptr) {
        free(rewritten);
        free(interpreter_argument);
        return ENOMEM;
    }
    domain->members = 1;
    domain->owner = process;
    int error = 0;
    if (darwin_load_executable(domain, guest, error_message) == nullptr) {
        error = ENOEXEC;
    } else {
        size_t argc = 0;
        out->domain = domain;
        out->argv = copy_strings(domain, arguments, 0, &argc);
        out->argc = (int)argc;
        out->envp = copy_strings(domain, envp, 0, nullptr);
        char apple[DARWIN_PATH_MAX + 16];
        snprintf(apple, sizeof(apple), "executable_path=%s", guest);
        out->apple = darwin_heap_alloc(domain, 2 * sizeof(char *), 16);
        out->apple[0] = heap_string(domain, apple);
        out->apple[1] = nullptr;
        darwin_libc_init(domain, guest, out->argc, out->argv, out->envp);
        uint8_t *stack = darwin_pages_alloc(domain, DARWIN_MAIN_STACK_SIZE);
        if (stack == nullptr) {
            error = ENOMEM;
        } else {
            mprotect(stack, DARWIN_PAGE_SIZE, PROT_NONE);
            out->stack = (uintptr_t)stack + DARWIN_MAIN_STACK_SIZE;
        }
    }
    if (error == 0) {
        darwin_process_set_command_line(process, guest, arguments);
        out->cred = darwin_cred_exec(darwin_process_cred(process), &attr);
    }
    free(rewritten);
    free(interpreter_argument);
    if (error != 0) {
        darwin_domain_discard(domain);
        return error;
    }
    return 0;
}

[[noreturn]] static void process_enter(darwin_thread *thread, const start_image *image) {
    thread->stack_pages = (void *)(image->stack - DARWIN_MAIN_STACK_SIZE);
    thread->stack_pages_size = DARWIN_MAIN_STACK_SIZE;
    thread->stack_top = image->stack;
    thread->stack_size = DARWIN_MAIN_STACK_SIZE - DARWIN_PAGE_SIZE;
    thread->tlv_table = nullptr;
    thread->tlv_capacity = 0;
    free(thread->specifics);
    thread->specifics = nullptr;
    thread->specific_capacity = 0;
    thread->tlv_exit_count = 0;
    thread->shadow = (darwin_shadow){0};
    // The main run loop of a Mac process is never empty: the main queue drains in it from the start.
    darwin_dispatch_main_queue(thread->process);
    darwin_enter_guest((uintptr_t)guest_start, (uint64_t)image->argc, (uint64_t)image->argv, (uint64_t)image->envp,
                       (uint64_t)image->apple, image->stack);
}

static void spawn_entry(darwin_thread *thread, void *argument) {
    start_image image = *(start_image *)argument;
    free(argument);
    process_enter(thread, &image);
}

static int process_spawn(darwin_process *process, const char *path, char *const argv[], char *const envp[],
                         const sigset_t *mask, char **error_message) {
    start_image *image = calloc(1, sizeof(*image));
    int error = process_load(process, path, argv, envp, image, error_message);
    if (error != 0) {
        free(image);
        return error;
    }
    if (image->cred != nullptr) {
        darwin_process_set_cred(process, image->cred);
    }
    if (image->invocation != nullptr) {
        darwin_invocation_start(image->invocation, process);
        free(image);
        return 0;
    }
    darwin_container *container = process->container;
    darwin_domain *domain = image->domain;
    pthread_mutex_lock(&container->lock);
    process->domain = domain;
    pthread_mutex_unlock(&container->lock);
    pthread_mutex_lock(&domain->lock);
    darwin_thread *thread = darwin_thread_create_locked(process);
    process->main_thread = thread;
    pthread_mutex_unlock(&domain->lock);
    if (mask != nullptr) {
        thread->mask = *mask;
    }
    if (!darwin_thread_launch(thread, spawn_entry, image)) {
        pthread_mutex_lock(&domain->lock);
        darwin_thread_unlink_locked(thread);
        pthread_mutex_unlock(&domain->lock);
        darwin_thread_free(thread);
        pthread_mutex_lock(&container->lock);
        process->domain = nullptr;
        process->main_thread = nullptr;
        pthread_mutex_unlock(&container->lock);
        darwin_domain_leave(domain, process);
        free(image);
        return EAGAIN;
    }
    return 0;
}

// process_spawn for posix_spawn(2), which like execve(2) reports why an image does not load.
static int spawn_load(darwin_process *process, const char *path, char *const argv[], char *const envp[],
                      const sigset_t *mask) {
    char *error_message = nullptr;
    int error = process_spawn(process, path, argv, envp, mask, &error_message);
    if (error == ENOEXEC && error_message != nullptr) {
        darwin_log("darwin: %s\n", error_message);
    }
    free(error_message);
    return error;
}

// MARK: - exec

typedef struct {
    darwin_thread *thread;
    start_image image;
} exec_request;

static void exec_on_host_stack(void *argument) {
    // The request lives on the guest stack, which leaving the domain unmaps.
    exec_request request = *(exec_request *)argument;
    darwin_thread *thread = request.thread;
    darwin_process *process = thread->process;
    darwin_container *container = process->container;
    process_retire_program(process);
    if (!darwin_process_reduce(thread)) {
        if (request.image.invocation != nullptr) {
            darwin_invocation_discard(request.image.invocation);
        } else {
            darwin_domain_discard(request.image.domain);
        }
        if (request.image.cred != nullptr) {
            darwin_cred_release(request.image.cred);
        }
        darwin_thread_exit();
    }
    process_release_program(process, false);
    darwin_fs_process_exec(process, request.image.cred);
    darwin_signals_reset_on_exec(process);
    thread->altstack = (darwin_altstack){};
    darwin_run_release(thread);
    darwin_domain *old = process->domain;
    if (request.image.invocation != nullptr) {
        pthread_mutex_lock(&old->lock);
        darwin_thread_charge_locked(thread);
        darwin_thread_unlink_locked(thread);
        pthread_cond_broadcast(&old->cond);
        pthread_mutex_unlock(&old->lock);
        pthread_mutex_lock(&container->lock);
        process->domain = nullptr;
        process->main_thread = nullptr;
        pthread_mutex_unlock(&container->lock);
        darwin_domain_leave(old, process);
        darwin_invocation_start(request.image.invocation, process);
        darwin_thread_retire(thread);
    }
    pthread_mutex_lock(&container->lock);
    process->domain = request.image.domain;
    process->main_thread = thread;
    pthread_mutex_unlock(&container->lock);
    darwin_domain_leave(old, process);
    darwin_domain *domain = process->domain;
    pthread_mutex_lock(&domain->lock);
    thread->running = true;
    process->running++;
    pthread_mutex_unlock(&domain->lock);
    process_enter(thread, &request.image);
}

int darwin_exec(const char *path, char *const argv[], char *const envp[]) {
    darwin_thread *thread = darwin_thread_current();
    exec_request request = {.thread = thread};
    char *error_message = nullptr;
    int error = process_load(thread->process, path, argv, envp, &request.image, &error_message);
    if (error != 0) {
        if (error == ENOEXEC && error_message != nullptr) {
            darwin_log("darwin: %s\n", error_message);
        }
        free(error_message);
        errno = error;
        return -1;
    }
    free(error_message);
    darwin_call_on_host_stack(exec_on_host_stack, &request);
    __builtin_unreachable();
}

int shim_execve(const char *path, char *const argv[], char *const envp[]) {
    return darwin_exec(path, argv, envp);
}
DARWIN_SHIM(execve)

int shim_execv(const char *path, char *const argv[]) {
    return darwin_exec(path, argv, darwin_libc_current()->environ);
}
DARWIN_SHIM(execv)

static int exec_search(const char *file, char *const argv[], char *const envp[]) {
    if (strchr(file, '/') != nullptr) {
        return darwin_exec(file, argv, envp);
    }
    const char *path = darwin_getenv("PATH");
    if (path == nullptr) {
        path = "/usr/bin:/bin";
    }
    int last_error = ENOENT;
    while (*path != '\0') {
        const char *end = strchr(path, ':');
        size_t length = end == nullptr ? strlen(path) : (size_t)(end - path);
        char candidate[DARWIN_PATH_MAX];
        snprintf(candidate, sizeof(candidate), "%.*s%s%s", (int)length, path, length == 0 ? "" : "/", file);
        darwin_exec(candidate, argv, envp);
        if (errno != ENOENT && errno != ENOTDIR) {
            last_error = errno;
        }
        path += length;
        if (*path == ':') {
            path++;
        }
    }
    errno = last_error;
    return -1;
}

int shim_execvp(const char *file, char *const argv[]) {
    return exec_search(file, argv, darwin_libc_current()->environ);
}
DARWIN_SHIM(execvp)

int shim_execvP(const char *file, const char *search_path, char *const argv[]) {
    (void)search_path;
    return exec_search(file, argv, darwin_libc_current()->environ);
}
DARWIN_SHIM(execvP)

static char **collect_variadic(const char *first, va_list arguments, char ***envp) {
    size_t capacity = 8, count = 0;
    char **argv = malloc(capacity * sizeof(char *));
    argv[count++] = (char *)first;
    for (;;) {
        char *argument = va_arg(arguments, char *);
        if (count == capacity) {
            capacity *= 2;
            argv = realloc(argv, capacity * sizeof(char *));
        }
        argv[count++] = argument;
        if (argument == nullptr) {
            break;
        }
    }
    if (envp != nullptr) {
        *envp = va_arg(arguments, char **);
    }
    return argv;
}

int shim_execl(const char *path, const char *argument, ...) {
    va_list arguments;
    va_start(arguments, argument);
    char **argv = collect_variadic(argument, arguments, nullptr);
    va_end(arguments);
    darwin_exec(path, argv, darwin_libc_current()->environ);
    free(argv);
    return -1;
}
DARWIN_SHIM(execl)

int shim_execle(const char *path, const char *argument, ...) {
    va_list arguments;
    va_start(arguments, argument);
    char **envp = nullptr;
    char **argv = collect_variadic(argument, arguments, &envp);
    va_end(arguments);
    darwin_exec(path, argv, envp);
    free(argv);
    return -1;
}
DARWIN_SHIM(execle)

int shim_execlp(const char *file, const char *argument, ...) {
    va_list arguments;
    va_start(arguments, argument);
    char **argv = collect_variadic(argument, arguments, nullptr);
    va_end(arguments);
    exec_search(file, argv, darwin_libc_current()->environ);
    free(argv);
    return -1;
}
DARWIN_SHIM(execlp)

// MARK: - fork

typedef struct {
    darwin_thread *thread;
    darwin_process *child;
    darwin_context context;
    int error;
} fork_request;

static void fork_child_entry(darwin_thread *thread, void *argument) {
    (void)thread;
    darwin_context context = *(darwin_context *)argument;
    free(argument);
    darwin_context_resume(&context, 0);
}

static void fork_on_host_stack(void *argument) {
    // The request lives on the guest stack, which becomes the child's once the snapshot is taken.
    fork_request request = *(fork_request *)argument;
    darwin_thread *thread = request.thread;
    darwin_process *parent = thread->process;
    darwin_process *child = request.child;
    darwin_domain *domain = parent->domain;
    darwin_process_freeze(thread);
    pthread_mutex_lock(&domain->lock);
    char *error_message = nullptr;
    if (!darwin_domain_snapshot_locked(parent, child, &error_message)) {
        pthread_mutex_unlock(&domain->lock);
        darwin_process_thaw(thread);
        darwin_log("darwin: fork: %s\n", error_message);
        free(error_message);
        ((fork_request *)argument)->error = ENOMEM;
        return;
    }
    darwin_thread *child_thread = darwin_thread_fork_locked(thread, child);
    thread->running = false;
    parent->running--;
    pthread_mutex_unlock(&domain->lock);
    darwin_process_thaw(thread);
    darwin_context *context = malloc(sizeof(*context));
    *context = request.context;
    int error = 0;
    if (!darwin_thread_launch(child_thread, fork_child_entry, context)) {
        free(context);
        error = EAGAIN;
        pthread_mutex_lock(&domain->lock);
        darwin_thread_unlink_locked(child_thread);
        pthread_mutex_unlock(&domain->lock);
        darwin_thread_free(child_thread);
        pthread_mutex_lock(&parent->container->lock);
        child->domain = nullptr;
        pthread_mutex_unlock(&parent->container->lock);
        darwin_domain_leave(domain, child);
    }
    if (!darwin_run_acquire(thread)) {
        darwin_thread_exit();
    }
    ((fork_request *)argument)->error = error;
}

pid_t darwin_fork_impl(const darwin_context *context) {
    darwin_thread *thread = darwin_thread_current();
    darwin_process *parent = thread->process;
    darwin_process *child = process_create(parent->container, parent, nullptr);
    fork_request request = {.thread = thread, .child = child, .context = *context};
    darwin_call_on_host_stack(fork_on_host_stack, &request);
    if (request.error != 0) {
        process_abandon(child);
        errno = request.error;
        return -1;
    }
    return child->pid;
}

pid_t shim_fork(void) {
    darwin_libc *libc = darwin_libc_current();
    for (size_t index = libc->atfork_count; index > 0; --index) {
        if (libc->atforks[index - 1].prepare != nullptr) {
            libc->atforks[index - 1].prepare();
        }
    }
    pid_t pid = darwin_fork_entry();
    libc = darwin_libc_current();
    for (size_t index = 0; index < libc->atfork_count; ++index) {
        void (*handler)(void) = pid == 0 ? libc->atforks[index].child : libc->atforks[index].parent;
        if (handler != nullptr) {
            handler();
        }
    }
    return pid;
}
DARWIN_SHIM(fork)

// MARK: - posix_spawn

typedef struct spawn_action {
    enum { ACTION_OPEN, ACTION_CLOSE, ACTION_DUP2, ACTION_INHERIT, ACTION_CHDIR, ACTION_FCHDIR } kind;
    int fd;
    int other;
    int flags;
    mode_t mode;
    char *path;
    struct spawn_action *next;
} spawn_action;

typedef struct {
    spawn_action *head;
    spawn_action **tail;
} spawn_actions;

typedef struct {
    short flags;
    pid_t pgroup;
    sigset_t mask;
    sigset_t defaults;
    qos_class_t qos;
} spawn_attributes;

static spawn_action *spawn_action_append(posix_spawn_file_actions_t *actions) {
    spawn_actions *list = *(spawn_actions **)actions;
    spawn_action *action = darwin_malloc(sizeof(*action));
    memset(action, 0, sizeof(*action));
    *list->tail = action;
    list->tail = &action->next;
    return action;
}

int shim_posix_spawn_file_actions_init(posix_spawn_file_actions_t *actions) {
    spawn_actions *list = darwin_malloc(sizeof(*list));
    list->head = nullptr;
    list->tail = &list->head;
    *(spawn_actions **)actions = list;
    return 0;
}
DARWIN_SHIM(posix_spawn_file_actions_init)

int shim_posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *actions) {
    spawn_actions *list = *(spawn_actions **)actions;
    for (spawn_action *action = list->head; action != nullptr;) {
        spawn_action *next = action->next;
        darwin_free(action->path);
        darwin_free(action);
        action = next;
    }
    darwin_free(list);
    return 0;
}
DARWIN_SHIM(posix_spawn_file_actions_destroy)

int shim_posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *actions, int fd, const char *path, int flags,
                                          mode_t mode) {
    spawn_action *action = spawn_action_append(actions);
    *action = (spawn_action){.kind = ACTION_OPEN, .fd = fd, .flags = flags, .mode = mode, .path = darwin_strdup(path)};
    return 0;
}
DARWIN_SHIM(posix_spawn_file_actions_addopen)

int shim_posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *actions, int fd) {
    spawn_action *action = spawn_action_append(actions);
    *action = (spawn_action){.kind = ACTION_CLOSE, .fd = fd};
    return 0;
}
DARWIN_SHIM(posix_spawn_file_actions_addclose)

int shim_posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *actions, int fd, int other) {
    spawn_action *action = spawn_action_append(actions);
    *action = (spawn_action){.kind = ACTION_DUP2, .fd = fd, .other = other};
    return 0;
}
DARWIN_SHIM(posix_spawn_file_actions_adddup2)

int shim_posix_spawn_file_actions_addinherit_np(posix_spawn_file_actions_t *actions, int fd) {
    spawn_action *action = spawn_action_append(actions);
    *action = (spawn_action){.kind = ACTION_INHERIT, .fd = fd};
    return 0;
}
DARWIN_SHIM(posix_spawn_file_actions_addinherit_np)

int shim_posix_spawn_file_actions_addchdir_np(posix_spawn_file_actions_t *actions, const char *path) {
    spawn_action *action = spawn_action_append(actions);
    *action = (spawn_action){.kind = ACTION_CHDIR, .path = darwin_strdup(path)};
    return 0;
}
DARWIN_SHIM(posix_spawn_file_actions_addchdir_np)
DARWIN_SHIM_AS(posix_spawn_file_actions_addchdir, shim_posix_spawn_file_actions_addchdir_np)

int shim_posix_spawn_file_actions_addfchdir_np(posix_spawn_file_actions_t *actions, int fd) {
    spawn_action *action = spawn_action_append(actions);
    *action = (spawn_action){.kind = ACTION_FCHDIR, .fd = fd};
    return 0;
}
DARWIN_SHIM(posix_spawn_file_actions_addfchdir_np)
DARWIN_SHIM_AS(posix_spawn_file_actions_addfchdir, shim_posix_spawn_file_actions_addfchdir_np)

int shim_posix_spawnattr_init(posix_spawnattr_t *attributes) {
    spawn_attributes *value = darwin_malloc(sizeof(*value));
    memset(value, 0, sizeof(*value));
    *(spawn_attributes **)attributes = value;
    return 0;
}
DARWIN_SHIM(posix_spawnattr_init)

int shim_posix_spawnattr_destroy(posix_spawnattr_t *attributes) {
    darwin_free(*(spawn_attributes **)attributes);
    return 0;
}
DARWIN_SHIM(posix_spawnattr_destroy)

int shim_posix_spawnattr_setflags(posix_spawnattr_t *attributes, short flags) {
    (*(spawn_attributes **)attributes)->flags = flags;
    return 0;
}
DARWIN_SHIM(posix_spawnattr_setflags)

int shim_posix_spawnattr_getflags(const posix_spawnattr_t *attributes, short *flags) {
    *flags = (*(spawn_attributes *const *)attributes)->flags;
    return 0;
}
DARWIN_SHIM(posix_spawnattr_getflags)

int shim_posix_spawnattr_setpgroup(posix_spawnattr_t *attributes, pid_t pgroup) {
    (*(spawn_attributes **)attributes)->pgroup = pgroup;
    return 0;
}
DARWIN_SHIM(posix_spawnattr_setpgroup)

int shim_posix_spawnattr_getpgroup(const posix_spawnattr_t *attributes, pid_t *pgroup) {
    *pgroup = (*(spawn_attributes *const *)attributes)->pgroup;
    return 0;
}
DARWIN_SHIM(posix_spawnattr_getpgroup)

int shim_posix_spawnattr_setsigmask(posix_spawnattr_t *attributes, const sigset_t *mask) {
    (*(spawn_attributes **)attributes)->mask = *mask;
    return 0;
}
DARWIN_SHIM(posix_spawnattr_setsigmask)

int shim_posix_spawnattr_getsigmask(const posix_spawnattr_t *attributes, sigset_t *mask) {
    *mask = (*(spawn_attributes *const *)attributes)->mask;
    return 0;
}
DARWIN_SHIM(posix_spawnattr_getsigmask)

int shim_posix_spawnattr_setsigdefault(posix_spawnattr_t *attributes, const sigset_t *mask) {
    (*(spawn_attributes **)attributes)->defaults = *mask;
    return 0;
}
DARWIN_SHIM(posix_spawnattr_setsigdefault)

int shim_posix_spawnattr_getsigdefault(const posix_spawnattr_t *attributes, sigset_t *mask) {
    *mask = (*(spawn_attributes *const *)attributes)->defaults;
    return 0;
}
DARWIN_SHIM(posix_spawnattr_getsigdefault)

int shim_posix_spawnattr_setarchpref_np(posix_spawnattr_t *attributes, size_t count, cpu_type_t *types,
                                        cpu_subtype_t *subtypes, size_t *copied) {
    (void)attributes;
    (void)types;
    (void)subtypes;
    *copied = count;
    return 0;
}
DARWIN_SHIM(posix_spawnattr_setarchpref_np)

int shim_posix_spawnattr_set_qos_class_np(posix_spawnattr_t *attributes, qos_class_t qos) {
    (*(spawn_attributes **)attributes)->qos = qos;
    return 0;
}
DARWIN_SHIM(posix_spawnattr_set_qos_class_np)

int shim_posix_spawnattr_get_qos_class_np(const posix_spawnattr_t *attributes, qos_class_t *qos) {
    *qos = (*(spawn_attributes *const *)attributes)->qos;
    return 0;
}
DARWIN_SHIM(posix_spawnattr_get_qos_class_np)

// Containers have no privacy permissions, so there is no responsibility for a child to disclaim.
int shim_responsibility_spawnattrs_setdisclaim(posix_spawnattr_t *attributes, int disclaim) {
    (void)attributes;
    (void)disclaim;
    return 0;
}
DARWIN_SHIM(responsibility_spawnattrs_setdisclaim)

// Applies the file actions and the attributes that concern the program, not its process relations, to `target`.
static int spawn_apply(darwin_process *target, const posix_spawn_file_actions_t *actions,
                       const spawn_attributes *attrs) {
    int error = 0;
    spawn_actions *list = actions == nullptr ? nullptr : *(spawn_actions *const *)actions;
    for (spawn_action *action = list == nullptr ? nullptr : list->head; action != nullptr && error == 0;
         action = action->next) {
        switch (action->kind) {
        case ACTION_OPEN:
            error = darwin_fs_open_into(target, action->fd, action->path, action->flags, action->mode);
            break;
        case ACTION_CLOSE:
            darwin_fd_close_in(target, action->fd);
            break;
        case ACTION_DUP2:
            error = darwin_fd_dup2_in(target, action->fd, action->other);
            break;
        case ACTION_INHERIT:
            if (action->fd >= 0 && action->fd < DARWIN_MAX_FDS) {
                target->fd_flags[action->fd] &= ~FD_CLOEXEC;
            }
            break;
        case ACTION_CHDIR:
            error = darwin_fs_chdir_into(target, action->path);
            break;
        case ACTION_FCHDIR: {
            darwin_file *file = darwin_fd_borrow(target, action->fd);
            error = file == nullptr || file->path == nullptr ? EBADF : darwin_fs_chdir_into(target, file->path);
            if (file != nullptr) {
                darwin_file_put(file);
            }
            break;
        }
        }
    }
    if (attrs == nullptr) {
        return error;
    }
    if ((attrs->flags & POSIX_SPAWN_SETSIGDEF) != 0) {
        for (int signal = 1; signal < NSIG; ++signal) {
            if (sigismember(&attrs->defaults, signal)) {
                target->signals.actions[signal].sa_handler = SIG_DFL;
            }
        }
    }
    if ((attrs->flags & POSIX_SPAWN_CLOEXEC_DEFAULT) != 0) {
        for (int fd = 0; fd < DARWIN_MAX_FDS; ++fd) {
            target->fd_flags[fd] |= FD_CLOEXEC;
        }
        for (spawn_action *action = list == nullptr ? nullptr : list->head; action != nullptr;
             action = action->next) {
            int fd = action->kind == ACTION_DUP2 ? action->other
                     : action->kind == ACTION_OPEN || action->kind == ACTION_INHERIT ? action->fd
                                                                                      : -1;
            if (fd >= 0 && fd < DARWIN_MAX_FDS) {
                target->fd_flags[fd] &= ~FD_CLOEXEC;
            }
        }
    }
    return error;
}

int shim_setpgid(pid_t pid, pid_t pgid);
pid_t shim_setsid(void);

static int spawn_exec(const char *path, const posix_spawn_file_actions_t *actions, const spawn_attributes *attrs,
                      char *const argv[], char *const envp[], bool search) {
    darwin_thread *thread = darwin_thread_current();
    int error = spawn_apply(thread->process, actions, attrs);
    if (error == 0 && (attrs->flags & POSIX_SPAWN_SETPGROUP) != 0 && shim_setpgid(0, attrs->pgroup) != 0) {
        error = errno;
    }
    if (error == 0 && (attrs->flags & POSIX_SPAWN_SETSID) != 0 && shim_setsid() < 0) {
        error = errno;
    }
    if (error != 0) {
        return error;
    }
    if ((attrs->flags & POSIX_SPAWN_SETSIGMASK) != 0) {
        thread->mask = attrs->mask;
    }
    if (search) {
        exec_search(path, argv, envp);
    } else {
        darwin_exec(path, argv, envp);
    }
    return errno;
}

static int spawn_common(pid_t *pid_out, const char *path, const posix_spawn_file_actions_t *actions,
                        const posix_spawnattr_t *attributes, char *const argv[], char *const envp[], bool search) {
    darwin_thread *thread = darwin_thread_current();
    darwin_process *parent = thread->process;
    const spawn_attributes *attrs = attributes == nullptr ? nullptr : *(spawn_attributes *const *)attributes;
    if (attrs != nullptr && (attrs->flags & POSIX_SPAWN_SETEXEC) != 0) {
        return spawn_exec(path, actions, attrs, argv, envp, search);
    }
    darwin_process *child = process_create(parent->container, parent, nullptr);
    int error = spawn_apply(child, actions, attrs);
    sigset_t mask = thread->mask;
    if (attrs != nullptr) {
        if ((attrs->flags & POSIX_SPAWN_SETPGROUP) != 0) {
            child->pgid = attrs->pgroup == 0 ? child->pid : attrs->pgroup;
        }
        if ((attrs->flags & POSIX_SPAWN_SETSID) != 0) {
            child->sid = child->pid;
            child->pgid = child->pid;
        }
        if ((attrs->flags & POSIX_SPAWN_SETSIGMASK) != 0) {
            mask = attrs->mask;
        }
    }
    darwin_signals_reset_on_exec(child);
    if (error == 0) {
        darwin_fd_close_on_exec(child);
        if (search && strchr(path, '/') == nullptr) {
            const char *search_path = darwin_getenv("PATH");
            if (search_path == nullptr) {
                search_path = "/usr/bin:/bin";
            }
            error = ENOENT;
            while (*search_path != '\0' && error != 0) {
                const char *end = strchr(search_path, ':');
                size_t length = end == nullptr ? strlen(search_path) : (size_t)(end - search_path);
                char candidate[DARWIN_PATH_MAX];
                snprintf(candidate, sizeof(candidate), "%.*s/%s", (int)length, search_path, path);
                error = spawn_load(child, candidate, argv, envp, &mask);
                search_path += length;
                if (*search_path == ':') {
                    search_path++;
                }
            }
        } else {
            error = spawn_load(child, path, argv, envp, &mask);
        }
    }
    if (error != 0) {
        process_abandon(child);
        return error;
    }
    if (pid_out != nullptr) {
        *pid_out = child->pid;
    }
    return 0;
}

int shim_posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
                     const posix_spawnattr_t *attributes, char *const argv[], char *const envp[]) {
    return spawn_common(pid, path, actions, attributes, argv, envp, false);
}
DARWIN_SHIM(posix_spawn)

int shim_posix_spawnp(pid_t *pid, const char *file, const posix_spawn_file_actions_t *actions,
                      const posix_spawnattr_t *attributes, char *const argv[], char *const envp[]) {
    return spawn_common(pid, file, actions, attributes, argv, envp, true);
}
DARWIN_SHIM(posix_spawnp)

// MARK: - Identity

pid_t shim_getpid(void) {
    return darwin_process_current()->pid;
}
DARWIN_SHIM(getpid)

// Guests hold the host's task port as their own.
kern_return_t shim_pid_for_task(mach_port_name_t task, pid_t *pid) {
    if (task != mach_task_self()) {
        return KERN_FAILURE;
    }
    *pid = shim_getpid();
    return KERN_SUCCESS;
}
DARWIN_SHIM(pid_for_task)

pid_t shim_getppid(void) {
    darwin_process *process = darwin_process_current();
    return process->ppid == 0 ? 1 : process->ppid;
}
DARWIN_SHIM(getppid)

pid_t shim_getpgrp(void) {
    return darwin_process_current()->pgid;
}
DARWIN_SHIM(getpgrp)

static pid_t process_field(pid_t pid, bool session) {
    darwin_process *process = darwin_process_current();
    darwin_container *container = process->container;
    pthread_mutex_lock(&container->lock);
    darwin_process *target = pid == 0 ? process : darwin_process_find_locked(container, pid);
    pid_t result = target == nullptr ? -1 : session ? target->sid : target->pgid;
    pthread_mutex_unlock(&container->lock);
    if (result < 0) {
        errno = ESRCH;
    }
    return result;
}

pid_t shim_getpgid(pid_t pid) {
    return process_field(pid, false);
}
DARWIN_SHIM(getpgid)

pid_t shim_getsid(pid_t pid) {
    return process_field(pid, true);
}
DARWIN_SHIM(getsid)

int shim_setpgid(pid_t pid, pid_t pgid) {
    darwin_process *process = darwin_process_current();
    darwin_container *container = process->container;
    if (pgid < 0) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&container->lock);
    darwin_process *target = pid == 0 ? process : darwin_process_find_locked(container, pid);
    int error = 0;
    if (target == nullptr || (target != process && target->ppid != process->pid)) {
        error = ESRCH;
    } else if (target->sid != process->sid || target->sid == target->pid) {
        error = EPERM;
    } else if (pgid != 0 && pgid != target->pid) {
        error = EPERM;
        for (darwin_process *member = container->processes; member != nullptr; member = member->next) {
            if (member->pgid == pgid && member->sid == process->sid && member->state == DARWIN_PROCESS_RUNNING) {
                error = 0;
                break;
            }
        }
    }
    if (error == 0) {
        target->pgid = pgid == 0 ? target->pid : pgid;
    }
    pthread_mutex_unlock(&container->lock);
    if (error != 0) {
        errno = error;
        return -1;
    }
    return 0;
}
DARWIN_SHIM(setpgid)

int shim_setpgrp(void) {
    return shim_setpgid(0, 0);
}
DARWIN_SHIM(setpgrp)

pid_t shim_setsid(void) {
    darwin_process *process = darwin_process_current();
    darwin_container *container = process->container;
    pthread_mutex_lock(&container->lock);
    bool leader = false;
    for (darwin_process *member = container->processes; member != nullptr; member = member->next) {
        if (member->pgid == process->pid && member->state == DARWIN_PROCESS_RUNNING) {
            leader = true;
            break;
        }
    }
    if (!leader) {
        process->sid = process->pid;
        process->pgid = process->pid;
        process->tty = nullptr;
    }
    pthread_mutex_unlock(&container->lock);
    if (leader) {
        errno = EPERM;
        return -1;
    }
    return process->pid;
}
DARWIN_SHIM(setsid)

mode_t shim_umask(mode_t mask) {
    darwin_process *process = darwin_process_current();
    mode_t old = process->umask;
    process->umask = mask & 0777;
    return old;
}
DARWIN_SHIM(umask)

mode_t shim_getumask(void) {
    return darwin_process_current()->umask;
}
DARWIN_SHIM(getumask)

int shim_setrlimit(int resource, const struct rlimit *limit) {
    (void)resource;
    (void)limit;
    return 0;
}
DARWIN_SHIM(setrlimit)

int shim_getrlimit(int resource, struct rlimit *limit);

long shim_ulimit(int command, ...) {
    struct rlimit limit;
    if (command == UL_GETFSIZE) {
        if (shim_getrlimit(RLIMIT_FSIZE, &limit) != 0) {
            return -1;
        }
        return limit.rlim_cur / 512 > LONG_MAX ? LONG_MAX : (long)(limit.rlim_cur / 512);
    }
    if (command != UL_SETFSIZE) {
        errno = EINVAL;
        return -1;
    }
    va_list arguments;
    va_start(arguments, command);
    long blocks = va_arg(arguments, long);
    va_end(arguments);
    if (blocks < 0) {
        errno = EINVAL;
        return -1;
    }
    limit.rlim_cur = limit.rlim_max = blocks > (long)(RLIM_INFINITY / 512) ? RLIM_INFINITY : (rlim_t)blocks * 512;
    return shim_setrlimit(RLIMIT_FSIZE, &limit) != 0 ? -1 : blocks;
}
DARWIN_SHIM(ulimit)

int shim_getiopolicy_np(int type, int scope) {
    darwin_libc *libc = darwin_libc_current();
    if (type < 0 || (size_t)type >= sizeof(libc->iopolicies) / sizeof(libc->iopolicies[0]) ||
        (scope != IOPOL_SCOPE_PROCESS && scope != IOPOL_SCOPE_THREAD && scope != IOPOL_SCOPE_DARWIN_BG)) {
        errno = EINVAL;
        return -1;
    }
    return libc->iopolicies[type];
}
DARWIN_SHIM(getiopolicy_np)

int shim_setiopolicy_np(int type, int scope, int policy) {
    if (shim_getiopolicy_np(type, scope) < 0) {
        return -1;
    }
    darwin_libc_current()->iopolicies[type] = policy;
    return 0;
}
DARWIN_SHIM(setiopolicy_np)

int shim_nice(int increment) {
    (void)increment;
    return 0;
}
DARWIN_SHIM(nice)

// MARK: - Public API

static pthread_once_t global_once = PTHREAD_ONCE_INIT;

static void global_init(void) {
    darwin_threads_global_init();
    darwin_loader_global_init();
    darwin_symbols_global_init();
    darwin_identity_global_init();
    darwin_dispatch_global_init();
    darwin_concurrency_global_init();
    darwin_foundation_global_init();
    signal(SIGPIPE, SIG_IGN);
}

int swipterm_darwin_create(const swipterm_darwin_options *options, swipterm_darwin_container **container_out,
                           char **error_message) {
    pthread_once(&global_once, global_init);
    int error = darwin_exec_init(options->execution_mode, error_message);
    if (error != 0) {
        return error;
    }
    darwin_container *container = calloc(1, sizeof(*container));
    container->blocks_device_pairing = options->blocks_device_pairing;
    container->hostname =
        strdup(options->hostname != nullptr && options->hostname[0] != '\0' ? options->hostname : "localhost");
    container->callbacks = options->callbacks;
    darwin_users_init(container);
    pthread_mutex_init(&container->lock, nullptr);
    pthread_cond_init(&container->cond, nullptr);
    semaphore_create(mach_task_self(), &container->ticker_semaphore, SYNC_POLICY_FIFO, 0);
    container->next_pid = 2;
    clock_gettime(CLOCK_REALTIME, &container->boot_time);
    error = darwin_system_mount(container, options->system_path, options->data_path, error_message);
    if (error != 0) {
        swipterm_darwin_destroy((swipterm_darwin_container *)container);
        return error;
    }
    error = darwin_commands_init(container);
    if (error != 0) {
        darwin_set_error(error_message, "commands: %s", strerror(error));
        swipterm_darwin_destroy((swipterm_darwin_container *)container);
        return error;
    }
    *container_out = (swipterm_darwin_container *)container;
    return 0;
}

bool swipterm_darwin_is_using_jit(swipterm_darwin_container *container) {
    (void)container;
    return !darwin_interpreting;
}

static int stdio_install(darwin_process *process, int fd, const swipterm_darwin_stdio *stdio) {
    switch (stdio->kind) {
    case SWIPTERM_DARWIN_STDIO_NULL:
        return darwin_fs_open_into(process, fd, "/dev/null", O_RDWR, 0);
    case SWIPTERM_DARWIN_STDIO_FD: {
        int host = fcntl(stdio->fd, F_DUPFD_CLOEXEC, 3);
        if (host < 0) {
            return errno;
        }
        darwin_fd_install(process, darwin_file_create(host, fcntl(host, F_GETFL), nullptr), fd, false);
        return 0;
    }
    case SWIPTERM_DARWIN_STDIO_TERMINAL:
        return darwin_tty_install(process, (struct darwin_tty *)stdio->terminal, fd);
    }
    return EINVAL;
}

int swipterm_darwin_spawn(swipterm_darwin_container *handle, const swipterm_darwin_spawn_options *options,
                          pid_t *pid_out, char **error_message) {
    darwin_container *container = (darwin_container *)handle;
    darwin_cred *cred = darwin_users_login(container, options->user);
    if (cred == nullptr) {
        darwin_set_error(error_message, "%s: no such user", options->user);
        return ENOENT;
    }
    darwin_process *process = process_create(container, nullptr, cred);
    process->host_child = true;
    process->host_context = options->context;
    int error = 0;
    for (int fd = 0; fd < 3 && error == 0; ++fd) {
        error = stdio_install(process, fd, &options->stdio[fd]);
    }
    if (error == 0 && options->session) {
        for (int fd = 0; fd < 3; ++fd) {
            if (options->stdio[fd].kind == SWIPTERM_DARWIN_STDIO_TERMINAL) {
                error = darwin_tty_make_controlling(process, (struct darwin_tty *)options->stdio[fd].terminal);
                break;
            }
        }
    }
    if (error == 0 && options->working_directory != nullptr) {
        error = darwin_fs_chdir_into(process, options->working_directory);
    }
    if (error == 0) {
        error = process_spawn(process, options->path, (char *const *)options->argv, (char *const *)options->envp,
                              nullptr, error_message);
    } else {
        darwin_set_error(error_message, "%s: %s", options->path, strerror(error));
    }
    if (error != 0) {
        process_abandon(process);
        return error;
    }
    *pid_out = process->pid;
    return 0;
}

int darwin_process_launch(darwin_container *container, darwin_cred *cred, const darwin_launch *launch,
                          void (*started)(void *context, pid_t pid), void *context, char **error_message) {
    darwin_process *process = process_create(container, nullptr, cred);
    int error = 0;
    for (int fd = 0; fd < 3 && error == 0; ++fd) {
        error = darwin_fs_open_into(process, fd, launch->stdio[fd], fd == 0 ? O_RDONLY : O_WRONLY | O_CREAT | O_APPEND,
                                    0644);
    }
    if (error == 0 && launch->directory != nullptr) {
        error = darwin_fs_chdir_into(process, launch->directory);
    }
    if (error == 0) {
        started(context, process->pid);
        error = process_spawn(process, launch->path, launch->argv, launch->envp, nullptr, error_message);
    } else {
        darwin_set_error(error_message, "%s: %s", launch->path, strerror(error));
    }
    if (error != 0) {
        process_abandon(process);
    }
    return error;
}

int swipterm_darwin_wait(swipterm_darwin_container *handle, pid_t pid, int *status) {
    darwin_container *container = (darwin_container *)handle;
    pthread_mutex_lock(&container->lock);
    for (;;) {
        darwin_process *found = nullptr;
        for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
            if (process->pid == pid && process->host_child) {
                found = process;
                break;
            }
        }
        if (found == nullptr) {
            pthread_mutex_unlock(&container->lock);
            return ECHILD;
        }
        if (found->state == DARWIN_PROCESS_ZOMBIE) {
            *status = found->status;
            process_free_locked(container, found);
            pthread_mutex_unlock(&container->lock);
            return 0;
        }
        pthread_cond_wait(&container->cond, &container->lock);
    }
}

int swipterm_darwin_signal(swipterm_darwin_container *handle, pid_t pid, int signal) {
    darwin_container *container = (darwin_container *)handle;
    if (signal < 0 || signal >= NSIG) {
        return EINVAL;
    }
    pthread_mutex_lock(&container->lock);
    darwin_process *process = darwin_process_find_locked(container, pid);
    if (process != nullptr && signal != 0) {
        darwin_signal_post_locked(process, nullptr, signal);
    }
    pthread_mutex_unlock(&container->lock);
    return process == nullptr ? ESRCH : 0;
}

void swipterm_darwin_get_stats(swipterm_darwin_container *handle, swipterm_darwin_stats *stats) {
    darwin_container *container = (darwin_container *)handle;
    *stats = (swipterm_darwin_stats){};
    pthread_mutex_lock(&container->lock);
    stats->processes = container->live_processes;
    stats->domains = container->live_domains;
    for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
        if (process->state == DARWIN_PROCESS_ZOMBIE) {
            stats->zombies++;
        } else if (process->domain != nullptr) {
            pthread_mutex_lock(&process->domain->lock);
            stats->threads += process->thread_count;
            pthread_mutex_unlock(&process->domain->lock);
        }
    }
    pthread_mutex_unlock(&container->lock);
    stats->code_bytes = darwin_exec_code_bytes();
}

void swipterm_darwin_destroy(swipterm_darwin_container *handle) {
    darwin_container *container = (darwin_container *)handle;
    pthread_mutex_lock(&container->lock);
    for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
        darwin_signal_post_locked(process, nullptr, SIGKILL);
    }
    while (container->live_processes > 0) {
        pthread_cond_wait(&container->cond, &container->lock);
    }
    while (container->processes != nullptr) {
        process_free_locked(container, container->processes);
    }
    pthread_mutex_unlock(&container->lock);
    darwin_ticker_stop(container);
    darwin_mounts_free(container);
    darwin_commands_free(container);
    pthread_mutex_destroy(&container->lock);
    pthread_cond_destroy(&container->cond);
    semaphore_destroy(mach_task_self(), container->ticker_semaphore);
    darwin_users_free(container);
    free(container->hostname);
    free(container);
}
