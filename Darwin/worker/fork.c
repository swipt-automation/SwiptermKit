#include "worker/fork.h"

#include "broker/protocol.h"
#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/host.h"
#include "runner/loader/image.h"
#include "runner/loader/symbols.h"
#include "runner/process/credentials.h"
#include "runner/runtime.h"
#include "runner/system/ports.h"
#include "shared/allocation.h"
#include "shared/fs_client.h"
#include "shared/log.h"
#include "shared/mach_vm_compat.h"
#include "worker/control.h"
#include "worker/jit.h"
#include "worker/launch.h"
#include "worker/process.h"
#include "worker/program.h"
#include "worker/shim.h"
#include "worker/terminal.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>
#include <util.h>

extern int worker_fork(void);
extern int worker_raw_fork(void);
extern int worker_daemon(int, int);
extern int worker_forkpty(int *, char *, const struct termios *, const struct winsize *);
[[noreturn]] extern void worker_fork_resume(uintptr_t context);

WORKER_SHIM_AS(fork, worker_fork)
WORKER_SHIM_AS(__fork, worker_raw_fork)
WORKER_SHIM_AS(vfork, worker_raw_fork)
WORKER_SHIM_AS(daemon, worker_daemon)
WORKER_SHIM_AS(forkpty, worker_forkpty)

// MARK: - Parent

// What guards the variables of the guest above the kernel layer, in the order in which they are locked.
static pthread_mutex_t *const guest_locks[] = {
    &darwin_locks.popen,  &darwin_locks.host_library, &darwin_locks.missing, &darwin_runtime.directory_lock,
    &darwin_locks.copies, &darwin_locks.removals,
};

static int copy_process(const fork_context *context, pid_t *process) {
    pthread_mutex_lock(&darwin_locks.utmpx);
    darwin_loader_lock();
    for (size_t index = 0; index < sizeof(guest_locks) / sizeof(*guest_locks); ++index) {
        pthread_mutex_lock(guest_locks[index]);
    }
    libc_lock();
    void *environment = nullptr;
    int error = libc_capture(&environment);
    if (!error) {
        stdio_capture();
        threads_capture();
        allocation_lock();
        error = fork_copy(context, darwin_loader_depth() - 1, process);
        allocation_unlock();
    }
    runtime_free(environment);
    libc_unlock();
    for (size_t index = sizeof(guest_locks) / sizeof(*guest_locks); index > 0; --index) {
        pthread_mutex_unlock(guest_locks[index - 1]);
    }
    darwin_loader_unlock();
    pthread_mutex_unlock(&darwin_locks.utmpx);
    return error;
}

static pid_t copy_and_continue(fork_context *context) {
    guest_thread *thread = thread_current();
    if (context->kind != FORK_RAW) {
        calls_atfork_prepare();
    }
    context->error = errno;
    fegetenv(&context->environment);
    signals_block_async(&context->mask);
    if (context->kind != FORK_RAW) {
        allocation_fork_prepare();
    }
    pid_t process = -1;
    // The stack and the record of a thread of the host lie outside of the arena.
    int error = thread->foreign ? ENOTSUP : copy_process(context, &process);
    if (context->kind != FORK_RAW) {
        allocation_fork_parent();
    }
    thread->mask = context->mask;
    signals_unblock_async(&context->mask);
    errno = error == ECANCELED ? EAGAIN : error ?: context->error;
    if (context->kind != FORK_RAW) {
        calls_atfork_parent();
    }
    return error ? -1 : process;
}

int fork_parent(fork_context *context);

int fork_parent(fork_context *context) {
    int saved = errno;
    context->state[0] = (uint64_t)-1;
    if (context->kind == FORK_TERMINAL) {
        int master, slave;
        if (guest_openpty(&master, &slave, (const struct termios *)context->arguments[2],
                          (const struct winsize *)context->arguments[3]) != 0) {
            return -1;
        }
        context->state[0] = (uint64_t)master;
        context->state[1] = (uint64_t)slave;
        errno = saved;
    }
    pid_t process = copy_and_continue(context);
    if (context->kind == FORK_DAEMON && process > 0) {
        worker_exit(0);
    }
    if (context->kind == FORK_TERMINAL) {
        int error = errno;
        shim_close((int)context->state[1]);
        if (process < 0) {
            shim_close((int)context->state[0]);
        } else {
            int master = (int)context->state[0];
            *(int *)context->arguments[0] = master;
            if (context->arguments[1]) {
                shim_ptsname_r(master, (char *)context->arguments[1], 128);
            }
        }
        errno = error;
    }
    return process;
}

// MARK: - Child

static int map_region(const fork_region *region, mach_port_t port, char **error_message) {
    if (region->kind == FORK_REGION_PROTECT) {
        kern_return_t result =
            mach_vm_protect(mach_task_self(), region->address, region->size, false, region->protection);
        if (result == KERN_SUCCESS) {
            return 0;
        }
        darwin_set_error(error_message, "mach_vm_protect at 0x%llx size 0x%llx (prot 0x%x): %s (%d)", region->address,
                         region->size, (unsigned)region->protection, mach_error_string(result), result);
        return result == KERN_INVALID_RIGHT || result == KERN_PROTECTION_FAILURE ? EACCES : ENOMEM;
    }
    mach_vm_address_t address = region->address;
    bool copy = region->kind == FORK_REGION_COPY;
    vm_prot_t max_protection = fork_region_max_protection(region);
    kern_return_t result =
        mach_vm_map(mach_task_self(), &address, region->size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, port, 0, copy,
                    region->protection, max_protection, copy ? VM_INHERIT_COPY : VM_INHERIT_SHARE);
    if (result == KERN_SUCCESS) {
        return 0;
    }
    darwin_set_error(error_message, "mach_vm_map (%s) at 0x%llx size 0x%llx (prot 0x%x max 0x%x): %s (%d)",
                     copy ? "copy" : "shared", region->address, region->size, (unsigned)region->protection,
                     (unsigned)max_protection, mach_error_string(result), result);
    return result == KERN_INVALID_RIGHT || result == KERN_PROTECTION_FAILURE ? EACCES : ENOMEM;
}

static int map_memory(const fork_region *regions, size_t count, const mach_port_t *ports, char **error_message) {
    for (size_t index = 0; index < count; ++index) {
        const fork_region *region = &regions[index];
        if (!fork_region_has_port(region)) {
            continue;
        }
        mach_port_t port = *ports++;
        int error;
        if (region->kind == FORK_REGION_CODE) {
            error = arena_restore_code(region, port, error_message);
        } else if (arena_has_code(region->address, region->size)) {
            darwin_set_error(error_message, "code of this worker is in the way at 0x%llx size 0x%llx", region->address,
                             region->size);
            error = EAGAIN;
        } else {
            error = map_region(region, port, error_message);
        }
        if (error) {
            return error;
        }
    }
    for (size_t index = 0; index < count; ++index) {
        int error =
            regions[index].kind == FORK_REGION_PROTECT ? map_region(&regions[index], MACH_PORT_NULL, error_message) : 0;
        if (!error && regions[index].kind == FORK_REGION_JIT) {
            error = darwin_error(error_message, "restore", "JIT memory", arena_restore_jit(&regions[index]));
        }
        if (error) {
            return error;
        }
    }
    return 0;
}

static bool inherit_jit(const fork_region *regions, size_t count) {
    struct mach_vm_range *memory = process_calloc(count, sizeof(*memory));
    if (!memory) {
        return false;
    }
    size_t executable = 0;
    for (size_t index = 0; index < count; ++index) {
        if (regions[index].kind == FORK_REGION_JIT && regions[index].prepared) {
            memory[executable++] =
                (struct mach_vm_range){regions[index].address, regions[index].address + regions[index].size};
        }
    }
    bool inherited = jit_inherit(memory, executable);
    process_free(memory);
    return inherited;
}

int fork_restore(darwin_assignment *assignment, char **error_message) {
    const launch_fork *launch = assignment->data;
    const launch_fd *fds = (const launch_fd *)(launch + 1);
    const fork_region *regions = (const fork_region *)(fds + launch->state.fd_count);
    mach_port_t *ports = assignment->ports;
    size_t cwd_ports = launch->state.has_virtual_cwd ? 0 : 1;
    int error = map_memory(regions, launch->region_count, ports + cwd_ports + launch->state.fd_count, error_message);
    if (error) {
        return error;
    }
    darwin_self = &darwin_runtime.registry->slots[launch->state.slot];
    ++worker_control->fork_generation;
    allocation_restored();
    // It is still the state of the other process.
    darwin_vfd_post_fork_reset();
    darwin_fd_state_reset();
    darwin_fd_unlimited_restored();
    error = payload_take_files(ports, fds, launch->state.fd_count, launch->state.has_virtual_cwd, error_message);
    if (!error) {
        darwin_client_begin(worker_process.broker);
        error = darwin_error(error_message, "receive", "the open files",
                             darwin_vfd_import(worker_process.id, launch->state.transfer));
    }
    if (!error) {
        darwin_resource_fork_child();
        error = darwin_error(error_message, "restore", "the shared mappings", darwin_vfd_mappings_forked());
    }
    if (!error) {
        error =
            darwin_error(error_message, "publish", "the process", darwin_slot_publish(darwin_self, worker_process.id));
    }
    if (error) {
        return error;
    }
    for (uint32_t index = 0; index < launch->region_count; ++index) {
        if (regions[index].kind == FORK_REGION_ABSENT) {
            arena_munmap((void *)regions[index].address, regions[index].size);
        }
    }
    stdio_restored();
    libc_restored();
    threads_restored((guest_thread *)launch->thread);
    if (!inherit_jit(regions, launch->region_count)) {
        return darwin_error(error_message, "restore", "JIT memory", EAGAIN);
    }
    signals_restored();
    darwin_symbols_init();
    error = darwin_host_libraries_restored(error_message);
    if (error) {
        return error;
    }
    if (launch->tainted) {
        worker_taint();
    }
    for (uint32_t depth = 0; depth < launch->loader_depth; ++depth) {
        darwin_loader_lock();
    }
    payload_apply_state(&launch->state);
    const guest_thread *thread = thread_self();
    pthread_set_qos_class_self_np(thread->qos_class, thread->qos_priority);
    mach_port_t events;
    error = darwin_client_ready(worker_process.broker, nullptr, &events);
    if (error) {
        // The parent was told already, or is gone.
        _exit(0);
    }
    signals_attach(events);
    darwin_ports_start();
    uintptr_t context = launch->context;
    darwin_client_assignment_dispose(assignment);
    worker_fork_resume(context);
}

int fork_child(fork_context *context);

int fork_child(fork_context *context) {
    fesetenv(&context->environment);
    if (context->kind != FORK_RAW) {
        allocation_fork_child();
    }
    thread_self()->mask = context->mask;
    signals_unblock_async(&context->mask);
    errno = context->error;
    if (context->kind != FORK_RAW) {
        calls_atfork_child();
    }
    int result = 0;
    if (context->kind == FORK_DAEMON) {
        bool keep_directory = (int)context->arguments[0], keep_descriptors = (int)context->arguments[1];
        struct sigaction ignore = {.sa_handler = SIG_IGN}, previous;
        guest_sigaction(SIGHUP, &ignore, &previous);
        result = guest_setsid() < 0 ? -1 : 0;
        guest_sigaction(SIGHUP, &previous, nullptr);
        if (result == 0 && !keep_directory) {
            result = shim_chdir("/");
        }
        if (result == 0 && !keep_descriptors) {
            int fd = shim_open("/dev/null", O_RDWR);
            for (int target = 0; fd >= 0 && target <= STDERR_FILENO; ++target) {
                shim_dup2(fd, target);
            }
            if (fd > STDERR_FILENO) {
                shim_close(fd);
            }
            result = fd < 0 ? -1 : 0;
        }
    } else if (context->kind == FORK_TERMINAL) {
        shim_close((int)context->state[0]);
        guest_login_tty((int)context->state[1]);
    }
    return result;
}
