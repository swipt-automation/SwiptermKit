#include "worker/program.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/runtime.h"
#include "shared/allocation.h"
#include "shared/descriptors.h"
#include "shared/fs_client.h"
#include "shared/gate.h"
#include "worker/control.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/fileport.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

#include "shared/kernel_errno.h"

// MARK: - Descriptors

static uint64_t idle_fd_mask;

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
    uint64_t mask = host_files_mask_64();
    darwin_fd_info files[256];
    int size = HOST_CALL(proc_pidinfo((getpid)(), XNU_PROC_PIDLISTFDS, 0, files, sizeof(files)));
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
    return mask;
}
DARWIN_ENTRY(program_host_fd_mask)

uint64_t program_idle_fd_mask(void) {
    return idle_fd_mask;
}
DARWIN_ENTRY(program_idle_fd_mask)

static int list_process_fds(darwin_fd_info stack_files[256], darwin_fd_info **files_out) {
    darwin_fd_info *files = stack_files;
    int capacity = 256 * (int)sizeof(*files);
    int size;
    for (;;) {
        size = HOST_CALL(proc_pidinfo((getpid)(), XNU_PROC_PIDLISTFDS, 0, files, capacity));
        if (size < capacity) {
            *files_out = files;
            return size > 0 ? size / (int)sizeof(*files) : 0;
        }
        capacity *= 2;
        darwin_fd_info *grown;
        HOST_CALL((grown = runtime_reallocf(files == stack_files ? nullptr : files, (size_t)capacity)) ? 0 : -1);
        if (!grown) {
            *files_out = nullptr;
            return -ENOMEM;
        }
        files = grown;
    }
}

bool program_has_guarded_files(void) {
    darwin_fd_info stack_files[256];
    darwin_fd_info *files = nullptr;
    int count = list_process_fds(stack_files, &files);
    if (count < 0) {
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
        HOST_CALL((runtime_free(files), 0));
    }
    return found;
}

void program_close_files(bool only_close_on_exec) {
    darwin_vfd_close_all(only_close_on_exec);
    static darwin_fd_info files[8192];
    uint64_t mask = host_files_mask_64();
    bool found;
    do {
        found = false;
        int size = HOST_CALL(proc_pidinfo((getpid)(), XNU_PROC_PIDLISTFDS, 0, files, sizeof(files)));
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
            int flags = only_close_on_exec ? HOST_CALL(fcntl(fd, F_GETFD)) : FD_CLOEXEC;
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
DARWIN_ENTRY(program_close_files)

// MARK: - Payloads

void payload_add_port(payload_ports *ports, mach_port_t port) {
    if (ports->count == ports->capacity) {
        ports->capacity = MAX(ports->capacity * 2, 16);
        HOST_CALL((ports->items = process_realloc(ports->items, ports->capacity * sizeof(*ports->items))) ? 0 : -1);
    }
    ports->items[ports->count++] = port;
}

void payload_ports_free(payload_ports *ports) {
    for (size_t index = 0; index < ports->count; ++index) {
        mach_port_deallocate(mach_task_self(), ports->items[index]);
    }
    HOST_CALL((process_free(ports->items), 0));
    *ports = (payload_ports){};
}

int payload_add_file(payload_ports *ports, int fd) {
    mach_port_t port;
    int result = HOST_CALL(fileport_makeport(fd, &port));
    if (result < 0) {
        return -result;
    }
    payload_add_port(ports, port);
    return 0;
}

int payload_directory(payload_ports *ports, int fd) {
    int directory = fd == AT_FDCWD ? HOST_CALL(open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) : fd;
    if (directory < 0) {
        directory = HOST_CALL(open(".", O_SEARCH | O_CLOEXEC));
    }
    if (directory < 0) {
        return -directory;
    }
    int error = payload_add_file(ports, directory);
    if (directory != fd) {
        HOST_CALL(close(directory));
    }
    return error;
}

int payload_open_files(payload_ports *ports, launch_fd **fds_out, uint32_t *count_out, bool forking) {
    darwin_fd_info *files;
    int count = darwin_fd_list(&files);
    if (count < 0) {
        return -count;
    }
    launch_fd *fds;
    HOST_CALL((fds = process_malloc((size_t)count * sizeof(*fds))) ? 0 : -1);
    if (count && !fds) {
        HOST_CALL((runtime_free(files), 0));
        return ENOMEM;
    }
    uint32_t used = 0;
    for (int index = 0; index < count; ++index) {
        int fd = files[index].fd;
        if (darwin_vfd_is_virtual(fd)) {
            continue;
        }
        int flags = HOST_CALL(fcntl(fd, F_GETFD));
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
    HOST_CALL((runtime_free(files), 0));
    *fds_out = fds;
    *count_out = used;
    return 0;
}

void program_end_session(void) {
    darwin_vfd_reset();
    fs_clients_end();
}
DARWIN_ENTRY(program_end_session)

void payload_state(launch_state *state, const darwin_slot *slot, sigset_t mask) {
    *state = (launch_state){
        .slot = (uint32_t)darwin_slot_index(&darwin_runtime, slot),
        .mask = mask,
        .umask = (mode_t)HOST_CALL((int)umask(0)),
        .qos_clamp = threads_qos_clamp,
        .has_limits = program_limits_changed,
    };
    strlcpy(state->name, slot->name, sizeof(state->name));
    HOST_CALL((int)umask(state->umask));
    if (program_limits_changed) {
        memcpy(state->limits, program_limits, sizeof(state->limits));
    }
}
