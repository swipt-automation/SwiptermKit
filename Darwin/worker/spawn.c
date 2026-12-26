#include "worker/spawn.h"

#include "runner/filesystem/descriptors.h"
#include "worker/control.h"
#include "worker/process.h"
#include "worker/program.h"
#include "worker/terminal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum : short {
    // Private attributes of XNU.
    SPAWN_SETSID = 0x0400,
};

typedef struct {
    short flags;
    pid_t group;
    sigset_t defaults;
    sigset_t mask;
} spawn_options;

static int read_options(const posix_spawnattr_t *attributes, spawn_options *options) {
    const guest_thread *thread = thread_self();
    *options = (spawn_options){.mask = thread ? thread->mask : 0};
    if (!attributes) {
        return 0;
    }
    int error = posix_spawnattr_getflags(attributes, &options->flags);
    if (!error && (options->flags & POSIX_SPAWN_SETPGROUP)) {
        error = posix_spawnattr_getpgroup(attributes, &options->group);
    }
    if (!error && (options->flags & POSIX_SPAWN_SETSIGDEF)) {
        error = posix_spawnattr_getsigdefault(attributes, &options->defaults);
    }
    if (!error && (options->flags & POSIX_SPAWN_SETSIGMASK)) {
        error = posix_spawnattr_getsigmask(attributes, &options->mask);
    }
    return error;
}

static bool passes(const darwin_spawn_file *file, short flags) {
    return !file->close_on_exec && !(file->untouched && (flags & POSIX_SPAWN_CLOEXEC_DEFAULT));
}

static int send_program(const darwin_slot *slot, const darwin_spawn_files *files, const spawn_options *options,
                        payload_ports *ports, launch_program *launch, pid_t *process) {
    payload_state(&launch->state, slot, options->mask);
    launch->ignored = signals_ignored() & ~options->defaults;
    launch->set_group = (options->flags & POSIX_SPAWN_SETPGROUP) != 0;
    launch->group = options->group;
    launch->set_session = (options->flags & SPAWN_SETSID) != 0;
    launch->suspended = (options->flags & POSIX_SPAWN_START_SUSPENDED) != 0;
    int error = payload_directory(ports, files->dirfd);
    for (size_t index = 0; index < files->file_count && !error; ++index) {
        const darwin_spawn_file *file = &files->files[index];
        // The kinds that no other process can have, such as a kqueue, end here.
        if (passes(file, options->flags) && payload_add_file(ports, file->source) == 0) {
            launch->fds[launch->state.fd_count++] = (launch_fd){
                .fd = file->target,
                .non_terminal = terminal_is_non_terminal(file->source),
            };
        }
    }
    if (error) {
        return error;
    }
    darwin_payload payload = {
        .data = launch,
        .size = sizeof(*launch) + launch->state.fd_count * sizeof(launch_fd),
        .ports = ports->items,
        .port_count = ports->count,
    };
    return darwin_client_spawn(worker_process.broker, &payload, process);
}

int worker_spawn(const darwin_slot *slot, const darwin_spawn_files *files, const posix_spawnattr_t *attributes,
                 const darwin_jit_traits *jit, pid_t *process) {
    spawn_options options;
    int error = read_options(attributes, &options);
    if (error) {
        return error;
    }
    launch_program *launch = calloc(1, sizeof(*launch) + files->file_count * sizeof(launch_fd));
    launch->jit = *jit;
    payload_ports ports = {};
    error = send_program(slot, files, &options, &ports, launch, process);
    payload_ports_free(&ports);
    free(launch);
    return error;
}

static int replace_files(const darwin_spawn_files *files, short flags) {
    int *copies = malloc(files->file_count * sizeof(int));
    size_t count = 0;
    int error = 0;
    for (; count < files->file_count && !error; ++count) {
        const darwin_spawn_file *file = &files->files[count];
        copies[count] = passes(file, flags) ? darwin_fd_reserve(file->source) : -1;
        error = passes(file, flags) && copies[count] < 0 ? errno : 0;
    }
    if (!error && files->dirfd != AT_FDCWD && fchdir(files->dirfd) != 0) {
        error = errno;
    }
    if (!error) {
        program_close_files(false);
    }
    for (size_t index = 0; index < count; ++index) {
        if (copies[index] >= 0) {
            if (!error && guest_dup2(copies[index], files->files[index].target) < 0) {
                error = errno;
            }
            close(copies[index]);
        }
    }
    free(copies);
    return error;
}

int worker_spawn_replace(const darwin_spawn_files *files, const posix_spawnattr_t *attributes,
                         const darwin_jit_traits *jit) {
    spawn_options options;
    int error = read_options(attributes, &options);
    if (!error && (options.flags & SPAWN_SETSID) && guest_setsid() < 0) {
        error = errno;
    }
    if (!error && (options.flags & POSIX_SPAWN_SETPGROUP) && guest_setpgid(0, options.group) != 0) {
        error = errno;
    }
    if (error) {
        return error;
    }
    if (worker_tainted || !threads_all_exited() || program_has_guarded_files() ||
        darwin_client_prefers_jit(worker_process.broker, jit)) {
        worker_taint();
        sigset_t mask;
        signals_block(&mask);
        signals_settle();
        launch_program launch = {
            .jit = *jit,
            .ignored = signals_ignored() & ~options.defaults,
            .suspended = (options.flags & POSIX_SPAWN_START_SUSPENDED) != 0,
        };
        sigpending(&launch.pending);
        payload_state(&launch.state, darwin_self, options.mask);
        launch_fd *fds = malloc(files->file_count * sizeof(*fds));
        payload_ports ports = {};
        error = payload_directory(&ports, files->dirfd);
        for (size_t index = 0; index < files->file_count && !error; ++index) {
            const darwin_spawn_file *file = &files->files[index];
            if (passes(file, options.flags) && payload_add_file(&ports, file->source) == 0) {
                fds[launch.state.fd_count++] = (launch_fd){
                    .fd = file->target,
                    .non_terminal = terminal_is_non_terminal(file->source),
                };
            }
        }
        if (!error) {
            error = worker_exec_move(&launch, fds, &ports);
        }
        payload_ports_free(&ports);
        free(fds);
        pthread_sigmask(SIG_SETMASK, &mask, nullptr);
        return error;
    }
    if ((error = replace_files(files, options.flags))) {
        return error;
    }
    for (int number = 1; number < NSIG; ++number) {
        if (options.defaults & sigmask(number)) {
            guest_sigaction(number, &(struct sigaction){}, nullptr);
        }
    }
    guest_sigmask(SIG_SETMASK, &options.mask, nullptr);
    return worker_exec(jit);
}
