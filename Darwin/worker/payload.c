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
        size = proc_pidinfo((getpid)(), XNU_PROC_PIDLISTFDS, 0, files, capacity);
        if (size < capacity) {
            *files_out = files;
            return size > 0 ? size / (int)sizeof(*files) : 0;
        }
        capacity *= 2;
        darwin_fd_info *grown =
            files == stack_files ? runtime_malloc((size_t)capacity) : runtime_reallocf(files, (size_t)capacity);
        if (!grown) {
            if (files != stack_files) {
                runtime_free(files);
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
        runtime_free(files);
    }
    errno = saved;
    return found;
}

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
DARWIN_ENTRY(program_close_files)

// MARK: - Payloads

void payload_add_port(payload_ports *ports, mach_port_t port) {
    if (ports->count == ports->capacity) {
        ports->capacity = MAX(ports->capacity * 2, 16);
        ports->items = process_realloc(ports->items, ports->capacity * sizeof(*ports->items));
    }
    ports->items[ports->count++] = port;
}

void payload_ports_free(payload_ports *ports) {
    for (size_t index = 0; index < ports->count; ++index) {
        mach_port_deallocate(mach_task_self(), ports->items[index]);
    }
    process_free(ports->items);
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
    launch_fd *fds = process_malloc((size_t)count * sizeof(*fds));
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
    runtime_free(files);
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
        .umask = umask(0),
        .qos_clamp = threads_qos_clamp,
        .has_limits = program_limits_changed,
    };
    strlcpy(state->name, slot->name, sizeof(state->name));
    umask(state->umask);
    if (program_limits_changed) {
        memcpy(state->limits, program_limits, sizeof(state->limits));
    }
}
