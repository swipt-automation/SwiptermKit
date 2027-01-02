#include "runner/filesystem/mounts.h"

#include "runner/filesystem/vfd.h"
#include "runner/runtime.h"
#include "shared/allocation.h"
#include "shared/files.h"
#include "shared/gate.h"
#include "shared/lock.h"
#include "shared/log.h"
#include "shared/metadata.h"
#include "shared/volume.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "shared/kernel_errno.h"

static int mount_load(darwin_mounts *mounts, const darwin_mount_record *record, char **error_message) {
    darwin_mount *mount;
    HOST_CALL((mount = process_calloc(1, sizeof(*mount))) ? 0 : -1);
    if (mount == nullptr) {
        return ENOMEM;
    }
    atomic_init(&mount->refs, 1);
    HOST_CALL((mount->guest = process_strdup(record->guest)) ? 0 : -1);
    mount->guest_length = strlen(record->guest);
    HOST_CALL((mount->host = process_strdup(record->host)) ? 0 : -1);
    if (!mount->guest || !mount->host) {
        mount->fd = -1;
        darwin_mount_release(mount);
        return ENOMEM;
    }
    mount->host_length = strlen(record->host);
    mount->directory = record->directory;
    mount->device = record->device;
    mount->ops = record->host_files ? &darwin_host_volume : &darwin_image_volume;
    mount->root_ino = record->root_ino;
    mount->options = (darwin_mount_options){
        .flags = record->flags,
        .metadata = record->metadata,
        .fd_directory = record->fd_directory,
        .ops = mount->ops,
        .image_device = record->image_device,
        .owner = record->owner,
        .group = record->group,
        .system = record->system,
        .mount_points = record->mount_points,
    };
    darwin_mounts_insert(mounts, mount);
    return mount->ops->attach(mount, error_message);
}

static int load(uint64_t generation, char **error_message) {
    char path[PATH_MAX];
    strlcpy(path, darwin_runtime.run_path, sizeof(path));
    strlcat(path, "/mounts", sizeof(path));
    void *data;
    size_t size;
    int error = darwin_map_file(path, &data, &size);
    if (error != 0) {
        return darwin_error(error_message, "open", path, error);
    }
    const darwin_mount_record *records = data;
    size_t count = size / sizeof(*records);
    darwin_mounts *mounts = darwin_mounts_create(count);
    if (mounts == nullptr) {
        error = ENOMEM;
    }
    for (size_t i = 0; error == 0 && i < count; ++i) {
        error = mount_load(mounts, &records[i], error_message);
    }
    for (size_t i = 0; error == 0 && i < count; ++i) {
        mounts->entries[i]->volume = mounts->entries[records[i].volume];
    }
    HOST_CALL(munmap(data, size));
    if (error != 0) {
        darwin_mounts_release(mounts);
        return darwin_error(error_message, "load", path, error);
    }
    darwin_vfd_attach(mounts);
    darwin_mounts_swap(&darwin_runtime.vfs, mounts);
    atomic_store_explicit(&darwin_runtime.vfs.generation, generation, memory_order_release);
    return 0;
}

static void refresh(darwin_container *container) {
    darwin_vfs *vfs = &container->vfs;
    _Atomic uint64_t *current = &container->registry->mount_generation;
    if (atomic_load_explicit(current, memory_order_acquire) ==
        atomic_load_explicit(&vfs->generation, memory_order_acquire)) {
        return;
    }
    os_unfair_lock_lock(&vfs->lock);
    uint64_t generation = atomic_load(current);
    if (generation != atomic_load(&vfs->generation)) {
        if (load(generation, nullptr) != 0) {
            atomic_store_explicit(&vfs->generation, generation, memory_order_release);
        }
    }
    os_unfair_lock_unlock(&vfs->lock);
}

int darwin_mounts_attach(char **error_message) {
    int error = darwin_mounts_init(&darwin_runtime, error_message);
    if (error == 0) {
        error = load(atomic_load(&darwin_runtime.registry->mount_generation), error_message);
    }
    darwin_runtime.vfs.refresh = refresh;
    return error;
}
DARWIN_ENTRY(darwin_mounts_attach)

#ifndef DARWIN_WORKER
void darwin_mounts_fork_child(void) {
    darwin_vfs *vfs = &darwin_runtime.vfs;
    darwin_mounts *mounts = atomic_load(&vfs->mounts);
    // Those of threads that waited.
    atomic_store(&vfs->readers, 0);
    for (size_t i = 0; i < DIRECTORY_BUCKETS; ++i) {
        for (size_t j = 0; j < DIRECTORY_WAYS; ++j) {
            atomic_store(&mounts->directories[i].entries[j].readers, 0);
        }
    }
}
#endif

void darwin_mounts_reset(void) {
    atomic_load(&darwin_runtime.vfs.mounts)->cwd.valid = false;
}
DARWIN_ENTRY(darwin_mounts_reset)
