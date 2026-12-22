#include "darwin_namespace.h"
#include "darwin_server.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

static const dev_t mount_device_base = 0x01000010;

// Whether the runtime may make files in `mount` for mount points.
static bool mount_extensible(const darwin_mount *mount) {
    return mount->options.mount_points || (mount->options.flags & MNT_RDONLY) == 0;
}

// Makes the missing file that `node` names in its host directory, owned by root with `mode`, and records its host path.
static int node_make(darwin_node *node, mode_t mode, char ***made, size_t *made_count) {
    if (!mount_extensible(node->mount)) {
        return EROFS;
    }
    char host[PATH_MAX];
    if (darwin_node_host_path(node, host) != 0) {
        return errno;
    }
    mode_t host_mode = darwin_meta_host_mode(mode);
    int fd = -1;
    if (S_ISDIR(mode) ? mkdirat(node->mount->fd, node->rel, host_mode) != 0
                      : (fd = openat(node->mount->fd, node->rel, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, host_mode)) < 0) {
        return errno;
    }
    if (fd >= 0) {
        close(fd);
    }
    if (fstatat(node->mount->fd, node->rel, &node->host, AT_SYMLINK_NOFOLLOW) == 0) {
        node->exists = true;
        darwin_attr attr = {.mode = mode};
        darwin_meta_set(node->mount, -1, node->rel, &node->host, &attr);
    }
    *made = realloc(*made, (*made_count + 1) * sizeof(char *));
    (*made)[(*made_count)++] = strdup(host);
    return 0;
}

// Finds the directory or file at `guest_path`, making it and its missing ancestors where the runtime may write, and
// records what it made in `made`, outermost first.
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

int darwin_file_provide(int directory, const char *rel, const void *content, size_t size, mode_t mode) {
    char temporary[PATH_MAX];
    if (snprintf(temporary, sizeof(temporary), "%s.%08x%08x", rel, arc4random(), arc4random()) >= PATH_MAX) {
        return ENAMETOOLONG;
    }
    int fd = openat(directory, temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd < 0) {
        return errno;
    }
    int error = fchmod(fd, mode) == 0 ? darwin_write_all(fd, content, size) : errno;
    close(fd);
    if (error == 0 && renameat(directory, temporary, directory, rel) != 0) {
        error = errno;
    }
    if (error != 0) {
        unlinkat(directory, temporary, 0);
    }
    return error;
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
    error = darwin_file_provide(node.mount->fd, node.rel, content, size, darwin_meta_host_mode(S_IFREG | mode));
    if (error == 0 && fstatat(node.mount->fd, node.rel, &node.host, AT_SYMLINK_NOFOLLOW) == 0) {
        darwin_attr attr = {.mode = S_IFREG | mode};
        darwin_meta_set(node.mount, -1, node.rel, &node.host, &attr);
    }
    return error;
}

// Removes what the runtime made for a mount point that is no longer one, as far as it is still empty.
static void mount_point_remove(darwin_mount *mount) {
    for (size_t index = mount->made_count; index > 0; --index) {
        const char *host = mount->made[index - 1];
        struct stat info;
        if (lstat(host, &info) != 0 ||
            (S_ISDIR(info.st_mode) ? rmdir(host) : info.st_size == 0 ? unlink(host) : (errno = ENOTEMPTY, -1)) != 0) {
            break;
        }
    }
}

dev_t darwin_mount_allocate_device(darwin_container *container) {
    pthread_mutex_lock(&container->vfs.lock);
    dev_t device = mount_device_base + container->vfs.next_device++;
    pthread_mutex_unlock(&container->vfs.lock);
    return device;
}

int darwin_mount_add(darwin_container *container, const char *host_path, const char *guest_path,
                     const darwin_mount_options *options) {
    char host[PATH_MAX];
    struct stat info;
    if (realpath(host_path, host) == nullptr || stat(host, &info) != 0) {
        return errno;
    }
    darwin_mount *mount = calloc(1, sizeof(*mount));
    atomic_init(&mount->refs, 1);
    mount->manifest = container->vfs.manifest;
    mount->host = strdup(host);
    mount->host_length = strlen(host);
    mount->directory = S_ISDIR(info.st_mode);
    mount->options = *options;
    mount->options.manifest_prefix = options->manifest_prefix == nullptr ? nullptr : strdup(options->manifest_prefix);
    char guest[DARWIN_PATH_MAX];
    pthread_mutex_lock(&container->vfs.lock);
    int error = darwin_mount_open(mount);
    if (error == 0) {
        // A mount point must exist, as for mount(2); the runtime makes it where it can.
        error = path_make(container, guest_path, mount->directory, guest, &mount->made, &mount->made_count);
        if (error != 0) {
            mount_point_remove(mount);
        }
    }
    if (error == 0) {
        mount->guest = strdup(guest);
        mount->guest_length = strlen(guest);
        mount->volume = options->root_volume ? darwin_mount_covering(atomic_load(&container->vfs.mounts), "") : mount;
        mount->device = options->root_volume ? mount->volume->device :
                        options->device ?: mount_device_base + container->vfs.next_device++;
        if (options->device && !strcmp(darwin_mount_covering(atomic_load(&container->vfs.mounts), guest)->guest, guest)) {
            error = EBUSY;
        } else {
            error = darwin_mount_replace(container, guest, mount);
        }
        if (error != 0) {
            mount_point_remove(mount);
        }
    }
    darwin_mount_release(mount);
    pthread_mutex_unlock(&container->vfs.lock);
    return error;
}

int swipterm_darwin_mount(darwin_container *container, const char *host_path, const char *guest_path,
                          bool read_only, uid_t owner, gid_t group) {
    darwin_mount_options options = {
        .flags = (read_only ? MNT_RDONLY : 0) | MNT_NOSUID,
        .metadata = DARWIN_METADATA_NONE,
        .owner = owner,
        .group = group,
        .removable = true,
    };
    return darwin_mount_add(container, host_path, guest_path, &options);
}

static int unmount_locked(darwin_container *container, darwin_mount *mount) {
    int error = darwin_mount_replace(container, mount->guest, nullptr);
    if (!error) {
        mount_point_remove(mount);
    }
    return error;
}

// PROC_PIDVNODEPATHINFO contains two vnode paths. The other path queries end with one.
extern int proc_pidinfo(int, int, uint64_t, void *, int);
extern int proc_pidfdinfo(int, int, int, void *, int);

static int check_volume_use(darwin_container *container, const darwin_mount *mount, pid_t *busy) {
    const darwin_slot *slot = nullptr;
    pid_t pid;
    while (darwin_member_next(container->registry, &slot, &pid)) {
        if (busy) *busy = pid;
        union {
            char bytes[4 * MAXPATHLEN];
            struct {
                uint32_t fields[20];
                uint64_t address, size;
            } region;
        } info;
        int size = proc_pidinfo(pid, 9, 0, &info, sizeof(info));
        if (size < 2 * MAXPATHLEN) return !size && errno ? errno : EIO;
        if (path_within(info.bytes + size / 2 - MAXPATHLEN, mount->host, mount->host_length)) return EBUSY;
        int capacity = 32 * sizeof(uint64_t);
        uint64_t *threads;
        for (;;) {
            threads = malloc(capacity);
            if (!threads) return ENOMEM;
            size = proc_pidinfo(pid, 6, 0, threads, capacity);
            if (size < capacity) break;
            free(threads);
            if (capacity > INT_MAX / 2) return EOVERFLOW;
            capacity *= 2;
        }
        int error = 0;
        if (size <= 0 || size % sizeof(uint64_t)) error = !size && errno ? errno : EIO;
        for (int i = 0; !error && i < size / (int)sizeof(uint64_t); ++i) {
            int length = proc_pidinfo(pid, 10, threads[i], &info, sizeof(info));
            if (length < MAXPATHLEN) error = !length && errno ? errno : EIO;
            else if (path_within(info.bytes + length - MAXPATHLEN, mount->host, mount->host_length)) error = EBUSY;
        }
        free(threads);
        if (error) return error;
        capacity = (int)sizeof(darwin_fd_info) * (slot->max_files + DARWIN_RESERVED_FDS + 1);
        darwin_fd_info *fds = malloc(capacity);
        if (!fds) return ENOMEM;
        size = proc_pidinfo(pid, 1, 0, fds, capacity);
        if (size <= 0 || size % sizeof(*fds)) error = !size && errno ? errno : EIO;
        else if (size == capacity) error = EOVERFLOW;
        int count = size / (int)sizeof(*fds);
        for (int i = 0; !error && i < count; ++i) {
            if (fds[i].fd >= container->registry->max_files || fds[i].type != 1) continue;
            size = proc_pidfdinfo(pid, fds[i].fd, 2, &info, sizeof(info));
            if (size < MAXPATHLEN) error = !size && errno ? errno : EIO;
            else if (path_within(info.bytes + size - MAXPATHLEN, mount->host, mount->host_length)) error = EBUSY;
        }
        free(fds);
        if (error) return error;
        uint64_t next = 0;
        for (;;) {
            size = proc_pidinfo(pid, 8, next, &info, sizeof(info));
            // XNU's proc_pidregionpathinfo returns EINVAL at the end of the region list.
            if (!size && next && errno == EINVAL) break;
            if (size < MAXPATHLEN) return !size && errno ? errno : EIO;
            if (path_within(info.bytes + size - MAXPATHLEN, mount->host, mount->host_length)) return EBUSY;
            uint64_t end;
            if (__builtin_add_overflow(info.region.address, info.region.size, &end) || end <= next) return EIO;
            next = end;
        }
    }
    return 0;
}

static int unmount_device_locked(darwin_container *container, const darwin_mounts *mounts, dev_t device, uid_t uid, bool force, pid_t *busy) {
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
        if (!force) {
            int error = check_volume_use(container, mount, busy);
            if (!error && busy) *busy = 0;
            if (error) return error;
        }
        return unmount_locked(container, mount);
    }
    return EINVAL;
}

int darwin_unmount_device(darwin_container *container, dev_t device, uid_t uid, bool force, pid_t *busy) {
    pthread_mutex_lock(&container->vfs.lock);
    darwin_mounts *mounts = darwin_mounts_acquire(container);
    int error = unmount_device_locked(container, mounts, device, uid, force, busy);
    darwin_mounts_release(mounts);
    pthread_mutex_unlock(&container->vfs.lock);
    return error;
}

int swipterm_darwin_unmount(darwin_container *container, const char *guest_path) {
    DARWIN_NODE(node);
    pthread_mutex_lock(&container->vfs.lock);
    int error = EINVAL;
    if (!darwin_namespace_resolve(container, guest_path, false, &node)) {
        error = errno;
    } else if (node.guest[0] != '\0' && strcmp(node.mount->guest, node.guest) == 0) {
        error = unmount_locked(container, node.mount);
    }
    pthread_mutex_unlock(&container->vfs.lock);
    return error;
}

// MARK: - Data layer

// A mount of the data layer at `data_path` for working on it outside a running container.
static int data_mount_open(const char *data_path, darwin_mount *mount) {
    char host[PATH_MAX];
    *mount = (darwin_mount){.fd = -1};
    if (realpath(data_path, host) == nullptr) {
        return errno;
    }
    *mount = (darwin_mount){
        .fd = -1,
        .host = strdup(host),
        .host_length = strlen(host),
        .directory = true,
        .guest = strdup(""),
        .options = {.metadata = DARWIN_METADATA_XATTR, .owner = DARWIN_DATA_OWNER, .group = DARWIN_DATA_GROUP},
    };
    return darwin_mount_open(mount);
}

static void data_mount_close(darwin_mount *mount) {
    if (mount->fd >= 0) {
        close(mount->fd);
    }
    free((char *)mount->guest);
    free((char *)mount->host);
    darwin_meta_cache_free(mount->metadata_cache);
}

int swipterm_darwin_data_set_attributes(const char *data_path, const char *path, uid_t uid, gid_t gid, mode_t mode) {
    darwin_mount mount;
    int error = data_mount_open(data_path, &mount);
    struct stat info;
    if (error == 0 && fstatat(mount.fd, path, &info, AT_SYMLINK_NOFOLLOW) != 0) {
        error = errno;
    }
    if (error == 0) {
        darwin_attr attr = {.uid = uid, .gid = gid, .mode = (info.st_mode & S_IFMT) | (mode & ~S_IFMT)};
        error = darwin_meta_set(&mount, -1, path, &info, &attr) == 0 ? 0 : errno;
    }
    data_mount_close(&mount);
    return error;
}

int swipterm_darwin_data_get_attributes(const char *data_path, const char *path, uid_t *uid, gid_t *gid,
                                        mode_t *mode) {
    darwin_mount mount;
    int error = data_mount_open(data_path, &mount);
    struct stat info;
    if (error == 0 && fstatat(mount.fd, path, &info, AT_SYMLINK_NOFOLLOW) != 0) {
        error = errno;
    }
    if (error == 0) {
        darwin_attr attr;
        darwin_meta_get(&mount, -1, path, &info, &attr);
        *uid = attr.uid;
        *gid = attr.gid;
        *mode = attr.mode;
    }
    data_mount_close(&mount);
    return error;
}
