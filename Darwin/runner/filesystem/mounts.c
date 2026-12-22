#include "runner/filesystem/mounts.h"

#include "runner/runtime.h"
#include "shared/files.h"
#include "shared/metadata.h"

#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static int mount_load(darwin_mounts *mounts, const darwin_mount_record *record) {
    darwin_mount *mount = calloc(1, sizeof(*mount));
    if (mount == nullptr) {
        return ENOMEM;
    }
    atomic_init(&mount->refs, 1);
    mount->guest = strdup(record->guest);
    mount->guest_length = strlen(record->guest);
    mount->host = strdup(record->host);
    mount->host_length = strlen(record->host);
    mount->directory = record->directory;
    mount->device = record->device;
    mount->options = (darwin_mount_options){
        .flags = record->flags,
        .file_flags = record->file_flags,
        .metadata = record->metadata,
        .fd_directory = record->fd_directory,
        .owner = record->owner,
        .group = record->group,
        .manifest_prefix = strdup(record->manifest_prefix),
        .mount_points = record->mount_points,
    };
    mount->manifest = darwin_runtime.vfs.manifest;
    if (record->metadata == DARWIN_METADATA_XATTR) {
        mount->metadata_cache = darwin_meta_cache_create();
    }
    darwin_mounts_insert(mounts, mount);
    mount->volume = mounts->entries[record->volume];
    return darwin_mount_open(mount);
}

static int load(uint64_t generation) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/mounts", darwin_runtime.run_path);
    void *data;
    size_t size;
    int error = darwin_map_file(path, &data, &size);
    if (error != 0) {
        return error;
    }
    const darwin_mount_record *records = data;
    size_t count = size / sizeof(*records);
    darwin_mounts *mounts = darwin_mounts_create(count);
    if (mounts == nullptr) {
        error = ENOMEM;
    }
    for (size_t i = 0; error == 0 && i < count; ++i) {
        error = mount_load(mounts, &records[i]);
    }
    munmap(data, size);
    if (error != 0) {
        darwin_mounts_release(mounts);
        return error;
    }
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
    pthread_mutex_lock(&vfs->lock);
    uint64_t generation = atomic_load(current);
    if (generation != atomic_load(&vfs->generation)) {
        int saved = errno;
        if (load(generation) != 0) {
            atomic_store_explicit(&vfs->generation, generation, memory_order_release);
        }
        errno = saved;
    }
    pthread_mutex_unlock(&vfs->lock);
}

int darwin_mounts_attach(void) {
    int error = darwin_mounts_init(&darwin_runtime);
    if (error == 0) {
        error = load(atomic_load(&darwin_runtime.registry->mount_generation));
    }
    darwin_runtime.vfs.refresh = refresh;
    return error;
}

void darwin_mounts_lock(void) {
    pthread_mutex_lock(&darwin_runtime.vfs.lock);
    darwin_mounts *mounts = atomic_load(&darwin_runtime.vfs.mounts);
    for (size_t i = 0; i < DIRECTORY_BUCKETS; ++i) {
        while (atomic_exchange_explicit(&mounts->directories[i].busy, true, memory_order_acquire)) {
            sched_yield();
        }
    }
    for (size_t i = 0; i < mounts->count; ++i) {
        if (mounts->entries[i]->metadata_cache) {
            darwin_meta_cache_lock(mounts->entries[i]->metadata_cache);
        }
    }
}

void darwin_mounts_unlock(bool child) {
    darwin_vfs *vfs = &darwin_runtime.vfs;
    darwin_mounts *mounts = atomic_load(&vfs->mounts);
    for (size_t i = mounts->count; i > 0; --i) {
        if (mounts->entries[i - 1]->metadata_cache) {
            darwin_meta_cache_unlock(mounts->entries[i - 1]->metadata_cache);
        }
    }
    if (child) {
        atomic_store(&vfs->readers, 0);
        for (size_t i = 0; i < DIRECTORY_BUCKETS; ++i) {
            for (size_t j = 0; j < DIRECTORY_WAYS; ++j) {
                atomic_store(&mounts->directories[i].entries[j].readers, 0);
            }
        }
    }
    for (size_t i = DIRECTORY_BUCKETS; i > 0; --i) {
        atomic_store_explicit(&mounts->directories[i - 1].busy, false, memory_order_release);
    }
    pthread_mutex_unlock(&vfs->lock);
}
