#include "control/mount.h"

#include "control/files.h"
#include "control/launchd.h"
#include "shared/container.h"
#include "shared/files.h"
#include "shared/log.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const dev_t mount_device_base = 0x01000010;

static dev_t device_allocate(darwin_container *container) {
    return mount_device_base + container->vfs.next_device++;
}

static bool mount_extensible(const darwin_mount *mount) {
    return mount->options.mount_points || (mount->options.flags & MNT_RDONLY) == 0;
}

static int node_make(darwin_node *node, mode_t mode, char ***made, size_t *made_count) {
    if (!mount_extensible(node->mount)) {
        return EROFS;
    }
    if (darwin_node_ops(node)->make(node, &(darwin_attr){.mode = mode}) != 0) {
        return errno;
    }
    *made = realloc(*made, (*made_count + 1) * sizeof(char *));
    (*made)[(*made_count)++] = strdup(node->guest);
    return 0;
}

static int path_make(darwin_container *container, const char *guest_path, bool directory, char *guest, char ***made,
                     size_t *made_count) {
    if (guest_path[0] != '/') {
        return EINVAL;
    }
    guest[0] = '\0';
    for (const char *cursor = guest_path; *(cursor += strspn(cursor, "/")) != '\0';) {
        size_t length = strcspn(cursor, "/");
        if ((length == 1 && cursor[0] == '.') || (length == 2 && cursor[0] == '.' && cursor[1] == '.')) {
            return EINVAL;
        }
        char candidate[DARWIN_PATH_MAX];
        if (snprintf(candidate, sizeof(candidate), "%s/%.*s", guest, (int)length, cursor) >= (int)sizeof(candidate)) {
            return ENAMETOOLONG;
        }
        cursor += length;
        bool last = cursor[strspn(cursor, "/")] == '\0';
        DARWIN_NODE(node);
        if (!darwin_namespace_resolve(container, candidate, !last, &node)) {
            return errno;
        }
        if (!node.exists) {
            int error = node_make(&node, !last || directory ? S_IFDIR | 0755 : S_IFREG | 0644, made, made_count);
            if (error != 0) {
                return error == EROFS ? ENOENT : error;
            }
        } else if ((!last || directory) != S_ISDIR(node.host.st_mode)) {
            return !last || directory ? ENOTDIR : EISDIR;
        }
        strcpy(guest, node.guest);
    }
    return 0;
}

static void made_free(char **made, size_t made_count) {
    for (size_t index = 0; index < made_count; ++index) {
        free(made[index]);
    }
    free(made);
}

int darwin_namespace_provide(darwin_container *container, const char *guest, const void *content, size_t size,
                             mode_t mode) {
    char parent[DARWIN_PATH_MAX];
    char resolved[DARWIN_PATH_MAX];
    strlcpy(parent, guest, sizeof(parent));
    char *slash = strrchr(parent, '/');
    if (slash == nullptr || slash[1] == '\0') {
        return EINVAL;
    }
    char **made = nullptr;
    size_t made_count = 0;
    *slash = '\0';
    int error = path_make(container, parent[0] == '\0' ? "/" : parent, true, resolved, &made, &made_count);
    made_free(made, made_count);
    DARWIN_NODE(node);
    if (error != 0 || !darwin_namespace_resolve(container, guest, false, &node)) {
        return error != 0 ? error : errno;
    }
    if (node.exists) {
        return 0;
    }
    if (!mount_extensible(node.mount)) {
        return EROFS;
    }
    return darwin_node_store(&node, &(darwin_attr){.mode = S_IFREG | mode}, content, size);
}

static void mount_point_remove(darwin_container *container, darwin_mount *mount) {
    for (size_t index = mount->made_count; index > 0; --index) {
        DARWIN_NODE(node);
        if (!darwin_namespace_resolve(container, mount->made[index - 1], false, &node) || !node.exists ||
            darwin_node_is_mount_point(&node) || (S_ISREG(node.host.st_mode) && node.host.st_size != 0) ||
            darwin_node_ops(&node)->remove(&node, S_ISDIR(node.host.st_mode)) != 0) {
            break;
        }
    }
}

static int publish(darwin_container *container, const darwin_mounts *mounts, char **error_message) {
    darwin_mount_record *records = calloc(mounts->count, sizeof(*records));
    for (size_t i = 0; i < mounts->count; ++i) {
        const darwin_mount *mount = mounts->entries[i];
        const darwin_mount_options *options = &mount->options;
        darwin_mount_record *record = &records[i];
        *record = (darwin_mount_record){
            .device = mount->device,
            .image_device = options->image_device,
            .flags = options->flags,
            .metadata = options->metadata,
            .fd_directory = options->fd_directory,
            .host_files = mount->ops->host_files,
            .system = options->system,
            .root_ino = mount->root_ino,
            .owner = options->owner,
            .group = options->group,
            .directory = mount->directory,
            .mount_points = options->mount_points,
        };
        strcpy(record->guest, mount->guest);
        strcpy(record->host, mount->host);
        while (mounts->entries[record->volume] != mount->volume) {
            ++record->volume;
        }
    }
    int error = darwin_file_provide(container->run_lock, "mounts", records, mounts->count * sizeof(*records), 0600);
    free(records);
    if (error == 0) {
        atomic_fetch_add_explicit(&container->registry->mount_generation, 1, memory_order_release);
    }
    return darwin_error(error_message, "write the mounts of", container->run_path, error);
}

int darwin_mounts_publish(darwin_container *container, char **error_message) {
    return publish(container, atomic_load(&container->vfs.mounts), error_message);
}

static int mount_replace(darwin_container *container, const char *guest, darwin_mount *mount, char **error_message) {
    const darwin_mounts *previous = atomic_load(&container->vfs.mounts);
    size_t count = previous == nullptr ? 0 : previous->count;
    if (count != 0 && *guest == '\0') {
        return EBUSY;
    }
    darwin_mount *replaced = nullptr;
    darwin_mounts *mounts = darwin_mounts_create(count + 1);
    if (mounts == nullptr) {
        return ENOMEM;
    }
    for (size_t i = 0; i < count; ++i) {
        darwin_mount *entry = previous->entries[i];
        if (strcmp(entry->guest, guest) == 0) {
            replaced = entry;
        } else {
            atomic_fetch_add_explicit(&entry->refs, 1, memory_order_relaxed);
            darwin_mounts_insert(mounts, entry);
        }
    }
    if (mount != nullptr) {
        atomic_fetch_add_explicit(&mount->refs, 1, memory_order_relaxed);
        darwin_mounts_insert(mounts, mount);
    }
    int error =
        atomic_load(&container->registry->mount_generation) == 0 ? 0 : publish(container, mounts, error_message);
    if (error != 0) {
        darwin_mounts_release(mounts);
        return error;
    }
    if (mount != nullptr && replaced != nullptr) {
        mount->made = replaced->made;
        mount->made_count = replaced->made_count;
        replaced->made = nullptr;
        replaced->made_count = 0;
    }
    darwin_mounts_swap(&container->vfs, mounts);
    return 0;
}

static int mount_create(const char *source, const darwin_mount_options *options, darwin_mount **out,
                        char **error_message) {
    darwin_mount *mount = calloc(1, sizeof(*mount));
    atomic_init(&mount->refs, 1);
    mount->fd = -1;
    mount->options = *options;
    mount->ops = options->ops ?: &darwin_host_volume;
    char host[PATH_MAX];
    if (mount->ops->host_files) {
        struct stat info;
        if (realpath(source, host) == nullptr || stat(host, &info) != 0) {
            int error = errno;
            darwin_mount_release(mount);
            return darwin_error(error_message, "stat", source, error);
        }
        mount->directory = S_ISDIR(info.st_mode);
        source = host;
    }
    mount->host = strdup(source);
    mount->host_length = strlen(source);
    int error = mount->ops->attach(mount, error_message);
    if (error != 0) {
        darwin_mount_release(mount);
        return darwin_error(error_message, "mount", source, error);
    }
    *out = mount;
    return 0;
}

int darwin_mount_alone(const char *source, const darwin_mount_options *options, darwin_mounts **out,
                       char **error_message) {
    darwin_mount *mount;
    int error = mount_create(source, options, &mount, error_message);
    if (error != 0) {
        return error;
    }
    mount->guest = strdup("");
    mount->volume = mount;
    mount->device = options->device;
    *out = darwin_mounts_create(1);
    darwin_mounts_insert(*out, mount);
    return 0;
}

int darwin_mount_add(darwin_container *container, const char *source, const char *guest_path,
                     const darwin_mount_options *options, char **error_message) {
    darwin_mount *mount;
    int error = mount_create(source, options, &mount, error_message);
    if (error != 0) {
        return error;
    }
    char guest[DARWIN_PATH_MAX];
    os_unfair_lock_lock(&container->vfs.lock);
    error = path_make(container, guest_path, mount->directory, guest, &mount->made, &mount->made_count);
    if (error != 0) {
        darwin_error(error_message, "make the mount point", guest_path, error);
        mount_point_remove(container, mount);
    } else {
        const darwin_mounts *mounts = atomic_load(&container->vfs.mounts);
        mount->guest = strdup(guest);
        mount->guest_length = strlen(guest);
        mount->volume = options->volume == nullptr ? mount : darwin_mount_covering(mounts, options->volume);
        mount->device = mount->volume != mount ? mount->volume->device : options->device ?: device_allocate(container);
        bool busy = mounts != nullptr && options->device != 0 &&
                    strcmp(darwin_mount_covering(mounts, guest)->guest, guest) == 0;
        error = busy ? EBUSY : mount_replace(container, guest, mount, error_message);
        if (error != 0) {
            mount_point_remove(container, mount);
        }
    }
    darwin_mount_release(mount);
    os_unfair_lock_unlock(&container->vfs.lock);
    if (error == 0) {
        darwin_launch_mounted(container);
    }
    return darwin_error(error_message, "mount", guest_path, error);
}

int swipterm_darwin_mount(darwin_container *container, const char *host_path, const char *guest_path, bool read_only,
                          uid_t owner, gid_t group, char **error_message) {
    darwin_mount_options options = {
        .flags = (read_only ? MNT_RDONLY : 0) | MNT_NOSUID,
        .metadata = DARWIN_METADATA_NONE,
        .owner = owner,
        .group = group,
        .removable = true,
    };
    return darwin_mount_add(container, host_path, guest_path, &options, error_message);
}

static int unmount_locked(darwin_container *container, darwin_mount *mount) {
    int error = mount_replace(container, mount->guest, nullptr, nullptr);
    if (!error) {
        mount_point_remove(container, mount);
    }
    return error;
}

static int unmount_device_locked(darwin_container *container, const darwin_mounts *mounts, dev_t device, uid_t uid,
                                 bool force, pid_t *busy) {
    for (size_t i = 0; i < mounts->count; ++i) {
        darwin_mount *mount = mounts->entries[i];
        if (mount->device != device) {
            continue;
        }
        if (!mount->options.removable) {
            return EBUSY;
        }
        if (uid != 0 && uid != mount->options.owner) {
            return EPERM;
        }
        for (size_t j = 0; j < mounts->count; ++j) {
            darwin_mount *other = mounts->entries[j];
            if (other != mount && path_within(other->guest, mount->guest, mount->guest_length)) {
                return EBUSY;
            }
        }
        int error = force ? 0 : darwin_mount_check_use(container, mount, busy);
        return error ?: unmount_locked(container, mount);
    }
    return EINVAL;
}

int darwin_unmount_device(darwin_container *container, dev_t device, uid_t uid, bool force, pid_t *busy) {
    os_unfair_lock_lock(&container->vfs.lock);
    darwin_mounts *mounts = darwin_mounts_acquire(container);
    int error = unmount_device_locked(container, mounts, device, uid, force, busy);
    darwin_mounts_release(mounts);
    os_unfair_lock_unlock(&container->vfs.lock);
    return error;
}

int swipterm_darwin_unmount(darwin_container *container, const char *guest_path) {
    DARWIN_NODE(node);
    os_unfair_lock_lock(&container->vfs.lock);
    int error = EINVAL;
    if (!darwin_namespace_resolve(container, guest_path, false, &node)) {
        error = errno;
    } else if (node.guest[0] != '\0' && strcmp(node.mount->guest, node.guest) == 0) {
        error = unmount_locked(container, node.mount);
    }
    os_unfair_lock_unlock(&container->vfs.lock);
    return error;
}
