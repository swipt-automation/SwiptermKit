#include "shared/mounts.h"

#include "shared/container.h"
#include "shared/descriptors.h"
#include "shared/files.h"
#include "shared/log.h"
#include "shared/metadata.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int file_mount_open(darwin_mount *mount, char **error_message) {
    mount->fd = AT_FDCWD;
    mount->leaf = mount->host;
    struct statfs info = {};
    if (statfs(mount->host, &info) != 0) {
        // The sandbox of an app extension denies this for devices that it can open.
        struct stat file;
        if ((errno != EPERM && errno != EACCES) || lstat(mount->host, &file) != 0) {
            return darwin_error(error_message, "statfs", mount->host, errno);
        }
        info.f_fsid = (fsid_t){};
    }
    mount->host_fsid = info.f_fsid;
    return 0;
}

int darwin_mount_open(darwin_mount *mount, char **error_message) {
    if (!mount->directory) {
        return file_mount_open(mount, error_message);
    }
    mount->leaf = ".";
    mount->fd = darwin_fd_private(open(mount->host, O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (mount->fd < 0) {
        return darwin_error(error_message, "open", mount->host, errno);
    }
    struct statfs info;
    if (fstatfs(mount->fd, &info) != 0) {
        return darwin_error(error_message, "statfs", mount->host, errno);
    }
    mount->host_fsid = info.f_fsid;
    return 0;
}

void darwin_mount_release(darwin_mount *mount) {
    if (atomic_fetch_sub_explicit(&mount->refs, 1, memory_order_acq_rel) != 1) {
        return;
    }
    if (mount->fd >= 0) {
        (close)(mount->fd);
    }
    for (size_t index = 0; index < mount->made_count; ++index) {
        free(mount->made[index]);
    }
    free(mount->made);
    free((char *)mount->guest);
    free((char *)mount->host);
    free((char *)mount->options.manifest_prefix);
    darwin_meta_cache_free(mount->metadata_cache);
    free(mount);
}

darwin_mounts *darwin_mounts_create(size_t capacity) {
    darwin_mounts *mounts = calloc(1, sizeof(*mounts) + capacity * sizeof(darwin_mount *));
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
    if (mount->guest_length == 0) {
        mounts->root_mount = mount;
        mounts->has_root_attr = false;
        // runner/filesystem/mounts.c inserts before darwin_mount_open sets mount->leaf, so fall back to ".".
        const char *root_rel = mount->leaf != nullptr ? mount->leaf : ".";
        if (mount->directory && mount->manifest != nullptr && mount->options.metadata == DARWIN_METADATA_MANIFEST &&
            (mount->options.flags & MNT_RDONLY) != 0) {
            darwin_attr attr;
            if (darwin_manifest_attr(mount, root_rel, &attr) && S_ISDIR(attr.mode)) {
                mounts->root_uid = attr.uid;
                mounts->root_gid = attr.gid;
                mounts->root_mode = attr.mode;
                mounts->has_root_attr = true;
            }
        }
    }
}

void darwin_mounts_swap(darwin_vfs *vfs, darwin_mounts *mounts) {
    darwin_mounts *previous = atomic_exchange(&vfs->mounts, mounts);
    while (atomic_load(&vfs->readers) != 0) {
        sched_yield();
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
    int saved = errno;
    for (size_t i = 0; i < DIRECTORY_BUCKETS; ++i) {
        for (size_t j = 0; j < DIRECTORY_WAYS; ++j) {
            int fd = mounts->directories[i].entries[j].fd;
            if (fd >= 0) {
                (close)(fd);
            }
        }
    }
    for (size_t i = 0; i < mounts->count; ++i) {
        darwin_mount_release(mounts->entries[i]);
    }
    free(mounts);
    errno = saved;
}

int darwin_mounts_init(darwin_container *container, char **error_message) {
    darwin_vfs *vfs = &container->vfs;
    pthread_mutex_init(&vfs->lock, nullptr);
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/manifest", container->system_path);
    void *data;
    int error = darwin_map_file(path, &data, &vfs->manifest_size);
    if (error != 0) {
        return darwin_error(error_message, "open", path, error);
    }
    vfs->manifest = darwin_manifest_load(data, vfs->manifest_size);
    if (vfs->manifest == nullptr) {
        munmap(data, vfs->manifest_size);
        return darwin_error(error_message, "read", path, EINVAL);
    }
    return 0;
}

void darwin_mounts_free(darwin_container *container) {
    darwin_vfs *vfs = &container->vfs;
    darwin_mounts_release(atomic_exchange(&vfs->mounts, nullptr));
    if (vfs->manifest != nullptr) {
        munmap((void *)vfs->manifest, vfs->manifest_size);
    }
    pthread_mutex_destroy(&vfs->lock);
}
