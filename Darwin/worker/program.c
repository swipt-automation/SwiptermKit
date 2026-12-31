#include "worker/program.h"

#include "broker/protocol.h"
#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/kqueue.h"
#include "runner/filesystem/mounts.h"
#include "runner/filesystem/root.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/dyld_process.h"
#include "runner/loader/link.h"
#include "runner/loader/load.h"
#include "runner/loader/macho.h"
#include "runner/loader/missing.h"
#include "runner/loader/objc.h"
#include "runner/loader/sections.h"
#include "runner/loader/symbols.h"
#include "runner/process/credentials.h"
#include "runner/process/process.h"
#include "runner/runtime.h"
#include "runner/sandbox/sandbox.h"
#include "runner/services/command.h"
#include "runner/services/jobs.h"
#include "runner/system/ports.h"
#include "shared/descriptors.h"
#include "shared/directory.h"
#include "shared/fs_client.h"
#include "shared/log.h"
#include "shared/mach_vm_compat.h"
#include "worker/control.h"
#include "worker/glue.h"
#include "worker/shim.h"
#include "worker/loop.h"
#include "worker/process.h"
#include "worker/semaphore.h"
#include "worker/terminal.h"

#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

enum : size_t { MAIN_STACK_SIZE = 8 << 20 };

// MARK: - Variables of the runner

static uint8_t *initial_variables;
static size_t variables_size;

static int save_variables(void) {
    const uint8_t *variables = getsegmentdata(&_mh_dylib_header, "__GUEST", &variables_size);
    if (variables != (const uint8_t *)ARENA_VARIABLES || !(initial_variables = malloc(variables_size))) {
        return ENOEXEC;
    }
    memcpy(initial_variables, variables, variables_size);
    return 0;
}

// MARK: - Payloads

static struct rlimit initial_limits[RLIM_NLIMITS];
static struct rlimit cached_limits[RLIM_NLIMITS];
static bool limits_dirty;
// Descriptors that the system opened in the process before the first program.
static fd_set host_files;
static uint64_t idle_fd_mask;

bool program_host_file(int fd) {
    return (unsigned)fd < FD_SETSIZE && FD_ISSET(fd, &host_files);
}

void program_host_file_closed(int fd) {
    if (program_host_file(fd)) {
        __atomic_fetch_and(&host_files.fds_bits[fd / __DARWIN_NFDBITS], ~(1U << (fd % __DARWIN_NFDBITS)),
                           __ATOMIC_RELAXED);
    }
}

static uint64_t host_files_mask_64(void) {
    uint64_t mask = 0;
    for (int fd = 0; fd < 64; ++fd) {
        if (program_host_file(fd)) {
            mask |= 1ULL << fd;
        }
    }
    return mask;
}

uint64_t program_host_fd_mask(void) {
    int saved = errno;
    uint64_t mask = host_files_mask_64();
    darwin_fd_info files[256];
    int size = proc_pidinfo((getpid)(), XNU_PROC_PIDLISTFDS, 0, files, sizeof(files));
    for (int index = 0; index < size / (int)sizeof(*files); ++index) {
        int fd = files[index].fd;
        if ((unsigned)fd >= 64) {
            continue;
        }
        if (fd > STDERR_FILENO || program_guarded_fd_type(fd, files[index].type)) {
            mask |= 1ULL << fd;
        }
    }
    idle_fd_mask = mask;
    errno = saved;
    return mask;
}

uint64_t program_idle_fd_mask(void) {
    return idle_fd_mask;
}

void program_limit_changed(int resource, const struct rlimit *limit) {
    if ((unsigned)resource < RLIM_NLIMITS) {
        cached_limits[resource] = *limit;
        limits_dirty = true;
    }
}

static bool fd_flavor_guarded(int fd, int flavor, bool *known) {
    union {
        struct xnu_proc_fileinfo file;
        uint8_t bytes[1280];
    } info;

    if (proc_pidfdinfo((getpid)(), fd, flavor, &info, sizeof(info)) < (int)sizeof(info.file)) {
        if (known) {
            *known = false;
        }
        return false;
    }
    if (known) {
        *known = true;
    }
    return (info.file.fi_status & XNU_PROC_FP_GUARDED) != 0;
}

bool program_guarded_fd_type(int fd, uint32_t type) {
    int flavor;
    switch (type) {
    case XNU_PROX_FDTYPE_VNODE:
        flavor = XNU_PROC_PIDFDVNODEINFO;
        break;
    case XNU_PROX_FDTYPE_SOCKET:
        flavor = XNU_PROC_PIDFDSOCKETINFO;
        break;
    case XNU_PROX_FDTYPE_PSHM:
        flavor = XNU_PROC_PIDFDPSHMINFO;
        break;
    case XNU_PROX_FDTYPE_PSEM:
        flavor = XNU_PROC_PIDFDPSEMINFO;
        break;
    case XNU_PROX_FDTYPE_KQUEUE:
        flavor = XNU_PROC_PIDFDKQUEUEINFO;
        break;
    case XNU_PROX_FDTYPE_PIPE:
        flavor = XNU_PROC_PIDFDPIPEINFO;
        break;
    case XNU_PROX_FDTYPE_CHANNEL:
        flavor = XNU_PROC_PIDFDCHANNELINFO;
        break;
    default:
        return true;
    }
    int saved = errno;
    bool guarded = fd_flavor_guarded(fd, flavor, nullptr);
    errno = saved;
    return guarded;
}

bool program_guarded_fd(int fd) {
    if (fd < 0) {
        return false;
    }
    int saved = errno;
    if (fcntl(fd, F_GETFD) < 0) {
        errno = saved;
        return false;
    }
    struct stat info;
    bool guarded = false;
    if (fstat(fd, &info) < 0) {
        guarded = errno == EBADF;
    } else if (S_ISSOCK(info.st_mode)) {
        guarded = fd_flavor_guarded(fd, XNU_PROC_PIDFDSOCKETINFO, nullptr);
    } else if (S_ISFIFO(info.st_mode)) {
        bool known = false;
        guarded = fd_flavor_guarded(fd, XNU_PROC_PIDFDPIPEINFO, &known);
        if (!known) {
            guarded = fd_flavor_guarded(fd, XNU_PROC_PIDFDKQUEUEINFO, &known);
        }
        if (!known) {
            guarded = fd_flavor_guarded(fd, XNU_PROC_PIDFDVNODEINFO, nullptr);
        }
    } else {
        bool known = false;
        guarded = fd_flavor_guarded(fd, XNU_PROC_PIDFDVNODEINFO, &known);
        if (!known) {
            guarded = fd_flavor_guarded(fd, XNU_PROC_PIDFDPSHMINFO, &known);
        }
        if (!known) {
            guarded = fd_flavor_guarded(fd, XNU_PROC_PIDFDPSEMINFO, nullptr);
        }
    }
    errno = saved;
    return guarded;
}

static int list_process_fds(darwin_fd_info stack_files[256], darwin_fd_info **files_out) {
    darwin_fd_info *files = stack_files;
    int capacity = 256 * (int)sizeof(*files);
    int size;
    for (;;) {
        size = proc_pidinfo((getpid)(), XNU_PROC_PIDLISTFDS, 0, files, capacity);
        if (size < capacity) {
            *files_out = files;
            return size > 0 ? size / (int)sizeof(*files) : 0;
        }
        capacity *= 2;
        darwin_fd_info *grown = files == stack_files ? malloc((size_t)capacity) : reallocf(files, (size_t)capacity);
        if (!grown) {
            if (files != stack_files) {
                free(files);
            }
            *files_out = nullptr;
            return -1;
        }
        files = grown;
    }
}

bool program_has_guarded_files(void) {
    int saved = errno;
    darwin_fd_info stack_files[256];
    darwin_fd_info *files = nullptr;
    int count = list_process_fds(stack_files, &files);
    if (count < 0) {
        errno = saved;
        return true;
    }
    bool found = false;
    for (int index = 0; index < count; ++index) {
        int fd = files[index].fd;
        if (darwin_fd_public(fd) && !program_host_file(fd) && !darwin_fd_listed(fd, files[index].type)) {
            found = true;
            break;
        }
    }
    if (files != stack_files) {
        free(files);
    }
    errno = saved;
    return found;
}

bool program_prepare_replace(void) {
    int saved = errno;
    darwin_fd_info stack_files[256];
    darwin_fd_info *files = nullptr;
    int count = list_process_fds(stack_files, &files);
    if (count < 0) {
        errno = saved;
        return false;
    }
    for (int index = 0; index < count; ++index) {
        int fd = files[index].fd;
        if (darwin_fd_public(fd) && !program_host_file(fd) && !darwin_fd_listed(fd, files[index].type)) {
            if (files != stack_files) {
                free(files);
            }
            errno = saved;
            return false;
        }
    }
    for (int index = 0; index < count; ++index) {
        int fd = files[index].fd;
        if (!darwin_fd_public(fd) || program_host_file(fd) || darwin_vfd_is_virtual(fd)) {
            continue;
        }
        int flags = fcntl(fd, F_GETFD);
        if (flags >= 0 && (flags & FD_CLOEXEC)) {
            darwin_fd_discard(fd);
        }
    }
    darwin_vfd_close_all(true);
    if (files != stack_files) {
        free(files);
    }
    errno = saved;
    return true;
}

void payload_add_port(payload_ports *ports, mach_port_t port) {
    if (ports->count == ports->capacity) {
        ports->capacity = MAX(ports->capacity * 2, 16);
        ports->items = realloc(ports->items, ports->capacity * sizeof(*ports->items));
    }
    ports->items[ports->count++] = port;
}

void payload_ports_free(payload_ports *ports) {
    for (size_t index = 0; index < ports->count; ++index) {
        mach_port_deallocate(mach_task_self(), ports->items[index]);
    }
    free(ports->items);
    *ports = (payload_ports){};
}

int payload_add_file(payload_ports *ports, int fd) {
    mach_port_t port;
    if (fileport_makeport(fd, &port) != 0) {
        return errno;
    }
    payload_add_port(ports, port);
    return 0;
}

int payload_directory(payload_ports *ports, int fd) {
    int directory = fd == AT_FDCWD ? open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC) : fd;
    if (directory < 0) {
        directory = open(".", O_SEARCH | O_CLOEXEC);
    }
    if (directory < 0) {
        return errno;
    }
    int error = payload_add_file(ports, directory);
    if (directory != fd) {
        close(directory);
    }
    return error;
}

int payload_open_files(payload_ports *ports, launch_fd **fds_out, uint32_t *count_out, bool forking) {
    darwin_fd_info *files;
    int count = darwin_fd_list(&files);
    if (count < 0) {
        return errno;
    }
    launch_fd *fds = malloc((size_t)count * sizeof(*fds));
    uint32_t used = 0;
    for (int index = 0; index < count; ++index) {
        int fd = files[index].fd;
        if (darwin_vfd_is_virtual(fd)) {
            continue;
        }
        int flags = fcntl(fd, F_GETFD);
        if (flags < 0 || (flags & (forking ? FD_CLOFORK : FD_CLOEXEC))) {
            continue;
        }
        // The kinds that no other process can have, such as a kqueue, end here.
        if (payload_add_file(ports, fd) == 0) {
            fds[used++] = (launch_fd){
                .fd = fd,
                .fd_flags = (uint8_t)(flags & (FD_CLOEXEC | FD_CLOFORK)),
                .state = darwin_fd_state_export(fd),
            };
        }
    }
    guest_free(files);
    *fds_out = fds;
    *count_out = used;
    return 0;
}

static int take_file(mach_port_t port, const launch_fd *file) {
    if (program_host_file(file->fd) ||
        (file->fd > STDERR_FILENO ? fcntl(file->fd, F_GETFD) >= 0 : program_guarded_fd(file->fd))) {
        worker_taint();
        return EMFILE;
    }
    // The descriptors come in ascending order, so that none is still free below the target.
    int fd = fileport_makefd(port);
    if (fd < 0) {
        return errno;
    }
    if (fd != file->fd) {
        if (dup2(fd, file->fd) < 0) {
            int error = errno;
            close(fd);
            return error;
        }
        close(fd);
    }
    fcntl(file->fd, F_SETFD, file->fd_flags);
    return 0;
}

int payload_take_files(const mach_port_t *ports, const launch_fd *fds, size_t count, bool has_virtual_cwd,
                       char **error_message) {
    size_t base = 0;
    if (!has_virtual_cwd) {
        int directory = fileport_makefd(ports[0]);
        if (directory < 0 || fchdir(directory) != 0) {
            return darwin_error(error_message, "enter", "the working directory", errno);
        }
        close(directory);
        base = 1;
    }
    for (size_t index = 0; index < count; ++index) {
        int error = take_file(ports[base + index], &fds[index]);
        if (error) {
            char name[32];
            snprintf(name, sizeof(name), "descriptor %d", fds[index].fd);
            return darwin_error(error_message, "receive", name, error);
        }
    }
    darwin_fd_states_import(fds, count);
    return 0;
}

void program_end_session(void) {
    darwin_vfd_reset();
    fs_clients_end();
}

void payload_state(launch_state *state, const darwin_slot *slot, sigset_t mask) {
    *state = (launch_state){
        .slot = (uint32_t)darwin_slot_index(&darwin_runtime, slot),
        .mask = mask,
        .umask = umask(0),
        .qos_clamp = threads_qos_clamp(),
        .has_limits = limits_dirty,
    };
    strlcpy(state->name, slot->name, sizeof(state->name));
    umask(state->umask);
    if (limits_dirty) {
        memcpy(state->limits, cached_limits, sizeof(state->limits));
    }
}

void payload_apply_state(const launch_state *state) {
    umask(state->umask);
    threads_set_qos_clamp(state->qos_clamp);
    if (!state->has_limits) {
        return;
    }
    for (int resource = 0; resource < RLIM_NLIMITS; ++resource) {
        const struct rlimit *limit = &state->limits[resource];
        if (memcmp(&cached_limits[resource], limit, sizeof(*limit)) != 0) {
            if (setrlimit(resource, limit) == 0) {
                if (resource == RLIMIT_NOFILE) {
                    darwin_fd_limit_updated(limit);
                }
                if (limit->rlim_max < cached_limits[resource].rlim_max) {
                    worker_taint();
                }
                cached_limits[resource] = *limit;
                limits_dirty = true;
            }
        }
    }
}

// MARK: - Starting

static int finish_arguments(int *count_out) {
    size_t count = 0, variables = 0;
    while (darwin_guest.argv[count]) {
        ++count;
    }
    while (darwin_guest.envp[variables]) {
        ++variables;
    }
    char *executable;
    if (guest_asprintf(&executable, "executable_path=%s", darwin_guest.exec_path) < 0) {
        return ENOMEM;
    }
    // Startup code finds envp and apple directly after argv.
    char **pointers = guest_calloc(count + variables + 5, sizeof(char *));
    if (!pointers) {
        return ENOMEM;
    }
    memcpy(pointers, darwin_guest.argv, count * sizeof(char *));
    char **environment = pointers + count + 1;
    memcpy(environment, darwin_guest.envp, variables * sizeof(char *));
    environment[variables + 1] = executable;
    darwin_guest.argv = pointers;
    darwin_guest.envp = environment;
    *count_out = (int)count;
    // macOS dyld's getMainUnrealPath strips a single leading "./" and preserves symlinks and internal components.
    if (*darwin_guest.exec_path != '/') {
        if (strncmp(darwin_guest.exec_path, "./", 2) == 0) {
            darwin_guest.exec_path += 2;
        }
        char directory[DARWIN_PATH_MAX];
        if (shim_getcwd(directory, sizeof(directory)) &&
            guest_asprintf(&darwin_guest.exec_path, "%s/%s", directory, darwin_guest.exec_path) < 0) {
            return ENOMEM;
        }
    }
    return 0;
}

static int init_files(char **error_message) {
    return darwin_error(error_message, "set", "RLIMIT_NOFILE", darwin_fd_init());
}

static int prepare_program(char **error_message) {
    darwin_self->dyld_info = 0;
    darwin_self->transactions = 0;
    darwin_cred_init();
    int error = darwin_error(error_message, "read", "the program",
                             darwin_program_read(&darwin_runtime, darwin_self, &darwin_guest))
                    ?: init_files(error_message);
    if (error) {
        return error;
    }
    if (darwin_guest.root) {
        error = darwin_error(error_message, "set", "the root directory", darwin_root_set(darwin_guest.root));
        if (error) {
            return error;
        }
    }
    if (darwin_guest.sandbox) {
        error = darwin_error(error_message, "load", "the sandbox profile", darwin_sandbox_load(darwin_guest.sandbox));
        if (error) {
            return error;
        }
    }
    return darwin_guest.prepared ? 0 : darwin_process_prepare(&darwin_guest);
}

static bool load_program(void) {
    if (darwin_symbols_init() != 0 || darwin_missing_init() != 0) {
        darwin_log("dyld: cannot initialize loader\n");
        return false;
    }
    calls_state *calls = &worker_control->calls;
    calls->loading = true;
    char **apple = darwin_guest.envp;
    while (*apple++) {}
    if (!darwin_load_program()) {
        return false;
    }
    char *message = nullptr;
    if (!darwin_link_init(apple)) {
        darwin_log("dyld: libobjc lacks _objc_map_images or _objc_load_image\n");
        return false;
    }
    if (darwin_link_images(0, &message) != 0) {
        darwin_log("dyld: %s\n", message);
        return false;
    }
    darwin_initialize_program();
    darwin_dyld_main();
    calls->entry = (void *)(darwin_main_image->base + darwin_main_image->entry_offset);
    calls->arguments[0] = (uintptr_t)*_NSGetArgc();
    calls->arguments[1] = (uintptr_t)darwin_guest.argv;
    calls->arguments[2] = (uintptr_t)darwin_guest.envp;
    calls->arguments[3] = (uintptr_t)apple;
    calls->arguments[4] = (uintptr_t)darwin_link_program_vars();
    calls->loading = false;
    return true;
}

static void announce_ready(void) {
    mach_port_t events;
    if (darwin_client_ready(worker_process.broker, &darwin_guest.jit, &events) != 0) {
        _exit(0);
    }
    signals_attach(events);
    signals_publish();
}

static bool suspended;
static sigset_t pending;

// Runs on the stack of the program in a critical section.
static void run_program(void *context) {
    const sigset_t mask = thread_self()->mask;
    bool replacing = context;
    int count = 0;
    int error = finish_arguments(&count);
    if (!error) {
        *_NSGetArgc() = count;
        *_NSGetArgv() = darwin_guest.argv;
        const char *name = strrchr(darwin_guest.exec_path, '/');
        *_NSGetProgname() = name ? (char *)name + 1 : darwin_guest.exec_path;
        libc_start(darwin_guest.envp);
        stdio_start();
    }
    bool loaded = !error && !darwin_guest.proxy && load_program();
    if (replacing) {
        signals_resume();
        signals_publish_executed();
    } else {
        for (int number = 1; number < NSIG; ++number) {
            if (pending & sigmask(number)) {
                signals_raise(number);
            }
        }
        announce_ready();
        if (suspended) {
            guest_kill(worker_process.id, SIGSTOP);
        }
    }
    if (!error && darwin_guest.proxy) {
        struct rlimit limit;
        if (getrlimit(RLIMIT_NOFILE, &limit) == 0) {
            program_limit_changed(RLIMIT_NOFILE, &limit);
        }
        signals_unblock_async(&mask);
        darwin_command_proxy();
    }
    int fd_error = darwin_fd_enter() ?: darwin_process_apply(&darwin_guest.attributes);
    if (!error) {
        error = fd_error;
    }
    if (error || !loaded) {
        if (error) {
            darwin_log("%s: %s\n", darwin_guest.path, strerror(error));
        }
        worker_exit(126);
    }
    darwin_ports_start();
    signals_unblock_async(&mask);
    glue_calls();
}

// Returns the exit status of a program that could not start.
static int enter_program(sigset_t mask, sigset_t ignored, bool replacing) {
    char *message = nullptr;
    int error = prepare_program(&message);
    if (error) {
        darwin_fd_enter();
        darwin_log("%s: %s\n", darwin_guest.path ?: "", message ?: strerror(error));
        free(message);
        return error == ENOENT ? 127 : 126;
    }
    arc4random_buf(&worker_control->stack_guard, sizeof(worker_control->stack_guard));
    worker_control->stack_guard &= ~(uintptr_t)0xFF;
    signals_start(ignored);
    error = threads_start(MAIN_STACK_SIZE);
    if (error) {
        darwin_fd_enter();
        darwin_log("%s: cannot map the stack: %s\n", darwin_guest.path, strerror(error));
        return 126;
    }
    thread_self()->mask = mask & ~(sigmask(SIGKILL) | sigmask(SIGSTOP));
    worker_switch_stack(thread_self()->stack_top, run_program, replacing ? &worker_process : nullptr);
}

int program_launch(darwin_assignment *assignment, char **error_message) {
    const launch_program *launch = assignment->data;
    int error = payload_take_files(assignment->ports, launch->fds, launch->state.fd_count,
                                   launch->state.has_virtual_cwd, error_message)
                    ?: darwin_error(error_message, "receive", "the open files",
                                    darwin_vfd_import(worker_process.id, launch->state.transfer));
    if (error) {
        return error;
    }
    darwin_self = &darwin_runtime.registry->slots[launch->state.slot];
    error = darwin_error(error_message, "publish", "the process", darwin_slot_publish(darwin_self, worker_process.id));
    if (!error && launch->set_session && guest_setsid() < 0) {
        error = darwin_error(error_message, "start", "a session", errno);
    }
    if (!error && launch->set_group && guest_setpgid(0, launch->group) != 0) {
        error = darwin_error(error_message, "join", "the process group", errno);
    }
    if (error) {
        return error;
    }
    payload_apply_state(&launch->state);
    sigset_t mask = launch->state.mask, ignored = launch->ignored;
    suspended = launch->suspended;
    worker_process.previous = launch->used;
    pending = launch->pending;
    darwin_client_assignment_dispose(assignment);
    // The process exists, and reports a failure as a program would.
    int status = enter_program(mask, ignored, false);
    announce_ready();
    worker_exit(status);
}

void program_replace(void) {
    static launch_fd files[DARWIN_MAX_FILES];
    uint32_t count = darwin_fd_states_collect(files);
    sigset_t mask = thread_self()->mask, ignored = signals_ignored();
    darwin_vfd_saved *saved = darwin_vfd_save_for_replace();
    program_discard();
    darwin_vfd_restore_after_replace(saved);
    darwin_fd_states_import(files, count);
    int status = enter_program(mask, ignored, true);
    signals_resume();
    worker_exit(status);
}

// MARK: - Ending

void program_close_files(bool only_close_on_exec) {
    darwin_vfd_close_all(only_close_on_exec);
    static darwin_fd_info files[8192];
    uint64_t mask = host_files_mask_64();
    bool found;
    do {
        found = false;
        int size = proc_pidinfo((getpid)(), XNU_PROC_PIDLISTFDS, 0, files, sizeof(files));
        for (int index = 0; index < size / (int)sizeof(*files); ++index) {
            int fd = files[index].fd;
            if (!darwin_fd_public(fd) || program_host_file(fd) || darwin_vfd_is_virtual(fd)) {
                continue;
            }
            if (!darwin_fd_listed(fd, files[index].type)) {
                worker_taint();
                if ((unsigned)fd < 64) {
                    mask |= 1ULL << fd;
                }
                continue;
            }
            int flags = only_close_on_exec ? fcntl(fd, F_GETFD) : FD_CLOEXEC;
            if (flags >= 0 && (flags & FD_CLOEXEC)) {
                darwin_fd_discard(fd);
                found |= size == sizeof(files);
            }
        }
    } while (found);
    if (!only_close_on_exec) {
        idle_fd_mask = mask;
    }
}

void program_discard(void) {
    static char *none[] = {nullptr};
    static char empty[] = "";
    darwin_kqueue_close_all();
    terminals_reset();
    semaphores_reset();
    stdio_discard();
    libc_discard();
    signals_leave_alternate_stack();
    sigaltstack(&(stack_t){.ss_flags = SS_DISABLE}, nullptr);
    *_NSGetArgc() = 0;
    *_NSGetArgv() = none;
    *_NSGetProgname() = empty;
    worker_reset_locks();
    darwin_xpc_reset();
    darwin_ports_reset();
    calls_reset();
    threads_reset();
    darwin_vfd_reset_mmaps();
    memcpy((void *)ARENA_VARIABLES, initial_variables, variables_size);
    arena_reset();
    heap_reset();
    worker_control->fork_generation = 0;
}

void program_reset_limits(void) {
    if (limits_dirty) {
        for (int resource = 0; resource < RLIM_NLIMITS; ++resource) {
            if (memcmp(&cached_limits[resource], &initial_limits[resource], sizeof(struct rlimit)) != 0) {
                if (setrlimit(resource, &initial_limits[resource]) == 0) {
                    if (resource == RLIMIT_NOFILE) {
                        darwin_fd_limit_updated(&initial_limits[resource]);
                    }
                    cached_limits[resource] = initial_limits[resource];
                }
            }
        }
        limits_dirty = false;
    }
    darwin_leave_host_directory(false);
}

void program_record_files(void) {
    darwin_fd_info files[FD_SETSIZE];
    int size = proc_pidinfo((getpid)(), XNU_PROC_PIDLISTFDS, 0, files, sizeof(files));
    for (int index = 0; index < size / (int)sizeof(*files); ++index) {
        if (files[index].fd > STDERR_FILENO && files[index].fd < FD_SETSIZE) {
            FD_SET(files[index].fd, &host_files);
        }
    }
}

static arena_source_key image_source_key(const darwin_image *image) {
    return (arena_source_key){
        .dev = image->dev,
        .ino = image->ino,
        .file_size = (off_t)image->file_size,
        .mtime_sec = image->mtime.tv_sec,
        .mtime_nsec = image->mtime.tv_nsec,
        .ctime_sec = image->ctime.tv_sec,
        .ctime_nsec = image->ctime.tv_nsec,
        .slice_offset = image->slice - image->file,
        .slice_size = image->slice_size,
    };
}

static bool image_base_occupied(uintptr_t base) {
    if (arena_slot_active(base)) {
        return true;
    }
    for (size_t index = 0; index < darwin_images.count; ++index) {
        if (darwin_images.items[index]->base == base) {
            return true;
        }
    }
    return false;
}

static int prepare_mapping(const darwin_image *image, int source, darwin_mapping *out, char **error_message) {
    arena_source_key key = image_source_key(image);
    arena_cached_image cached;
    if (arena_can_activate_image() && arena_find_cached_by_source(&key, &cached) && cached.size >= image->size &&
        !image_base_occupied((uintptr_t)cached.base)) {
        int cached_fd =
            darwin_vfd_is_virtual(source) && cached.data_offset >= 0 ? arena_dup_cached_fd(cached.image_id) : -1;
        int data_fd = cached_fd >= 0 ? cached_fd : source;
        off_t data_offset = cached_fd >= 0 ? cached.data_offset : key.slice_offset;
        *out = (darwin_mapping){
            .fd = data_fd,
            .slice_offset = data_offset,
            .allow_anonymous = false,
            .source_fd = data_fd,
            .source_slice_offset = data_offset,
            .image_id = cached.image_id,
            .slot_base = (uintptr_t)cached.base,
            .slot_size = (size_t)cached.size,
            .exec_cached = true,
            .source_key = key,
        };
        return 0;
    }
    darwin_prepared_image prepared = {.fd = -1};
    struct stat status;
    bool is_virtual = darwin_vfd_is_virtual(source);
    if ((is_virtual ? darwin_vfd_fstat(source, &status) : fstat(source, &status)) != 0) {
        return errno;
    }
    if (is_virtual) {
        darwin_vfd_file file;
        if (darwin_vfd_get_file(source, &file)) {
            status.st_dev = fs_client_device(file.client);
        }
    }
    int error = darwin_client_sign_prepare(worker_process.broker, is_virtual ? -1 : source, &status, key.slice_offset,
                                           image->slice_size, image->size, &prepared, error_message);
    if (error) {
        return error;
    }
    if (prepared.fd >= 0) {
        int lifted = darwin_fd_private(prepared.fd);
        if (lifted < 0) {
            return errno;
        }
        prepared.fd = lifted;
    }
    int code_fd = prepared.fd >= 0 ? prepared.fd : source;
    off_t code_offset = prepared.fd >= 0 ? 0 : key.slice_offset;
    int data_fd = is_virtual && prepared.fd >= 0 ? prepared.fd : source;
    off_t data_offset = is_virtual && prepared.fd >= 0 ? 0 : key.slice_offset;
    bool allow_anonymous = prepared.fd < 0;
    if (!prepared.slot_base || !prepared.image_id || prepared.slot_size < image->size ||
        !arena_image_range((uintptr_t)prepared.slot_base, (size_t)prepared.slot_size) || !arena_can_activate_image() ||
        image_base_occupied((uintptr_t)prepared.slot_base)) {
        worker_taint();
        *out = (darwin_mapping){
            .fd = code_fd,
            .slice_offset = code_offset,
            .allow_anonymous = allow_anonymous,
            .source_fd = data_fd,
            .source_slice_offset = data_offset,
            .source_key = key,
        };
        return 0;
    }
    if (arena_find_cached_by_id(prepared.image_id, &cached) && cached.base == prepared.slot_base &&
        cached.size == prepared.slot_size) {
        off_t cached_data_offset = prepared.fd >= 0 ? 0 : key.slice_offset;
        if (is_virtual && prepared.fd < 0) {
            int backing_fd = -1;
            off_t backing_offset = 0;
            cached_data_offset =
                darwin_vfd_single_extent(source, (uint64_t)status.st_size, &backing_fd, &backing_offset)
                    ? backing_offset + key.slice_offset
                    : -1;
        }
        arena_cache_update_source(prepared.image_id, &key, cached_data_offset);
        if (!is_virtual && prepared.fd >= 0) {
            close(prepared.fd);
        }
        *out = (darwin_mapping){
            .fd = data_fd,
            .slice_offset = data_offset,
            .allow_anonymous = false,
            .source_fd = data_fd,
            .source_slice_offset = data_offset,
            .image_id = prepared.image_id,
            .slot_base = (uintptr_t)prepared.slot_base,
            .slot_size = (size_t)prepared.slot_size,
            .exec_cached = true,
            .source_key = key,
        };
        return 0;
    }
    if (!arena_can_cache_image()) {
        worker_taint();
        *out = (darwin_mapping){
            .fd = code_fd,
            .slice_offset = code_offset,
            .allow_anonymous = allow_anonymous,
            .source_fd = data_fd,
            .source_slice_offset = data_offset,
            .source_key = key,
        };
        return 0;
    }
    *out = (darwin_mapping){
        .fd = code_fd,
        .slice_offset = code_offset,
        .allow_anonymous = allow_anonymous,
        .source_fd = data_fd,
        .source_slice_offset = data_offset,
        .image_id = prepared.image_id,
        .slot_base = (uintptr_t)prepared.slot_base,
        .slot_size = (size_t)prepared.slot_size,
        .exec_cached = false,
        .source_key = key,
    };
    return 0;
}

static int connect_volume(dev_t device, fs_link *link) {
    darwin_fs_attachment fs;
    int error = darwin_client_fs_attach(worker_process.broker, device, &fs);
    if (error) {
        return -error;
    }
    mach_vm_address_t shm = 0, ring = 0;
    kern_return_t result = mach_vm_map(mach_task_self(), &shm, fs.shm_size, 0, VM_FLAGS_ANYWHERE, fs.shm_ro_entry, 0,
                                       false, VM_PROT_READ, VM_PROT_READ, VM_INHERIT_NONE);
    if (result == KERN_SUCCESS) {
        result = mach_vm_map(mach_task_self(), &ring, fs.ring_size, 0, VM_FLAGS_ANYWHERE, fs.ring_rw_entry, 0, false,
                             VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
    }
    mach_port_deallocate(mach_task_self(), fs.shm_ro_entry);
    mach_port_deallocate(mach_task_self(), fs.ring_rw_entry);
    if (result != KERN_SUCCESS) {
        if (shm) {
            mach_vm_deallocate(mach_task_self(), shm, fs.shm_size);
        }
        (close)(fs.doorbell_fd);
        (close)(fs.vnode_fd);
        (close)(fs.image_ro_fd);
        return -ENOMEM;
    }
    *link = (fs_link){
        .shm = (fs_shm_header *)shm,
        .shm_size = fs.shm_size,
        .ring = (fs_ring_header *)ring,
        .ring_size = fs.ring_size,
        .doorbell_fd = fs.doorbell_fd,
        .vnode_fd = fs.vnode_fd,
        .image_fd = fs.image_ro_fd,
    };
    return 0;
}

int program_init(char **error_message) {
    fs_clients_init(darwin_runtime.run_path, connect_volume);
    // The descriptors of the runner must leave the numbers of a program free.
    int error = init_files(error_message);
    if (error) {
        return error;
    }
    darwin_fd_enter();
    for (int resource = 0; resource < RLIM_NLIMITS; ++resource) {
        getrlimit(resource, &initial_limits[resource]);
        cached_limits[resource] = initial_limits[resource];
    }
    limits_dirty = false;
    darwin_mapping_prepare = prepare_mapping;
    darwin_unwind_init();
    darwin_objc_init();
    darwin_users_init(&darwin_runtime);
    // What was set until now belongs to the worker, although some of it is among the variables.
    return darwin_mounts_attach(error_message)
               ?: darwin_error(error_message, "save", "the program state", save_variables());
}
