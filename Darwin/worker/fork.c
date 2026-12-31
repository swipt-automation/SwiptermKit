#include "worker/fork.h"

#include "broker/protocol.h"
#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/resolve.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/host.h"
#include "runner/loader/image.h"
#include "runner/loader/symbols.h"
#include "runner/process/credentials.h"
#include "runner/process/limits.h"
#include "runner/process/spawn.h"
#include "runner/runtime.h"
#include "runner/system/ports.h"
#include "shared/fs_client.h"
#include "shared/hold.h"
#include "shared/log.h"
#include "shared/mach_vm_compat.h"
#include "worker/control.h"
#include "worker/jit.h"
#include "worker/shim.h"
#include "worker/launch.h"
#include "worker/process.h"
#include "worker/program.h"
#include "worker/terminal.h"

#include <errno.h>
#include <fcntl.h>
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

// MARK: - Snapshot

typedef struct {
    fork_region *regions;
    size_t region_count;
    size_t region_capacity;
    mach_port_t *ports;
    size_t port_count;
    size_t port_capacity;
    int error;
    char *error_message;
} snapshot;

static vm_prot_t region_max_protection(const fork_region *region) {
    return region->protection | (region->kind == FORK_REGION_COPY && region->upgradable ? VM_PROT_WRITE : 0);
}

static bool has_port(const fork_region *region) {
    return region->kind != FORK_REGION_PROTECT && region->kind != FORK_REGION_ABSENT;
}

static void add_region(snapshot *snapshot, fork_region region, mach_port_t port) {
    if (snapshot->region_count == snapshot->region_capacity) {
        snapshot->region_capacity = MAX(snapshot->region_capacity * 2, 64);
        snapshot->regions = realloc(snapshot->regions, snapshot->region_capacity * sizeof(*snapshot->regions));
    }
    snapshot->regions[snapshot->region_count++] = region;
    if (has_port(&region)) {
        payload_ports ports = {snapshot->ports, snapshot->port_count, snapshot->port_capacity};
        payload_add_port(&ports, port);
        snapshot->ports = ports.items;
        snapshot->port_count = ports.count;
        snapshot->port_capacity = ports.capacity;
    }
}

static void add_memory(snapshot *snapshot, fork_region region) {
    vm_prot_t max_protection = region_max_protection(&region);
    // MAP_MEM_VM_COPY checks only read access on the source and applies options as the entry ceiling.
    vm_prot_t options = max_protection | (region.kind == FORK_REGION_COPY ? MAP_MEM_VM_COPY : 0);
    for (uint64_t remaining = region.size; remaining && !snapshot->error;) {
        memory_object_size_t length = remaining;
        mach_port_t entry = MACH_PORT_NULL;
        kern_return_t result =
            mach_make_memory_entry_64(mach_task_self(), &length, region.address, options, &entry, MACH_PORT_NULL);
        if (result != KERN_SUCCESS || !length) {
            if (MACH_PORT_VALID(entry)) {
                mach_port_deallocate(mach_task_self(), entry);
            }
            snapshot->error = result == KERN_SUCCESS || result == KERN_NO_SPACE ? ENOMEM : EAGAIN;
            darwin_set_error(&snapshot->error_message,
                             "mach_make_memory_entry_64 (%s) at 0x%llx size 0x%llx (prot 0x%x max 0x%x options 0x%x): "
                             "%s (%d, length 0x%llx)",
                             region.kind == FORK_REGION_COPY ? "copy" : "shared", region.address, remaining,
                             (unsigned)region.protection, (unsigned)max_protection, (unsigned)options,
                             mach_error_string(result), result, (uint64_t)length);
            return;
        }
        region.size = MIN(length, remaining);
        add_region(snapshot, region, entry);
        region.address += region.size;
        remaining -= region.size;
    }
}

static void take_memory(snapshot *snapshot) {
    __block fork_region run = {};
    size_t first = snapshot->region_count;
    arena_enumerate(^(const arena_region *region) {
        if (snapshot->error) {
            return;
        }
        if (region->inheritance == VM_INHERIT_NONE) {
            add_region(snapshot,
                       (fork_region){.kind = FORK_REGION_ABSENT, .address = region->address, .size = region->size},
                       MACH_PORT_NULL);
            return;
        }
        if (region->protection & VM_PROT_EXECUTE) {
            if (arena_is_active_code(region->address)) {
                return;
            }
        } else if (region->protection == VM_PROT_NONE && region->empty) {
            return;
        }
        if (region->inheritance == VM_INHERIT_SHARE) {
            add_memory(snapshot, (fork_region){.kind = FORK_REGION_SHARED,
                                               .protection = region->protection ?: VM_PROT_READ,
                                               .address = region->address,
                                               .size = region->size});
            return;
        }
        // The child gets it as data.
        bool jit = (region->protection & VM_PROT_EXECUTE) &&
                   (jit_is_prepared(region->address) || jit_contains(region->address, 1));
        bool exec_copy = (region->protection & VM_PROT_EXECUTE) && !jit;
        vm_prot_t protection =
            (region->protection & VM_PROT_WRITE ? VM_PROT_DEFAULT : VM_PROT_READ) | (exec_copy ? VM_PROT_EXECUTE : 0);
        bool upgradable = !(region->protection & VM_PROT_WRITE) && !jit && (region->max_protection & VM_PROT_WRITE);
        if (run.address + run.size != region->address || run.protection != protection || run.upgradable != upgradable ||
            run.executable != jit) {
            add_memory(snapshot, run);
            if (snapshot->error) {
                return;
            }
            run = (fork_region){.kind = FORK_REGION_COPY,
                                .protection = protection,
                                .upgradable = upgradable,
                                .executable = jit,
                                .address = region->address};
        }
        if (region->protection == VM_PROT_NONE) {
            kern_return_t result =
                mach_vm_protect(mach_task_self(), region->address, region->size, false, VM_PROT_READ);
            if (result != KERN_SUCCESS) {
                snapshot->error = result == KERN_NO_SPACE ? ENOMEM : EAGAIN;
                darwin_set_error(&snapshot->error_message,
                                 "mach_vm_protect (parent read) at 0x%llx size 0x%llx (cur 0x%x max 0x%x target 0x%x): "
                                 "%s (%d)",
                                 region->address, region->size, (unsigned)region->protection,
                                 (unsigned)region->max_protection, (unsigned)VM_PROT_READ, mach_error_string(result),
                                 result);
                return;
            }
        }
        run.size += region->size;
        if (region->protection != protection && !jit) {
            add_region(snapshot,
                       (fork_region){.kind = FORK_REGION_PROTECT,
                                     .protection = region->protection,
                                     .address = region->address,
                                     .size = region->size},
                       MACH_PORT_NULL);
        }
    });
    if (!snapshot->error) {
        add_memory(snapshot, run);
    }
    for (size_t index = first; index < snapshot->region_count; ++index) {
        const fork_region *region = &snapshot->regions[index];
        if (region->kind == FORK_REGION_PROTECT && region->protection == VM_PROT_NONE) {
            kern_return_t result =
                mach_vm_protect(mach_task_self(), region->address, region->size, false, VM_PROT_NONE);
            if (result != KERN_SUCCESS && !snapshot->error) {
                snapshot->error = result == KERN_NO_SPACE ? ENOMEM : EAGAIN;
                darwin_set_error(&snapshot->error_message,
                                 "mach_vm_protect (parent restore) at 0x%llx size 0x%llx (target 0x%x): %s (%d)",
                                 region->address, region->size, (unsigned)VM_PROT_NONE, mach_error_string(result),
                                 result);
            }
        }
    }
    if (snapshot->error) {
        return;
    }
    for (size_t index = 0; index < worker_control->active_image_count; ++index) {
        const arena_active_image *image = &worker_control->active_images[index];
        if (image->exec_count == 0) {
            continue;
        }
        mach_port_t port = arena_active_image_port(image->image_id);
        if (!MACH_PORT_VALID(port)) {
            snapshot->error = EAGAIN;
            darwin_set_error(&snapshot->error_message, "missing file port for image %llu at 0x%llx", image->image_id,
                             image->base);
            return;
        }
        for (size_t seg = 0; seg < image->exec_count; ++seg) {
            const arena_exec_range *range = &image->exec_ranges[seg];
            kern_return_t result = mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, 1);
            if (result != KERN_SUCCESS) {
                snapshot->error = result == KERN_NO_SPACE ? ENOMEM : EAGAIN;
                darwin_set_error(&snapshot->error_message,
                                 "mach_port_mod_refs (code) at 0x%llx size 0x%llx (prot 0x%x): %s (%d)", range->address,
                                 range->size, (unsigned)(VM_PROT_READ | VM_PROT_EXECUTE), mach_error_string(result),
                                 result);
                return;
            }
            add_region(snapshot,
                       (fork_region){.kind = FORK_REGION_CODE,
                                     .protection = VM_PROT_READ | VM_PROT_EXECUTE,
                                     .address = range->address,
                                     .size = range->size,
                                     .offset = (uint64_t)range->offset,
                                     .image_id = image->image_id,
                                     .slot_base = image->base,
                                     .slot_size = image->size},
                       port);
        }
    }
    for (size_t index = 0; index < worker_control->code_count; ++index) {
        const code_mapping *mapping = &worker_control->code[index];
        kern_return_t result = mach_port_mod_refs(mach_task_self(), mapping->port, MACH_PORT_RIGHT_SEND, 1);
        if (result != KERN_SUCCESS) {
            snapshot->error = result == KERN_NO_SPACE ? ENOMEM : EAGAIN;
            darwin_set_error(&snapshot->error_message,
                             "mach_port_mod_refs (code) at 0x%llx size 0x%llx (prot 0x%x): %s (%d)", mapping->address,
                             mapping->size, (unsigned)(VM_PROT_READ | VM_PROT_EXECUTE), mach_error_string(result),
                             result);
            return;
        }
        add_region(snapshot,
                   (fork_region){.kind = FORK_REGION_CODE,
                                 .protection = VM_PROT_READ | VM_PROT_EXECUTE,
                                 .address = mapping->address,
                                 .size = mapping->size,
                                 .offset = (uint64_t)mapping->offset},
                   mapping->port);
    }
}

// MARK: - Parent

// What guards the variables of the guest in the order in which they are locked, before the environment and the heap.
static pthread_mutex_t *const guest_locks[] = {
    &darwin_locks.host_library, &darwin_locks.missing, &darwin_runtime.directory_lock, &darwin_locks.fd,
    &darwin_locks.databases,    &darwin_locks.copies,  &darwin_locks.removals,
};

static int capture(snapshot *snapshot, bool *jit) {
    for (size_t index = 0; index < sizeof(guest_locks) / sizeof(*guest_locks); ++index) {
        darwin_mutex_lock(guest_locks[index]);
    }
    darwin_host_paths_lock();
    libc_lock();
    void *environment = nullptr;
    int error = libc_capture(&environment);
    jit_lock();
    darwin_vfd_lock_mmaps();
    heap_lock();
    arena_lock();
    threads_lock();
    if (!error) {
        stdio_capture();
        threads_capture();
        take_memory(snapshot);
        *jit = jit_is_used();
        error = snapshot->error;
    }
    threads_unlock();
    arena_unlock();
    heap_unlock();
    darwin_vfd_unlock_mmaps();
    jit_unlock();
    guest_free(environment);
    libc_unlock();
    darwin_host_paths_unlock();
    for (size_t index = sizeof(guest_locks) / sizeof(*guest_locks); index > 0; --index) {
        darwin_mutex_unlock(guest_locks[index - 1]);
    }
    if (snapshot->error_message) {
        darwin_log("fork: %s\n", snapshot->error_message);
        free(snapshot->error_message);
    }
    return error;
}

static int copy_process(fork_context *context, pid_t *process) {
    darwin_mutex_lock(&darwin_locks.utmpx);
    darwin_loader_lock();
    darwin_mutex_lock(&darwin_locks.exec);
    darwin_mutex_lock(&darwin_locks.popen);
    darwin_slot *slot = darwin_slot_claim(&darwin_runtime, darwin_cred_current());
    int error = slot ? darwin_program_link(&darwin_runtime, darwin_self, slot) : EAGAIN;
    launch_fd *fds = nullptr;
    payload_ports ports = {};
    launch_fork launch = {.magic = LAUNCH_FORK_MAGIC,
                          .context = (uintptr_t)context,
                          .thread = (uintptr_t)thread_self(),
                          .loader_depth = darwin_loader_depth() - 1,
                          .tainted = worker_tainted};
    if (!error) {
        slot->max_files = darwin_self->max_files;
        slot->responsible = darwin_responsible_pid(darwin_self);
        slot->quarantine = darwin_self->quarantine;
        slot->priority = darwin_self->priority;
        slot->service = (bool)darwin_self->service;
        slot->process_limits[0] = (uint32_t)darwin_self->process_limits[0];
        slot->process_limits[1] = (uint32_t)darwin_self->process_limits[1];
        slot->dyld_info = darwin_self->dyld_info;
        payload_state(&launch.state, slot, context->mask);
        error = darwin_vfd_export_transfer(true, &launch.state.transfer);
        if (!error) {
            launch.state.has_virtual_cwd = darwin_vfd_get_cwd(&(darwin_vfd_file){});
            if (!launch.state.has_virtual_cwd) {
                error = payload_directory(&ports, AT_FDCWD);
            }
        }
    }
    if (!error) {
        error = payload_open_files(&ports, &fds, &launch.state.fd_count, true);
    }
    snapshot snapshot = {.ports = ports.items, .port_count = ports.count, .port_capacity = ports.capacity};
    if (!error) {
        error = capture(&snapshot, &launch.jit);
    }
    if (!error) {
        launch.region_count = (uint32_t)snapshot.region_count;
        size_t fds_size = launch.state.fd_count * sizeof(*fds);
        size_t regions_size = snapshot.region_count * sizeof(*snapshot.regions);
        uint8_t *data = malloc(sizeof(launch) + fds_size + regions_size);
        memcpy(data, &launch, sizeof(launch));
        memcpy(data + sizeof(launch), fds, fds_size);
        memcpy(data + sizeof(launch) + fds_size, snapshot.regions, regions_size);
        darwin_payload payload = {.data = data,
                                  .size = sizeof(launch) + fds_size + regions_size,
                                  .ports = snapshot.ports,
                                  .port_count = snapshot.port_count};
        error = darwin_client_fork(worker_process.broker, &payload, process);
        free(data);
    }
    if (error) {
        fs_transfer_abort(launch.state.transfer);
    }
    if (error && slot) {
        darwin_slot_release(slot);
    }
    ports = (payload_ports){snapshot.ports, snapshot.port_count, snapshot.port_capacity};
    payload_ports_free(&ports);
    free(snapshot.regions);
    free(fds);
    darwin_mutex_unlock(&darwin_locks.popen);
    darwin_mutex_unlock(&darwin_locks.exec);
    darwin_loader_unlock();
    darwin_mutex_unlock(&darwin_locks.utmpx);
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
    pid_t process = -1;
    // The stack and the record of a thread of the host lie outside of the arena.
    int error = thread->foreign ? ENOTSUP : darwin_process_limit_check() ?: copy_process(context, &process);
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
        if (guest_openpty(&master, &slave, nullptr, (const struct termios *)context->arguments[2],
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

static int map_code(const fork_region *region, mach_port_t *port_slot, char **error_message) {
    if (region->image_id != 0) {
        return arena_fork_restore_code(region->image_id, region->slot_base, region->slot_size, region->address,
                                       region->size, (off_t)region->offset, region->protection, port_slot,
                                       error_message);
    }
    int fd = fileport_makefd(*port_slot);
    if (fd < 0) {
        int error = errno;
        darwin_set_error(error_message, "fileport_makefd (code) at 0x%llx size 0x%llx (prot 0x%x): %s (%d)",
                         region->address, region->size, (unsigned)region->protection, strerror(error), error);
        return error;
    }
    void *result = mmap((void *)region->address, region->size, region->protection, MAP_PRIVATE | MAP_FIXED, fd,
                        (off_t)region->offset);
    int error = result == MAP_FAILED ? errno : 0;
    close(fd);
    if (error) {
        darwin_set_error(error_message, "mmap (code) at 0x%llx size 0x%llx offset 0x%llx (prot 0x%x): %s (%d)",
                         region->address, region->size, region->offset, (unsigned)region->protection, strerror(error),
                         error);
    }
    return error;
}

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
    vm_prot_t max_protection = region_max_protection(region);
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

static int map_memory(const fork_region *regions, size_t count, mach_port_t *ports, mach_port_t *code,
                      char **error_message) {
    mach_port_t *port = ports;
    size_t mapped = 0;
    for (size_t index = 0; index < count; ++index) {
        const fork_region *region = &regions[index];
        if (!has_port(region)) {
            continue;
        }
        int error = region->kind == FORK_REGION_CODE ? map_code(region, port, error_message)
                                                     : map_region(region, *port, error_message);
        if (error) {
            return error;
        }
        if (region->kind == FORK_REGION_CODE && region->image_id == 0) {
            // The control block names it.
            code[mapped++] = *port;
            *port = MACH_PORT_NULL;
        }
        ++port;
    }
    for (size_t index = 0; index < count; ++index) {
        int error =
            regions[index].kind == FORK_REGION_PROTECT ? map_region(&regions[index], MACH_PORT_NULL, error_message) : 0;
        if (error) {
            return error;
        }
    }
    for (size_t index = 0; index < mapped; ++index) {
        worker_control->code[index].port = code[index];
    }
    return 0;
}

static bool inherit_jit(const fork_region *regions, size_t count) {
    struct mach_vm_range *memory = calloc(count, sizeof(*memory));
    if (!memory) {
        return false;
    }
    size_t executable = 0;
    for (size_t index = 0; index < count; ++index) {
        if (regions[index].kind == FORK_REGION_COPY && regions[index].executable) {
            memory[executable++] =
                (struct mach_vm_range){regions[index].address, regions[index].address + regions[index].size};
        }
    }
    bool inherited = jit_inherit(memory, executable);
    free(memory);
    return inherited;
}

int fork_restore(darwin_assignment *assignment, char **error_message) {
    const launch_fork *launch = assignment->data;
    const launch_fd *fds = (const launch_fd *)(launch + 1);
    const fork_region *regions = (const fork_region *)(fds + launch->state.fd_count);
    mach_port_t *ports = assignment->ports;
    size_t cwd_ports = launch->state.has_virtual_cwd ? 0 : 1;
    mach_port_t code[CONTROL_CODE_MAPPINGS];
    int error =
        map_memory(regions, launch->region_count, ports + cwd_ports + launch->state.fd_count, code, error_message);
    if (error) {
        return error;
    }
    darwin_self = &darwin_runtime.registry->slots[launch->state.slot];
    ++worker_control->fork_generation;
    heap_restored();
    // It is still the state of the other process.
    darwin_vfd_post_fork_reset();
    darwin_fd_state_reset();
    darwin_fd_unlimited_restored();
    error = payload_take_files(ports, fds, launch->state.fd_count, launch->state.has_virtual_cwd, error_message);
    if (!error) {
        error = darwin_error(error_message, "receive", "the open files",
                             darwin_vfd_import(worker_process.id, launch->state.transfer));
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
    darwin_databases_restored();
    threads_restored((guest_thread *)launch->thread);
    if (!inherit_jit(regions, launch->region_count)) {
        return darwin_error(error_message, "restore", "JIT memory", EAGAIN);
    }
    signals_restored();
    darwin_symbols_init();
    darwin_host_libraries_restored();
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
