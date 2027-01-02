#include "shared/mounts.h"

#include "shared/allocation.h"
#include "shared/container.h"
#include "shared/descriptors.h"
#include "shared/files.h"
#include "shared/lock.h"
#include "shared/log.h"
#include "shared/metadata.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "shared/kernel_errno.h"

void darwin_mount_release(darwin_mount *mount) {
    if (atomic_fetch_sub_explicit(&mount->refs, 1, memory_order_acq_rel) != 1) {
        return;
    }
    if (mount->fd >= 0) {
        HOST_CALL((close)(mount->fd));
    }
    for (size_t index = 0; index < mount->made_count; ++index) {
        process_free(mount->made[index]);
    }
    process_free(mount->made);
    process_free((char *)mount->guest);
    process_free((char *)mount->host);
    darwin_meta_cache_free(mount->metadata_cache);
    process_free(mount);
}

darwin_mounts *darwin_mounts_create(size_t capacity) {
    darwin_mounts *mounts;
    HOST_CALL((mounts = process_calloc(1, sizeof(*mounts) + capacity * sizeof(darwin_mount *))) ? 0 : -1);
    if (mounts == nullptr) {
        return nullptr;
    }
    atomic_init(&mounts->refs, 1);
    for (size_t i = 0; i < DIRECTORY_BUCKETS; ++i) {
        for (size_t j = 0; j < DIRECTORY_WAYS; ++j) {
            mounts->directories[i].entries[j].fd = -1;
        }
    }
    return mounts;
}

void darwin_mounts_insert(darwin_mounts *mounts, darwin_mount *mount) {
    mounts->entries[mounts->count++] = mount;
    mounts->path_lengths |= UINT64_C(1) << (mount->guest_length % 64);
}

void darwin_mounts_swap(darwin_vfs *vfs, darwin_mounts *mounts) {
    darwin_mounts *previous = atomic_exchange(&vfs->mounts, mounts);
    while (atomic_load(&vfs->readers) != 0) {
        darwin_yield();
    }
    darwin_mounts_release(previous);
}

darwin_mounts *darwin_mounts_acquire(darwin_container *container) {
    darwin_vfs *vfs = &container->vfs;
    if (vfs->refresh) {
        vfs->refresh(container);
    }
    atomic_fetch_add(&vfs->readers, 1);
    darwin_mounts *mounts = atomic_load(&vfs->mounts);
    atomic_fetch_add_explicit(&mounts->refs, 1, memory_order_relaxed);
    atomic_fetch_sub(&vfs->readers, 1);
    return mounts;
}

void darwin_mounts_release(darwin_mounts *mounts) {
    if (mounts == nullptr || atomic_fetch_sub_explicit(&mounts->refs, 1, memory_order_acq_rel) != 1) {
        return;
    }
    for (size_t i = 0; i < DIRECTORY_BUCKETS; ++i) {
        for (size_t j = 0; j < DIRECTORY_WAYS; ++j) {
            int fd = mounts->directories[i].entries[j].fd;
            if (fd >= 0) {
                HOST_CALL((close)(fd));
            }
        }
    }
    for (size_t i = 0; i < mounts->count; ++i) {
        darwin_mount_release(mounts->entries[i]);
    }
    process_free(mounts);
}

int darwin_mounts_init(darwin_container *container, char **error_message) {
    (void)error_message;
    container->vfs.lock = OS_UNFAIR_LOCK_INIT;
    return 0;
}

void darwin_mounts_free(darwin_container *container) {
    darwin_vfs *vfs = &container->vfs;
    darwin_mounts_release(atomic_exchange(&vfs->mounts, nullptr));
}
