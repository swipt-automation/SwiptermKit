#include "worker/spawn.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/kqueue.h"
#include "runner/filesystem/vfd.h"
#include "shared/fs_client.h"
#include "worker/control.h"
#include "worker/process.h"
#include "worker/program.h"
#include "worker/threads.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread/spawn.h>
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
    qos_class_t qos_clamp;
} spawn_options;

static int read_options(const posix_spawnattr_t *attributes, spawn_options *options) {
    const guest_thread *thread = thread_self();
    *options = (spawn_options){.mask = thread ? thread->mask : 0, .qos_clamp = threads_qos_clamp()};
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
    qos_class_t clamp;
    if (!error && !(error = posix_spawnattr_get_qos_class_np(attributes, &clamp)) && clamp != QOS_CLASS_UNSPECIFIED) {
        options->qos_clamp = clamp;
    }
    return error;
}

static launch_fd describe(const darwin_spawn_file *file) {
    return (launch_fd){.fd = file->target,
                       .fd_flags = file->close_on_fork ? FD_CLOFORK : 0,
                       .state = darwin_fd_state_export(file->source)};
}

static int send_program(const darwin_slot *slot, const darwin_spawn_files *files, const spawn_options *options,
                        payload_ports *ports, launch_program *launch, pid_t *process) {
    payload_state(&launch->state, slot, options->mask);
    launch->state.qos_clamp = options->qos_clamp;
    launch->ignored = signals_ignored() & ~options->defaults;
    launch->set_group = (options->flags & POSIX_SPAWN_SETPGROUP) != 0;
    launch->group = options->group;
    launch->set_session = (options->flags & SPAWN_SETSID) != 0;
    launch->suspended = (options->flags & POSIX_SPAWN_START_SUSPENDED) != 0;
    int error = darwin_vfd_export_spawn(files, options->flags, &launch->state.transfer);
    if (!error) {
        launch->state.has_virtual_cwd =
            files->dirfd == AT_FDCWD ? darwin_vfd_get_cwd(&(darwin_vfd_file){}) : darwin_vfd_is_virtual(files->dirfd);
        if (!launch->state.has_virtual_cwd) {
            error = payload_directory(ports, files->dirfd);
        }
    }
    for (size_t index = 0; index < files->file_count && !error; ++index) {
        const darwin_spawn_file *file = &files->files[index];
        // The kinds that no other process can have, such as a kqueue, end here.
        if (darwin_spawn_file_passes(file, options->flags) && !darwin_vfd_is_virtual(file->source) &&
            payload_add_file(ports, file->source) == 0) {
            launch->fds[launch->state.fd_count++] = describe(file);
        }
    }
    if (error) {
        fs_transfer_abort(launch->state.transfer);
        return error;
    }
    darwin_payload payload = {
        .data = launch,
        .size = sizeof(*launch) + launch->state.fd_count * sizeof(launch_fd),
        .ports = ports->items,
        .port_count = ports->count,
    };
    error = darwin_client_spawn(worker_process.broker, &payload, process);
    if (error) {
        fs_transfer_abort(launch->state.transfer);
    }
    return error;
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
    darwin_vfd_file *virtual_files = calloc(files->file_count, sizeof(*virtual_files));
    int *virtual_flags = calloc(files->file_count, sizeof(int));
    launch_fd *passed = malloc(files->file_count * sizeof(*passed));
    size_t count = 0, passed_count = 0;
    int error = files->file_count && (!copies || !virtual_files || !virtual_flags || !passed) ? ENOMEM : 0;
    for (; count < files->file_count && !error; ++count) {
        const darwin_spawn_file *file = &files->files[count];
        copies[count] = -1;
        if (!darwin_spawn_file_passes(file, flags) || darwin_kqueue_contains(file->source)) {
            continue;
        }
        passed[passed_count++] = describe(file);
        if (darwin_vfd_is_virtual(file->source)) {
            darwin_vfd_file opened;
            if (!darwin_vfd_get_file(file->source, &opened)) {
                error = EBADF;
                break;
            }
            off_t pos = darwin_vfd_lseek(file->source, 0, SEEK_CUR);
            if (pos >= 0) {
                int prom_err = fs_client_promote_ofd(opened.client, opened.ofd_id, pos);
                if (prom_err < 0) {
                    error = -prom_err;
                    break;
                }
            }
            int dup_err = fs_client_dup_ofd(opened.client, opened.ofd_id);
            if (dup_err < 0) {
                error = -dup_err;
                break;
            }
            virtual_files[count] = opened;
            virtual_flags[count] = darwin_vfd_get_status_flags(file->source);
        } else {
            copies[count] = darwin_fd_reserve(file->source);
            error = copies[count] < 0 ? errno : 0;
        }
    }
    if (!error && files->dirfd != AT_FDCWD) {
        if (darwin_vfd_is_virtual(files->dirfd)) {
            darwin_vfd_file directory;
            if (!darwin_vfd_get_file(files->dirfd, &directory)) {
                error = EBADF;
            } else if (darwin_vfd_set_cwd(&directory, false) != 0) {
                error = errno;
            }
        } else if (fchdir(files->dirfd) != 0) {
            error = errno;
        } else {
            darwin_vfd_clear_cwd(false);
        }
    }
    if (!error) {
        program_close_files(false);
    }
    for (size_t index = 0; index < count; ++index) {
        if (copies[index] >= 0) {
            if (!error && darwin_fd_copy(copies[index], files->files[index].target,
                                         files->files[index].close_on_fork ? FD_CLOFORK : 0) < 0) {
                error = errno;
            }
            close(copies[index]);
        } else if (virtual_files[index].client != nullptr) {
            if (!error) {
                if (darwin_vfd_install_at(files->files[index].target, &virtual_files[index], virtual_flags[index],
                                          false, files->files[index].close_on_fork) < 0) {
                    error = errno;
                    fs_client_close(virtual_files[index].client, virtual_files[index].ofd_id);
                }
            } else {
                fs_client_close(virtual_files[index].client, virtual_files[index].ofd_id);
            }
        }
    }
    if (!error) {
        darwin_fd_states_import(passed, passed_count);
    }
    free(passed);
    free(virtual_flags);
    free(virtual_files);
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
    if (worker_tainted || options.qos_clamp != threads_qos_clamp() || !threads_all_exited() ||
        program_has_guarded_files() || darwin_client_prefers_jit(worker_process.broker, jit)) {
        worker_taint();
        sigset_t mask;
        signals_block_async(&mask);
        signals_settle();
        launch_program launch = {
            .jit = *jit,
            .ignored = signals_ignored() & ~options.defaults,
            .suspended = (options.flags & POSIX_SPAWN_START_SUSPENDED) != 0,
            .pending = signals_pending(),
        };
        payload_state(&launch.state, darwin_self, options.mask);
        launch.state.qos_clamp = options.qos_clamp;
        launch_fd *fds = malloc(files->file_count * sizeof(*fds));
        payload_ports ports = {};
        error = darwin_vfd_export_spawn(files, options.flags, &launch.state.transfer);
        if (!error) {
            launch.state.has_virtual_cwd = files->dirfd == AT_FDCWD ? darwin_vfd_get_cwd(&(darwin_vfd_file){})
                                                                    : darwin_vfd_is_virtual(files->dirfd);
            if (!launch.state.has_virtual_cwd) {
                error = payload_directory(&ports, files->dirfd);
            }
        }
        for (size_t index = 0; index < files->file_count && !error; ++index) {
            const darwin_spawn_file *file = &files->files[index];
            if (darwin_spawn_file_passes(file, options.flags) && !darwin_vfd_is_virtual(file->source) &&
                payload_add_file(&ports, file->source) == 0) {
                fds[launch.state.fd_count++] = describe(file);
            }
        }
        if (!error) {
            error = worker_exec_move(&launch, fds, &ports);
        }
        if (error) {
            fs_transfer_abort(launch.state.transfer);
        }
        payload_ports_free(&ports);
        free(fds);
        signals_unblock_async(&mask);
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
    if (options.flags & POSIX_SPAWN_START_SUSPENDED) {
        guest_kill(guest_getpid(), SIGSTOP);
    }
    return worker_exec(jit);
}
