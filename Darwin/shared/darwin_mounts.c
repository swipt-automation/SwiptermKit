#include "darwin_namespace.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct {
    char guest[DARWIN_PATH_MAX];
    char host[PATH_MAX];
    char manifest_prefix[PATH_MAX];
    dev_t device;
    uint32_t flags;
    uint32_t file_flags;
    darwin_metadata metadata;
    darwin_fd_directory fd_directory;
    uid_t owner;
    gid_t group;
    bool directory;
    bool mount_points;
    uint32_t volume;
} mount_record;

int darwin_mount_open(darwin_mount *mount) {
    const char *directory = mount->host;
    char parent[PATH_MAX];
    mount->leaf = ".";
    if (!mount->directory) {
        strlcpy(parent, mount->host, sizeof(parent));
        *strrchr(parent, '/') = '\0';
        directory = parent[0] == '\0' ? "/" : parent;
        mount->leaf = strrchr(mount->host, '/') + 1;
    }
    mount->fd = darwin_fd_private(open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    struct statfs info;
    if (mount->fd < 0 || fstatfs(mount->fd, &info) != 0) {
        return errno;
    }
    mount->host_fsid = info.f_fsid;
#if DARWIN_RUNNER
    if (mount->options.metadata == DARWIN_METADATA_XATTR) {
        mount->metadata_cache = darwin_meta_cache_create();
    }
#endif
    return 0;
}

void darwin_mount_release(darwin_mount *mount) {
    if (atomic_fetch_sub_explicit(&mount->refs, 1, memory_order_acq_rel) != 1) {
        return;
    }
    if (mount->fd >= 0) {
        close(mount->fd);
    }
#if !DARWIN_RUNNER
    for (size_t index = 0; index < mount->made_count; ++index) {
        free(mount->made[index]);
    }
    free(mount->made);
    free((char *)mount->guest);
    free((char *)mount->host);
    free((char *)mount->options.manifest_prefix);
#endif
    darwin_meta_cache_free(mount->metadata_cache);
    free(mount);
}

static darwin_mounts *mounts_create(size_t capacity) {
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

void darwin_mounts_release(darwin_mounts *mounts) {
    if (mounts == nullptr || atomic_fetch_sub_explicit(&mounts->refs, 1, memory_order_acq_rel) != 1) {
        return;
    }
    int saved = errno;
    for (size_t i = 0; i < DIRECTORY_BUCKETS; ++i) {
        for (size_t j = 0; j < DIRECTORY_WAYS; ++j) {
            int fd = mounts->directories[i].entries[j].fd;
            if (fd >= 0) {
                close(fd);
            }
        }
    }
    for (size_t i = 0; i < mounts->count; ++i) {
        darwin_mount_release(mounts->entries[i]);
    }
    if (mounts->mapping != nullptr) {
        munmap(mounts->mapping, mounts->mapping_size);
    }
    free(mounts);
    errno = saved;
}

void darwin_node_release(darwin_node *node) {
    if (node->directory != nullptr) {
        atomic_fetch_sub_explicit(&node->directory->readers, 1, memory_order_release);
        node->directory = nullptr;
    }
    darwin_mounts_release(node->mounts);
    node->mounts = nullptr;
}

static void mounts_swap(darwin_vfs *vfs, darwin_mounts *mounts) {
    darwin_mounts *previous = atomic_exchange(&vfs->mounts, mounts);
    while (atomic_load(&vfs->readers) != 0) {
        sched_yield();
    }
    darwin_mounts_release(previous);
}

static void mounts_insert(darwin_mounts *mounts, darwin_mount *mount) {
    mounts->entries[mounts->count++] = mount;
    mounts->path_lengths |= UINT64_C(1) << (mount->guest_length % 64);
}

static int map_file(const char *directory, const char *name, void **data, size_t *size) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/%s", directory, name) >= PATH_MAX) {
        return ENAMETOOLONG;
    }
    return darwin_map_file(path, data, size);
}

#if DARWIN_RUNNER
static int reload(darwin_container *container, uint64_t generation) {
    darwin_vfs *vfs = &container->vfs;
    void *data;
    size_t size;
    int error = map_file(container->run_path, "mounts", &data, &size);
    if (error != 0) {
        return error;
    }
    size_t count = size / sizeof(mount_record);
    darwin_mounts *mounts = mounts_create(count);
    if (mounts == nullptr) {
        munmap(data, size);
        return ENOMEM;
    }
    mounts->mapping = data;
    mounts->mapping_size = size;
    const mount_record *records = data;
    for (size_t i = 0; i < count; ++i) {
        const mount_record *entry = &records[i];
        darwin_mount *mount = calloc(1, sizeof(*mount));
        if (mount == nullptr) {
            darwin_mounts_release(mounts);
            return ENOMEM;
        }
        atomic_init(&mount->refs, 1);
        mount->guest = entry->guest;
        mount->guest_length = strlen(mount->guest);
        mount->host = entry->host;
        mount->host_length = strlen(mount->host);
        mount->directory = entry->directory;
        mount->device = entry->device;
        mount->options = (darwin_mount_options){
            .flags = entry->flags,
            .file_flags = entry->file_flags,
            .metadata = entry->metadata,
            .fd_directory = entry->fd_directory,
            .owner = entry->owner,
            .group = entry->group,
            .manifest_prefix = entry->manifest_prefix,
            .mount_points = entry->mount_points,
        };
        mount->manifest = vfs->manifest;
        mounts_insert(mounts, mount);
        mount->volume = mounts->entries[entry->volume];
        error = darwin_mount_open(mount);
        if (error != 0) {
            darwin_mounts_release(mounts);
            return error;
        }
    }
    mounts_swap(vfs, mounts);
    atomic_store_explicit(&vfs->generation, generation, memory_order_release);
    return 0;
}

void darwin_mounts_lock(void) {
    darwin_vfs *vfs = &darwin_runtime.vfs;
    pthread_mutex_lock(&vfs->lock);
    darwin_mounts *mounts = atomic_load(&vfs->mounts);
    for (size_t i = 0; i < DIRECTORY_BUCKETS; ++i) {
        while (atomic_exchange_explicit(&mounts->directories[i].busy, true, memory_order_acquire)) {
            sched_yield();
        }
    }
    darwin_meta_cache_locks(mounts, true);
}

void darwin_mounts_unlock(bool child) {
    darwin_vfs *vfs = &darwin_runtime.vfs;
    darwin_mounts *mounts = atomic_load(&vfs->mounts);
    darwin_meta_cache_locks(mounts, false);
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
#else
static int publish(darwin_container *container, const darwin_mounts *mounts) {
    mount_record *records = calloc(mounts->count, sizeof(*records));
    if (records == nullptr) {
        return ENOMEM;
    }
    for (size_t i = 0; i < mounts->count; ++i) {
        const darwin_mount *mount = mounts->entries[i];
        mount_record *entry = &records[i];
        strcpy(entry->guest, mount->guest);
        strcpy(entry->host, mount->host);
        if (mount->options.manifest_prefix != nullptr) {
            strcpy(entry->manifest_prefix, mount->options.manifest_prefix);
        }
        entry->device = mount->device;
        entry->flags = mount->options.flags;
        entry->file_flags = mount->options.file_flags;
        entry->metadata = mount->options.metadata;
        entry->fd_directory = mount->options.fd_directory;
        entry->owner = mount->options.owner;
        entry->group = mount->options.group;
        entry->directory = mount->directory;
        entry->mount_points = mount->options.mount_points;
        entry->volume = (uint32_t)i;
        if (mount->volume != mount) {
            for (size_t j = 0; j < i; ++j) {
                if (mounts->entries[j] == mount->volume) {
                    entry->volume = (uint32_t)j;
                    break;
                }
            }
        }
    }
    int dir = open(container->run_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int error = dir < 0 ? errno : darwin_file_provide(dir, "mounts", records, mounts->count * sizeof(*records), 0600);
    if (dir >= 0) {
        close(dir);
    }
    free(records);
    if (error == 0) {
        atomic_fetch_add_explicit(&container->registry->mount_generation, 1, memory_order_release);
    }
    return error;
}

int darwin_mounts_publish(darwin_container *container) {
    return publish(container, atomic_load(&container->vfs.mounts));
}

int darwin_mount_replace(darwin_container *container, const char *guest, darwin_mount *mount) {
    darwin_mounts *previous = atomic_load(&container->vfs.mounts);
    size_t count = previous == nullptr ? 0 : previous->count;
    if (count && !*guest) {
        return EBUSY;
    }
    darwin_mount *replaced = nullptr;
    darwin_mounts *mounts = mounts_create(count + 1);
    if (mounts == nullptr) {
        return ENOMEM;
    }
    for (size_t i = 0; i < count; ++i) {
        darwin_mount *entry = previous->entries[i];
        if (strcmp(entry->guest, guest) == 0) {
            replaced = entry;
        } else {
            atomic_fetch_add_explicit(&entry->refs, 1, memory_order_relaxed);
            mounts_insert(mounts, entry);
        }
    }
    if (mount != nullptr) {
        atomic_fetch_add_explicit(&mount->refs, 1, memory_order_relaxed);
        mounts_insert(mounts, mount);
    }
    int error = atomic_load(&container->registry->mount_generation) == 0 ? 0 : publish(container, mounts);
    if (error != 0) {
        darwin_mounts_release(mounts);
    } else {
        if (mount && replaced) {
            mount->made = replaced->made;
            mount->made_count = replaced->made_count;
            replaced->made = nullptr;
            replaced->made_count = 0;
        }
        mounts_swap(&container->vfs, mounts);
    }
    return error;
}
#endif

int darwin_mounts_init(darwin_container *container) {
    darwin_vfs *vfs = &container->vfs;
    pthread_mutex_init(&vfs->lock, nullptr);
    void *data;
    int error = map_file(container->system_path, "manifest", &data, &vfs->manifest_size);
    if (error != 0) {
        return error;
    }
    vfs->manifest = darwin_manifest_load(data, vfs->manifest_size);
    if (vfs->manifest == nullptr) {
        munmap(data, vfs->manifest_size);
        return EINVAL;
    }
#if DARWIN_RUNNER
    error = reload(container, atomic_load(&container->registry->mount_generation));
#endif
    return error;
}

darwin_mounts *darwin_mounts_acquire(darwin_container *container) {
    darwin_vfs *vfs = &container->vfs;
#if DARWIN_RUNNER
    if (atomic_load_explicit(&container->registry->mount_generation, memory_order_acquire) !=
        atomic_load_explicit(&vfs->generation, memory_order_acquire)) {
        pthread_mutex_lock(&vfs->lock);
        uint64_t generation = atomic_load(&container->registry->mount_generation);
        if (generation != atomic_load(&vfs->generation)) {
            int saved = errno;
            if (reload(container, generation) != 0) {
                atomic_store_explicit(&vfs->generation, generation, memory_order_release);
            }
            errno = saved;
        }
        pthread_mutex_unlock(&vfs->lock);
    }
#endif
    atomic_fetch_add(&vfs->readers, 1);
    darwin_mounts *mounts = atomic_load(&vfs->mounts);
    atomic_fetch_add_explicit(&mounts->refs, 1, memory_order_relaxed);
    atomic_fetch_sub(&vfs->readers, 1);
    return mounts;
}

void darwin_mounts_free(darwin_container *container) {
    darwin_vfs *vfs = &container->vfs;
    darwin_mounts_release(atomic_exchange(&vfs->mounts, nullptr));
    if (vfs->manifest != nullptr) {
        munmap((void *)vfs->manifest, vfs->manifest_size);
    }
    pthread_mutex_destroy(&vfs->lock);
}
