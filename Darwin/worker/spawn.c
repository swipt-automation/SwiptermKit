#include "worker/spawn.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "shared/allocation.h"
#include "shared/fs_client.h"
#include "worker/control.h"
#include "worker/process.h"
#include "worker/program.h"
#include "worker/threads.h"

#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <string.h>
#include <unistd.h>

enum : short {
    // Private attributes of XNU.
    SPAWN_SETSID = 0x0400,
};

static sigset_t mask_of(const darwin_spawn_request *request) {
    return request->flags & POSIX_SPAWN_SETSIGMASK ? request->mask : thread_current()->mask;
}

static qos_class_t clamp_of(const darwin_spawn_request *request) {
    return request->qos_clamp == QOS_CLASS_UNSPECIFIED ? threads_qos_clamp : request->qos_clamp;
}

static process_attributes attributes_of(const darwin_spawn_request *request) {
    return (process_attributes){
        .set_group = (request->flags & POSIX_SPAWN_SETPGROUP) != 0,
        .set_session = (request->flags & SPAWN_SETSID) != 0,
        .suspended = (request->flags & POSIX_SPAWN_START_SUSPENDED) != 0,
        .group = request->group,
    };
}

static launch_fd describe(const darwin_spawn_file *file) {
    return (launch_fd){.fd = file->target,
                       .fd_flags = file->close_on_fork ? FD_CLOFORK : 0,
                       .state = darwin_fd_state_export(file->source)};
}

// Adds what the new program gets, which is what the calling one has without `files`.
static int add_files(const darwin_spawn_files *files, short flags, payload_ports *ports, launch_state *state,
                     launch_fd **fds) {
    int error = files ? darwin_vfd_export_spawn(files, flags, &state->transfer)
                      : darwin_vfd_export_transfer(false, &state->transfer);
    if (error) {
        return error;
    }
    int directory = files ? files->dirfd : AT_FDCWD;
    state->has_virtual_cwd =
        directory == AT_FDCWD ? darwin_vfd_get_cwd(&(darwin_vfd_file){}) : darwin_vfd_is_virtual(directory);
    if (!state->has_virtual_cwd && (error = payload_directory(ports, directory))) {
        return error;
    }
    if (!files) {
        return payload_open_files(ports, fds, &state->fd_count, false);
    }
    *fds = process_malloc(files->file_count * sizeof(**fds));
    if (!*fds) {
        return ENOMEM;
    }
    for (size_t index = 0; index < files->file_count; ++index) {
        const darwin_spawn_file *file = &files->files[index];
        // The kinds that no other process can have end here.
        if (darwin_spawn_file_passes(file, flags) && !darwin_vfd_is_virtual(file->source) &&
            payload_add_file(ports, file->source) == 0) {
            (*fds)[state->fd_count++] = describe(file);
        }
    }
    return 0;
}

// Runs `send` with the assignment.
static int send_program(launch_program launch, const darwin_spawn_files *files, short flags,
                        int (^send)(const darwin_payload *payload)) {
    payload_ports ports = {};
    launch_fd *fds = nullptr;
    int error = add_files(files, flags, &ports, &launch.state, &fds);
    if (!error) {
        size_t fds_size = launch.state.fd_count * sizeof(*fds);
        launch_program *data = process_malloc(sizeof(launch) + fds_size);
        if (data) {
            *data = launch;
            memcpy(data->fds, fds, fds_size);
            error = send(&(darwin_payload){
                .data = data, .size = sizeof(launch) + fds_size, .ports = ports.items, .port_count = ports.count});
        } else {
            error = ENOMEM;
        }
        process_free(data);
    }
    if (error) {
        fs_transfer_abort(launch.state.transfer);
    }
    payload_ports_free(&ports);
    process_free(fds);
    return error;
}

int worker_spawn(const darwin_slot *slot, const darwin_spawn_request *request, const darwin_spawn_files *files,
                 const darwin_jit_traits *jit, pid_t *process) {
    launch_program launch = {
        .jit = *jit,
        .ignored = signals_ignored() & ~request->defaults,
        .attributes = attributes_of(request),
    };
    payload_state(&launch.state, slot, mask_of(request));
    launch.state.qos_clamp = clamp_of(request);
    return send_program(launch, files, request->flags, ^int(const darwin_payload *payload) {
        return darwin_client_spawn(worker_process.broker, payload, process);
    });
}

// MARK: - Replacing the program

// Host code of this worker can use a number that the new program gets.
static bool files_fit(const darwin_spawn_files *files) {
    bool fit = true;
    for (size_t index = 0; files && fit && index < files->file_count; ++index) {
        fit = darwin_fd_visible(files->files[index].target);
    }
    return fit;
}

bool worker_replace_begin(const darwin_spawn_request *request, const darwin_spawn_files *files,
                          const darwin_jit_traits *jit) {
    bool stays = !worker_tainted && clamp_of(request) == threads_qos_clamp && threads_all_exited() &&
                 !program_has_guarded_files() && files_fit(files) &&
                 !darwin_client_prefers_jit(worker_process.broker, jit);
    if (stays) {
        signals_pause();
    } else {
        worker_taint();
        signals_settle();
    }
    darwin_gates_close(true);
    return stays;
}

static int replace_here(const darwin_spawn_request *request, const darwin_spawn_files *files) {
    if (darwin_directory_hand_over(files ? files->dirfd : AT_FDCWD) != 0) {
        return errno;
    }
    if (files) {
        int error = darwin_spawn_files_apply(files, request->flags);
        if (error) {
            return error;
        }
        for (int number = 1; number < NSIG; ++number) {
            if (request->defaults & sigmask(number)) {
                guest_sigaction(number, &(struct sigaction){}, nullptr);
            }
        }
        thread_current()->mask = mask_of(request);
    }
    worker_process.attributes = attributes_of(request);
    program_close_files(true);
    darwin_gates_open();
    return 0;
}

static int move(const darwin_spawn_request *request, const darwin_spawn_files *files, const darwin_jit_traits *jit) {
    launch_program launch = {
        .jit = *jit,
        .ignored = signals_ignored() & ~request->defaults,
        .attributes = attributes_of(request),
        .pending = signals_pending(),
    };
    process_usage(&launch.used);
    payload_state(&launch.state, darwin_self, mask_of(request));
    launch.state.qos_clamp = clamp_of(request);
    int error = send_program(launch, files, request->flags, ^int(const darwin_payload *payload) {
        return darwin_client_exec_prepare(worker_process.broker, payload);
    });
    if (error) {
        return error;
    }
    // The process goes on in the other worker, or ends with this one.
    darwin_client_exec_commit(worker_process.broker);
    (_exit)(0);
}

int worker_replace(const darwin_spawn_request *request, const darwin_spawn_files *files, const darwin_jit_traits *jit,
                   bool stays) {
    return stays ? replace_here(request, files) : move(request, files, jit);
}

void worker_replace_failed(bool stays) {
    darwin_gates_open();
    if (stays) {
        signals_resume();
    }
}
