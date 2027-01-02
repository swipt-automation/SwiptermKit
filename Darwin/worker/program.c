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
#include "shared/allocation.h"
#include "shared/descriptors.h"
#include "shared/directory.h"
#include "shared/fs_client.h"
#include "shared/gate.h"
#include "shared/log.h"
#include "worker/control.h"
#include "worker/glue.h"
#include "worker/handlers.h"
#include "worker/loop.h"
#include "worker/process.h"
#include "worker/semaphore.h"
#include "worker/shim.h"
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
    if (variables != (const uint8_t *)ARENA_VARIABLES || !(initial_variables = process_malloc(variables_size))) {
        return ENOEXEC;
    }
    memcpy(initial_variables, variables, variables_size);
    return 0;
}

// MARK: - Payloads

static struct rlimit initial_limits[RLIM_NLIMITS];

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
    DARWIN_HOST_BYPASS;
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

void payload_apply_state(const launch_state *state) {
    umask(state->umask);
    threads_set_qos_clamp(state->qos_clamp);
    if (!state->has_limits) {
        return;
    }
    for (int resource = 0; resource < RLIM_NLIMITS; ++resource) {
        const struct rlimit *limit = &state->limits[resource];
        if (memcmp(&program_limits[resource], limit, sizeof(*limit)) != 0) {
            if (setrlimit(resource, limit) == 0) {
                if (resource == RLIMIT_NOFILE) {
                    darwin_fd_limit_updated(limit);
                }
                if (limit->rlim_max < program_limits[resource].rlim_max) {
                    worker_taint();
                }
                program_limits[resource] = *limit;
                program_limits_changed = true;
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
    if (runtime_asprintf(&executable, "executable_path=%s", darwin_guest.exec_path) < 0) {
        return ENOMEM;
    }
    // Startup code finds envp and apple directly after argv.
    char **pointers = runtime_calloc(count + variables + 5, sizeof(char *));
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
            runtime_asprintf(&darwin_guest.exec_path, "%s/%s", directory, darwin_guest.exec_path) < 0) {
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

static bool join_group(const process_attributes *attributes) {
    return (!attributes->set_group || guest_setpgid(0, attributes->group) == 0) &&
           (!attributes->set_session || guest_setsid() >= 0);
}

static sigset_t pending;

// Runs on the stack of the program with its signals blocked.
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
    }
    if (!error && (loaded || darwin_guest.proxy) && !join_group(&worker_process.attributes)) {
        worker_terminate(SIGKILL);
    }
    if (worker_process.attributes.suspended) {
        guest_kill(worker_process.id, SIGSTOP);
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
        process_free(message);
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
                                   launch->state.has_virtual_cwd, error_message);
    if (error) {
        return error;
    }
    darwin_client_begin(worker_process.broker);
    error = darwin_error(error_message, "receive", "the open files",
                         darwin_vfd_import(worker_process.id, launch->state.transfer));
    if (error) {
        return error;
    }
    darwin_self = &darwin_runtime.registry->slots[launch->state.slot];
    error = darwin_error(error_message, "publish", "the process", darwin_slot_publish(darwin_self, worker_process.id));
    if (error) {
        return error;
    }
    worker_process.attributes = launch->attributes;
    if (assignment->kind != DARWIN_ASSIGNMENT_EXEC) {
        // The parent gets the error, which it can only while the program has not started.
        if (!join_group(&launch->attributes)) {
            return darwin_error(error_message, "join", "the process group", errno);
        }
        worker_process.attributes.set_group = worker_process.attributes.set_session = false;
    }
    payload_apply_state(&launch->state);
    sigset_t mask = launch->state.mask, ignored = launch->ignored;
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
    darwin_crash_report_reset();
    darwin_xpc_reset();
    darwin_ports_reset();
    calls_reset();
    threads_reset();
    darwin_vfd_reset_mmaps();
    memcpy((void *)ARENA_VARIABLES, initial_variables, variables_size);
    arena_reset();
    allocation_reset();
    worker_control->fork_generation = 0;
}

void program_reset_limits(void) {
    if (program_limits_changed) {
        for (int resource = 0; resource < RLIM_NLIMITS; ++resource) {
            if (memcmp(&program_limits[resource], &initial_limits[resource], sizeof(struct rlimit)) != 0) {
                if (setrlimit(resource, &initial_limits[resource]) == 0) {
                    if (resource == RLIMIT_NOFILE) {
                        darwin_fd_limit_updated(&initial_limits[resource]);
                    }
                    program_limits[resource] = initial_limits[resource];
                }
            }
        }
        program_limits_changed = false;
    }
    darwin_leave_host_directory(false);
}

void program_record_files(void) {
    darwin_fd_info files[FD_SETSIZE];
    int size = proc_pidinfo((getpid)(), XNU_PROC_PIDLISTFDS, 0, files, sizeof(files));
    for (int index = 0; index < size / (int)sizeof(*files); ++index) {
        if (files[index].fd > STDERR_FILENO && files[index].fd < FD_SETSIZE) {
            FD_SET(files[index].fd, &program_host_files);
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
    if (arena_find_cached_by_source(&key, &cached) && cached.size >= image->size &&
        !image_base_occupied((uintptr_t)cached.base)) {
        int fd = arena_dup_cached_fd(cached.image_id);
        if (fd < 0) {
            return -fd;
        }
        *out = (darwin_mapping){
            .fd = fd,
            .image_id = cached.image_id,
            .slot_base = (uintptr_t)cached.base,
            .slot_size = (size_t)cached.size,
            .exec_cached = true,
            .source_key = key,
        };
        return 0;
    }
    darwin_vfd_file file = {};
    bool is_virtual = darwin_vfd_is_virtual(source);
    if (is_virtual && !darwin_vfd_get_file(source, &file)) {
        return EBADF;
    }
    darwin_prepared_image prepared;
    int error = darwin_client_sign_prepare(worker_process.broker, is_virtual ? -1 : source,
                                           is_virtual ? fs_client_device(file.client) : 0, file.ino, key.slice_offset,
                                           image->slice_size, image->size, &prepared, error_message);
    if (error) {
        return error;
    }
    int fd = darwin_fd_private(prepared.fd);
    if (fd < 0) {
        return -fd;
    }
    arena_slot_state slot = ARENA_SLOT_TAKEN;
    if (prepared.image_id && prepared.slot_base && prepared.slot_size >= image->size &&
        arena_image_range((uintptr_t)prepared.slot_base, (size_t)prepared.slot_size) &&
        !image_base_occupied((uintptr_t)prepared.slot_base)) {
        slot = arena_check_slot(prepared.image_id, (uintptr_t)prepared.slot_base, (size_t)prepared.slot_size, &key);
    }
    if (slot == ARENA_SLOT_TAKEN) {
        worker_taint();
        *out = (darwin_mapping){.fd = fd};
        return 0;
    }
    *out = (darwin_mapping){
        .fd = fd,
        .image_id = prepared.image_id,
        .slot_base = (uintptr_t)prepared.slot_base,
        .slot_size = (size_t)prepared.slot_size,
        .exec_cached = slot == ARENA_SLOT_KNOWN,
        .source_key = key,
    };
    return 0;
}

int program_init(char **error_message) {
    fs_clients_init(darwin_runtime.run_path);
    // The descriptors of the runner must leave the numbers of a program free.
    int error = init_files(error_message);
    if (error) {
        return error;
    }
    darwin_fd_enter();
    for (int resource = 0; resource < RLIM_NLIMITS; ++resource) {
        getrlimit(resource, &initial_limits[resource]);
        program_limits[resource] = initial_limits[resource];
    }
    program_limits_changed = false;
    darwin_mapping_prepare = prepare_mapping;
    darwin_unwind_init();
    darwin_objc_init();
    darwin_users_init(&darwin_runtime);
    // What was set until now belongs to the worker, although some of it is among the variables.
    return darwin_mounts_attach(error_message)
               ?: darwin_error(error_message, "save", "the program state", save_variables());
}
