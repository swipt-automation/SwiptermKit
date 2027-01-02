#include "worker/fork.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/process/credentials.h"
#include "runner/process/limits.h"
#include "runner/process/spawn.h"
#include "runner/runtime.h"
#include "shared/allocation.h"
#include "shared/fs_client.h"
#include "shared/gate.h"
#include "shared/log.h"
#include "shared/mach_vm_compat.h"
#include "worker/code.h"
#include "worker/control.h"
#include "worker/jit.h"
#include "worker/launch.h"
#include "worker/process.h"
#include "worker/program.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/param.h>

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

static void add_region(snapshot *snapshot, fork_region region, mach_port_t port) {
    if (snapshot->region_count == snapshot->region_capacity) {
        snapshot->region_capacity = MAX(snapshot->region_capacity * 2, 64);
        snapshot->regions = process_realloc(snapshot->regions, snapshot->region_capacity * sizeof(*snapshot->regions));
    }
    snapshot->regions[snapshot->region_count++] = region;
    if (fork_region_has_port(&region)) {
        payload_ports ports = {snapshot->ports, snapshot->port_count, snapshot->port_capacity};
        payload_add_port(&ports, port);
        snapshot->ports = ports.items;
        snapshot->port_count = ports.count;
        snapshot->port_capacity = ports.capacity;
    }
}

static void add_memory(snapshot *snapshot, fork_region region) {
    vm_prot_t max_protection = fork_region_max_protection(&region);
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

static void add_code(snapshot *snapshot, const code_range *code) {
    kern_return_t result = mach_port_mod_refs(mach_task_self(), code->port, MACH_PORT_RIGHT_SEND, 1);
    if (result != KERN_SUCCESS) {
        snapshot->error = result == KERN_NO_SPACE ? ENOMEM : EAGAIN;
        darwin_set_error(&snapshot->error_message,
                         "mach_port_mod_refs (code) at 0x%llx size 0x%llx (prot 0x%x): %s (%d)", code->address,
                         code->size, (unsigned)code->protection, mach_error_string(result), result);
        return;
    }
    const arena_active_image *image = arena_active_image_at(code->address);
    add_region(snapshot,
               (fork_region){.kind = FORK_REGION_CODE,
                             .protection = code->protection,
                             .max_protection = code->max_protection,
                             .address = code->address,
                             .size = code->size,
                             .offset = (uint64_t)code->offset,
                             .image_id = image ? image->image_id : 0,
                             .slot_base = image ? image->base : 0,
                             .slot_size = image ? image->size : 0,
                             .complete = image && arena_image_complete(image)},
               code->port);
}

// Adds memory that the table describes with `code`. `run` has what add_memory comes to later.
static void take_part(snapshot *snapshot, fork_region *run, const arena_region *region, const code_range *code) {
    if (region->inheritance == VM_INHERIT_NONE || (code->kind != CODE_NONE && !code->used)) {
        add_region(snapshot,
                   (fork_region){.kind = FORK_REGION_ABSENT, .address = region->address, .size = region->size},
                   MACH_PORT_NULL);
        return;
    }
    bool jit = code->kind == CODE_JIT;
    if (code->kind == CODE_FILE && !code->modified) {
        add_code(snapshot, code);
        return;
    }
    if (jit) {
        add_region(snapshot,
                   (fork_region){.kind = FORK_REGION_JIT,
                                 .protection = code->protection,
                                 .max_protection = code->max_protection,
                                 .start = code->start,
                                 .prepared = code->prepared,
                                 .map_jit = code->map_jit,
                                 .address = code->address,
                                 .size = code->size},
                   MACH_PORT_NULL);
        if (!code->prepared) {
            return;
        }
    } else if (region->protection & VM_PROT_EXECUTE) {
        snapshot->error = ENOTSUP;
        darwin_set_error(&snapshot->error_message, "unknown code at 0x%llx size 0x%llx (prot 0x%x max 0x%x)",
                         region->address, region->size, (unsigned)region->protection, (unsigned)region->max_protection);
        return;
    } else if (region->protection == VM_PROT_NONE && region->empty) {
        return;
    }
    if (region->inheritance == VM_INHERIT_SHARE && !jit) {
        uintptr_t end = region->address + region->size;
        for (uintptr_t start = region->address; start < end && !snapshot->error;) {
            uintptr_t limit = end;
            if (!darwin_vfd_shared_range(start, &limit)) {
                add_memory(snapshot, (fork_region){.kind = FORK_REGION_SHARED,
                                                   .protection = region->protection ?: VM_PROT_READ,
                                                   .address = start,
                                                   .size = limit - start});
            }
            start = limit;
        }
        return;
    }
    // The child gets JIT memory as data, and executes it with pages of its own.
    vm_prot_t protection = !jit && (region->protection & VM_PROT_WRITE) ? VM_PROT_DEFAULT : VM_PROT_READ;
    bool upgradable = !jit && !(region->protection & VM_PROT_WRITE) && (region->max_protection & VM_PROT_WRITE);
    if (run->address + run->size != region->address || run->protection != protection || run->upgradable != upgradable) {
        add_memory(snapshot, *run);
        if (snapshot->error) {
            return;
        }
        *run = (fork_region){
            .kind = FORK_REGION_COPY, .protection = protection, .upgradable = upgradable, .address = region->address};
    }
    if (region->protection == VM_PROT_NONE) {
        kern_return_t result = mach_vm_protect(mach_task_self(), region->address, region->size, false, VM_PROT_READ);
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
    run->size += region->size;
    if (region->protection != protection && !jit) {
        add_region(snapshot,
                   (fork_region){.kind = FORK_REGION_PROTECT,
                                 .protection = region->protection,
                                 .address = region->address,
                                 .size = region->size},
                   MACH_PORT_NULL);
    }
}

static void take_memory(snapshot *snapshot) {
    __block fork_region run = {};
    size_t first = snapshot->region_count;
    arena_enumerate(^(const arena_region *region) {
        code_range code;
        for (uintptr_t cursor = region->address, end = region->address + region->size;
             !snapshot->error && code_next(&cursor, end, &code);) {
            arena_region part = *region;
            part.address = code.address;
            part.size = code.size;
            take_part(snapshot, &run, &part, &code);
        }
    });
    if (!snapshot->error) {
        add_memory(snapshot, run);
    }
    for (size_t index = first; index < snapshot->region_count; ++index) {
        const fork_region *region = &snapshot->regions[index];
        bool changed = region->kind == FORK_REGION_PROTECT || (region->kind == FORK_REGION_JIT && region->prepared);
        if (changed && region->protection == VM_PROT_NONE) {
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
}

// Describes the process to its child, and copies its memory.
static int capture(const fork_context *context, darwin_slot *slot, launch_fork *launch, launch_fd **fds,
                   snapshot *snapshot) {
    int error = darwin_program_link(&darwin_runtime, darwin_self, slot);
    if (error) {
        return error;
    }
    darwin_slot_inherit(slot);
    slot->dyld_info = darwin_self->dyld_info;
    payload_state(&launch->state, slot, context->mask);
    error = darwin_vfd_export_transfer(true, &launch->state.transfer);
    if (error) {
        return error;
    }
    payload_ports ports = {};
    launch->state.has_virtual_cwd = darwin_vfd_get_cwd(&(darwin_vfd_file){});
    if (!launch->state.has_virtual_cwd) {
        error = payload_directory(&ports, AT_FDCWD);
    }
    error = error ?: payload_open_files(&ports, fds, &launch->state.fd_count, true);
    snapshot->ports = ports.items;
    snapshot->port_count = ports.count;
    snapshot->port_capacity = ports.capacity;
    if (error) {
        return error;
    }
    jit_lock();
    take_memory(snapshot);
    jit_unlock();
    launch->jit = jit_is_used();
    launch->region_count = (uint32_t)snapshot->region_count;
    return snapshot->error;
}

static int send(const launch_fork *launch, const launch_fd *fds, const snapshot *snapshot, pid_t *process) {
    size_t fds_size = launch->state.fd_count * sizeof(*fds);
    size_t regions_size = snapshot->region_count * sizeof(*snapshot->regions);
    size_t size = sizeof(*launch) + fds_size + regions_size;
    uint8_t *data = process_malloc(size);
    if (!data) {
        return ENOMEM;
    }
    memcpy(data, launch, sizeof(*launch));
    memcpy(data + sizeof(*launch), fds, fds_size);
    memcpy(data + sizeof(*launch) + fds_size, snapshot->regions, regions_size);
    int error = darwin_client_fork(
        worker_process.broker,
        &(darwin_payload){.data = data, .size = size, .ports = snapshot->ports, .port_count = snapshot->port_count},
        process);
    process_free(data);
    return error;
}

int fork_copy(const fork_context *context, uint32_t loader_depth, pid_t *process) {
    int error = darwin_process_limit_check();
    if (error) {
        return error;
    }
    darwin_slot *slot = darwin_slot_claim(&darwin_runtime, darwin_cred_current());
    if (!slot) {
        return EAGAIN;
    }
    launch_fork launch = {.magic = LAUNCH_FORK_MAGIC,
                          .context = (uintptr_t)context,
                          .thread = (uintptr_t)thread_current(),
                          .loader_depth = loader_depth,
                          .tainted = !worker_reusable()};
    launch_fd *fds = nullptr;
    snapshot snapshot = {};
    darwin_gates_close(true);
    error = capture(context, slot, &launch, &fds, &snapshot);
    darwin_gates_open();
    if (snapshot.error_message) {
        darwin_log("fork: %s\n", snapshot.error_message);
        process_free(snapshot.error_message);
    }
    error = error ?: send(&launch, fds, &snapshot, process);
    if (error) {
        fs_transfer_abort(launch.state.transfer);
        darwin_slot_release(slot);
    }
    payload_ports_free(&(payload_ports){snapshot.ports, snapshot.port_count, snapshot.port_capacity});
    process_free(snapshot.regions);
    process_free(fds);
    return error;
}
DARWIN_ENTRY(fork_copy)
