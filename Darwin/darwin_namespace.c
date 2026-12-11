#include "darwin_internal.h"
#include "darwin_libc.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <libgen.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fsgetpath.h>
#include <sys/statvfs.h>
#include <unistd.h>

enum : int {
    MAX_SYMLINKS = 32,
};

static const dev_t devfs_device = 0x7f000001;
// st_dev of the first mount; later mounts count up from it.
static const dev_t mount_device_base = 0x01000010;

static const char *guest_display(const char *guest) {
    return guest[0] == '\0' ? "/" : guest;
}

static bool path_within(const char *path, const char *prefix, size_t prefix_length) {
    return strncmp(path, prefix, prefix_length) == 0 && (path[prefix_length] == '\0' || path[prefix_length] == '/');
}

static bool in_dev(const char *guest) {
    return path_within(guest, "/dev", 4);
}

// MARK: - Mount table

struct darwin_mounts {
    _Atomic uint32_t refs;
    size_t count;
    darwin_mount *entries[];
};

static darwin_mounts *mounts_retain(darwin_container *container) {
    pthread_mutex_lock(&container->lock);
    darwin_mounts *mounts = container->mounts;
    if (mounts != nullptr) {
        atomic_fetch_add_explicit(&mounts->refs, 1, memory_order_relaxed);
    }
    pthread_mutex_unlock(&container->lock);
    return mounts;
}

static void mounts_release(darwin_mounts *mounts) {
    if (mounts != nullptr && atomic_fetch_sub_explicit(&mounts->refs, 1, memory_order_acq_rel) == 1) {
        free(mounts);
    }
}

// The innermost mount that holds `guest`, considering only directory mounts when `directory` is set.
static darwin_mount *mount_covering(const darwin_mounts *mounts, const char *guest, bool directory) {
    darwin_mount *best = nullptr;
    for (size_t index = 0; mounts != nullptr && index < mounts->count; ++index) {
        darwin_mount *mount = mounts->entries[index];
        if ((!directory || mount->directory) && path_within(guest, mount->guest, mount->guest_length) &&
            (best == nullptr || mount->guest_length > best->guest_length)) {
            best = mount;
        }
    }
    return best;
}

static bool mount_below(const darwin_mounts *mounts, const char *guest) {
    size_t length = strlen(guest);
    for (size_t index = 0; mounts != nullptr && index < mounts->count; ++index) {
        const darwin_mount *mount = mounts->entries[index];
        if (mount->guest_length > length && strncmp(mount->guest, guest, length) == 0 && mount->guest[length] == '/') {
            return true;
        }
    }
    return false;
}

// Copies the table without the mount at `guest`; the copy has room for one more entry.
static darwin_mounts *mounts_copy_without(const darwin_mounts *mounts, const char *guest, bool *found) {
    size_t count = mounts == nullptr ? 0 : mounts->count;
    darwin_mounts *copy = calloc(1, sizeof(*copy) + (count + 1) * sizeof(darwin_mount *));
    atomic_init(&copy->refs, 1);
    *found = false;
    for (size_t index = 0; index < count; ++index) {
        if (strcmp(mounts->entries[index]->guest, guest) == 0) {
            *found = true;
            continue;
        }
        copy->entries[copy->count++] = mounts->entries[index];
    }
    return copy;
}

// Missing ancestors of a mount point become directories of the namespace, so only the part of `guest_path` that exists
// is resolved and the rest is appended as it is.
static int mount_point(darwin_container *container, const char *guest_path, char *guest) {
    if (guest_path[0] != '/') {
        return EINVAL;
    }
    char prefix[DARWIN_PATH_MAX];
    if (strlcpy(prefix, guest_path, sizeof(prefix)) >= sizeof(prefix)) {
        return ENAMETOOLONG;
    }
    darwin_node node;
    size_t resolved = strlen(prefix);
    while (!darwin_namespace_resolve(container, prefix, false, &node)) {
        if (errno != ENOENT) {
            return errno;
        }
        char *slash = strrchr(prefix, '/');
        resolved = (size_t)(slash - prefix);
        slash[slash == prefix ? 1 : 0] = '\0';
    }
    strcpy(guest, node.guest);
    size_t used = strlen(guest);
    for (const char *cursor = guest_path + resolved; *cursor != '\0';) {
        cursor += strspn(cursor, "/");
        size_t length = strcspn(cursor, "/");
        if (length == 0) {
            break;
        }
        if ((length == 1 && cursor[0] == '.') || (length == 2 && cursor[0] == '.' && cursor[1] == '.')) {
            return EINVAL;
        }
        if (used + 1 + length >= DARWIN_PATH_MAX) {
            return ENAMETOOLONG;
        }
        guest[used++] = '/';
        memcpy(guest + used, cursor, length);
        used += length;
        guest[used] = '\0';
        cursor += length;
    }
    return in_dev(guest) ? EINVAL : 0;
}

static void mount_free(darwin_mount *mount) {
    if (mount->fd >= 0) {
        close(mount->fd);
    }
    free(mount->guest);
    free(mount->host);
    free(mount->leaf);
    free(mount);
}

// Opens `host` (canonical) for a mount: the directory itself, or the directory holding a file.
static int mount_open(const char *host, bool directory, darwin_mount *mount) {
    if (directory) {
        mount->fd = open(host, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        mount->leaf = strdup(".");
    } else {
        char parent[PATH_MAX];
        char name[PATH_MAX];
        strlcpy(parent, host, sizeof(parent));
        strlcpy(name, host, sizeof(name));
        mount->fd = open(dirname(parent), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        mount->leaf = strdup(basename(name));
    }
    struct statfs info;
    if (mount->fd < 0 || fstatfs(mount->fd, &info) != 0) {
        return errno;
    }
    mount->host_fsid = info.f_fsid;
    return 0;
}

int darwin_mount_add(darwin_container *container, const char *host_path, const char *guest_path,
                     const darwin_mount_options *options) {
    char guest[DARWIN_PATH_MAX];
    int error = mount_point(container, guest_path, guest);
    if (error != 0) {
        return error;
    }
    char host[PATH_MAX];
    struct stat info;
    if (realpath(host_path, host) == nullptr || stat(host, &info) != 0) {
        return errno;
    }
    darwin_mount *mount = calloc(1, sizeof(*mount));
    mount->guest = strdup(guest);
    mount->guest_length = strlen(guest);
    mount->host = strdup(host);
    mount->host_length = strlen(host);
    mount->directory = S_ISDIR(info.st_mode);
    mount->options = *options;
    error = mount_open(host, mount->directory, mount);
    if (error != 0) {
        mount_free(mount);
        return error;
    }
    mount->marker = options->metadata == DARWIN_METADATA_XATTR && mount->directory &&
                    (options->flags & MNT_RDONLY) == 0 && darwin_meta_probe_marker(mount->fd);
    pthread_mutex_lock(&container->lock);
    mount->device = mount_device_base + container->next_device++;
    mount->next = container->mount_list;
    container->mount_list = mount;
    bool found;
    darwin_mounts *mounts = mounts_copy_without(container->mounts, guest, &found);
    mounts->entries[mounts->count++] = mount;
    darwin_mounts *previous = container->mounts;
    container->mounts = mounts;
    pthread_mutex_unlock(&container->lock);
    mounts_release(previous);
    return 0;
}

int swipterm_darwin_mount(swipterm_darwin_container *handle, const char *host_path, const char *guest_path,
                          bool read_only, uid_t owner, gid_t group) {
    darwin_container *container = (darwin_container *)handle;
    darwin_mount_options options = {
        .flags = (read_only ? MNT_RDONLY : 0) | MNT_NOSUID,
        .metadata = DARWIN_METADATA_NONE,
        .owner = owner,
        .group = group,
    };
    return darwin_mount_add(container, host_path, guest_path, &options);
}

int swipterm_darwin_unmount(swipterm_darwin_container *handle, const char *guest_path) {
    darwin_container *container = (darwin_container *)handle;
    char guest[DARWIN_PATH_MAX];
    int error = mount_point(container, guest_path, guest);
    if (error != 0) {
        return error;
    }
    pthread_mutex_lock(&container->lock);
    bool found;
    darwin_mounts *mounts = mounts_copy_without(container->mounts, guest, &found);
    darwin_mounts *previous = container->mounts;
    if (found) {
        container->mounts = mounts;
    }
    pthread_mutex_unlock(&container->lock);
    mounts_release(found ? previous : mounts);
    return found ? 0 : EINVAL;
}

void darwin_mounts_free(darwin_container *container) {
    mounts_release(container->mounts);
    container->mounts = nullptr;
    while (container->mount_list != nullptr) {
        darwin_mount *mount = container->mount_list;
        container->mount_list = mount->next;
        mount_free(mount);
    }
}

// MARK: - Devices

struct darwin_device {
    const char *name;
    mode_t mode;
    dev_t rdev;
    const char *target;
    // nullptr for terminals, which the terminal layer opens.
    const darwin_file_ops *ops;
};

static ssize_t null_read(darwin_file *file, void *buffer, size_t size) {
    (void)file;
    (void)buffer;
    (void)size;
    return 0;
}

static ssize_t zero_read(darwin_file *file, void *buffer, size_t size) {
    (void)file;
    memset(buffer, 0, size);
    return (ssize_t)size;
}

static ssize_t random_read(darwin_file *file, void *buffer, size_t size) {
    (void)file;
    arc4random_buf(buffer, size);
    return (ssize_t)size;
}

static ssize_t discard_write(darwin_file *file, const void *buffer, size_t size) {
    (void)file;
    (void)buffer;
    return (ssize_t)size;
}

static short device_poll(darwin_file *file, short events) {
    (void)file;
    return events & (POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM);
}

static uint64_t path_inode(const char *guest) {
    uint64_t hash = 0xcbf29ce484222325;
    for (const char *cursor = guest; *cursor != '\0'; ++cursor) {
        hash = (hash ^ (uint8_t)*cursor) * 0x100000001b3;
    }
    return hash | 1;
}

static void virtual_stat(darwin_container *container, const char *guest, mode_t mode, dev_t rdev, off_t size,
                         struct stat *info) {
    const struct timespec boot = container->boot_time;
    *info = (struct stat){
        .st_dev = devfs_device,
        .st_mode = mode,
        .st_nlink = S_ISDIR(mode) ? 2 : 1,
        .st_ino = path_inode(guest),
        .st_rdev = rdev,
        .st_atimespec = boot,
        .st_mtimespec = boot,
        .st_ctimespec = boot,
        .st_birthtimespec = boot,
        .st_size = size,
        .st_blksize = 4096,
    };
}

static int device_stat(darwin_file *file, struct stat *info) {
    const darwin_device *device = file->object;
    virtual_stat(darwin_process_current()->container, file->path, device->mode, device->rdev, 0, info);
    return 0;
}

static const darwin_file_ops null_ops = {
    .read = null_read,
    .write = discard_write,
    .poll = device_poll,
    .stat = device_stat,
};

static const darwin_file_ops zero_ops = {
    .read = zero_read,
    .write = discard_write,
    .poll = device_poll,
    .stat = device_stat,
};

static const darwin_file_ops random_ops = {
    .read = random_read,
    .write = discard_write,
    .poll = device_poll,
    .stat = device_stat,
};

static const mode_t directory_mode = S_IFDIR | 0555;

static ssize_t directory_read(darwin_file *file, void *buffer, size_t size) {
    (void)file;
    (void)buffer;
    (void)size;
    errno = EISDIR;
    return -1;
}

static int directory_stat(darwin_file *file, struct stat *info) {
    virtual_stat(darwin_process_current()->container, file->path, directory_mode, 0, 0, info);
    return 0;
}

static const darwin_file_ops directory_ops = {
    .read = directory_read,
    .stat = directory_stat,
};

// The entries of /dev, sorted by name.
static const darwin_device devices[] = {
    {.name = "fd", .mode = S_IFDIR | 0555},
    {.name = "null", .mode = S_IFCHR | 0666, .rdev = makedev(3, 2), .ops = &null_ops},
    {.name = "ptmx", .mode = S_IFCHR | 0666, .rdev = makedev(15, 0)},
    {.name = "random", .mode = S_IFCHR | 0666, .rdev = makedev(14, 0), .ops = &random_ops},
    {.name = "stderr", .mode = S_IFLNK | 0555, .target = "fd/2"},
    {.name = "stdin", .mode = S_IFLNK | 0555, .target = "fd/0"},
    {.name = "stdout", .mode = S_IFLNK | 0555, .target = "fd/1"},
    {.name = "tty", .mode = S_IFCHR | 0666, .rdev = makedev(2, 0)},
    {.name = "urandom", .mode = S_IFCHR | 0666, .rdev = makedev(14, 1), .ops = &random_ops},
    {.name = "zero", .mode = S_IFCHR | 0666, .rdev = makedev(3, 3), .ops = &zero_ops},
};

// /dev/ttysNNN, which the terminal layer describes.
static const darwin_device terminal_device = {.name = "ttys", .mode = S_IFCHR | 0620};

static const darwin_device *device_find(const char *name) {
    if (strncmp(name, "ttys", 4) == 0 && name[4] != '\0' && name[strspn(name + 4, "0123456789") + 4] == '\0') {
        return &terminal_device;
    }
    for (size_t index = 0; index < sizeof(devices) / sizeof(devices[0]); ++index) {
        if (strcmp(devices[index].name, name) == 0) {
            return &devices[index];
        }
    }
    return nullptr;
}

static uint8_t mode_type(mode_t mode) {
    return (uint8_t)IFTODT(mode);
}

// MARK: - Synthetic files

struct darwin_synthetic {
    char *guest;
    darwin_synthetic_read read;
    darwin_synthetic_size size;
    void *context;
    mode_t mode;
    struct darwin_synthetic *next;
};

static _Atomic(darwin_synthetic *) synthetics;

void darwin_synthetic_file_register(const char *guest_path, darwin_synthetic_read read, darwin_synthetic_size size,
                                    void *context) {
    darwin_synthetic *synthetic = calloc(1, sizeof(*synthetic));
    *synthetic = (darwin_synthetic){
        .guest = strdup(guest_path),
        .read = read,
        .size = size,
        .context = context,
        .mode = S_IFREG | 0444,
    };
    synthetic->next = atomic_load(&synthetics);
    while (!atomic_compare_exchange_weak(&synthetics, &synthetic->next, synthetic)) {
    }
}

static const darwin_synthetic *synthetic_find(const char *guest) {
    for (darwin_synthetic *synthetic = atomic_load(&synthetics); synthetic != nullptr; synthetic = synthetic->next) {
        if (strcmp(synthetic->guest, guest) == 0) {
            return synthetic;
        }
    }
    return nullptr;
}

// What reading a command shows: commands run in the runtime or the host, never from their file.
static const char command_content[] = "#!/bin/sh\necho \"$0: command provided by the host\" >&2\nexit 126\n";

static ssize_t command_read(void *context, void *buffer, size_t size, off_t offset) {
    (void)context;
    size_t length = sizeof(command_content) - 1;
    if ((size_t)offset >= length) {
        return 0;
    }
    size_t count = length - (size_t)offset < size ? length - (size_t)offset : size;
    memcpy(buffer, command_content + offset, count);
    return (ssize_t)count;
}

static size_t command_size(void *context) {
    (void)context;
    return sizeof(command_content) - 1;
}

static const darwin_synthetic command_synthetic = {
    .read = command_read,
    .size = command_size,
    .mode = S_IFREG | 0755,
};

typedef struct {
    const darwin_synthetic *synthetic;
    pthread_mutex_t lock;
    off_t offset;
} synthetic_state;

static ssize_t synthetic_pread(darwin_file *file, void *buffer, size_t size, off_t offset) {
    const darwin_synthetic *synthetic = ((synthetic_state *)file->object)->synthetic;
    return synthetic->read(synthetic->context, buffer, size, offset);
}

static ssize_t synthetic_read(darwin_file *file, void *buffer, size_t size) {
    synthetic_state *state = file->object;
    pthread_mutex_lock(&state->lock);
    ssize_t result = synthetic_pread(file, buffer, size, state->offset);
    if (result > 0) {
        state->offset += result;
    }
    pthread_mutex_unlock(&state->lock);
    return result;
}

static ssize_t synthetic_write(darwin_file *file, const void *buffer, size_t size) {
    (void)file;
    (void)buffer;
    (void)size;
    errno = EBADF;
    return -1;
}

static off_t synthetic_seek(darwin_file *file, off_t offset, int whence) {
    synthetic_state *state = file->object;
    pthread_mutex_lock(&state->lock);
    off_t base = whence == SEEK_SET   ? 0
                 : whence == SEEK_CUR ? state->offset
                 : whence == SEEK_END ? (off_t)state->synthetic->size(state->synthetic->context)
                                      : -1;
    off_t result = base < 0 || base + offset < 0 ? (errno = EINVAL, -1) : (state->offset = base + offset);
    pthread_mutex_unlock(&state->lock);
    return result;
}

static void synthetic_stat_of(darwin_container *container, const darwin_synthetic *synthetic, const char *guest,
                              struct stat *info) {
    virtual_stat(container, guest, synthetic->mode, 0, (off_t)synthetic->size(synthetic->context), info);
}

static int synthetic_stat(darwin_file *file, struct stat *info) {
    synthetic_stat_of(darwin_process_current()->container, ((synthetic_state *)file->object)->synthetic, file->path,
                      info);
    return 0;
}

static void synthetic_release(darwin_file *file) {
    synthetic_state *state = file->object;
    pthread_mutex_destroy(&state->lock);
    free(state);
}

static const darwin_file_ops synthetic_ops = {
    .read = synthetic_read,
    .write = synthetic_write,
    .poll = device_poll,
    .release = synthetic_release,
    .stat = synthetic_stat,
    .seek = synthetic_seek,
    .pread = synthetic_pread,
};

// MARK: - Resolution

// Determines what `node->guest` names. Sets `link` when it is a host symbolic link.
static bool classify(darwin_container *container, const darwin_mounts *mounts, darwin_node *node, bool *link) {
    const char *guest = node->guest;
    node->mount = nullptr;
    node->exists = false;
    node->descriptor = -1;
    node->device = nullptr;
    node->synthetic = nullptr;
    node->rel[0] = '\0';
    *link = false;
    if (in_dev(guest)) {
        if (guest[4] == '\0') {
            node->kind = DARWIN_NODE_DIRECTORY;
            return true;
        }
        const char *name = guest + 5;
        if (strncmp(name, "fd/", 3) == 0 && name[3] >= '0' && name[3] <= '9') {
            char *end;
            long descriptor = strtol(name + 3, &end, 10);
            if (*end == '\0' && descriptor < DARWIN_MAX_FDS) {
                node->kind = DARWIN_NODE_DESCRIPTOR;
                node->descriptor = (int)descriptor;
                return true;
            }
        }
        node->device = device_find(name);
        if (node->device == nullptr) {
            node->kind = DARWIN_NODE_MISSING;
        } else if (S_ISDIR(node->device->mode)) {
            node->kind = DARWIN_NODE_DIRECTORY;
        } else if (S_ISLNK(node->device->mode)) {
            node->kind = DARWIN_NODE_SYMLINK;
        } else {
            node->kind = DARWIN_NODE_DEVICE;
        }
        return true;
    }
    if ((node->synthetic = synthetic_find(guest)) != nullptr) {
        node->kind = DARWIN_NODE_SYNTHETIC;
        return true;
    }
    if (guest[0] != '\0' && darwin_command_exists(container, guest)) {
        node->kind = DARWIN_NODE_SYNTHETIC;
        node->synthetic = &command_synthetic;
        return true;
    }
    darwin_mount *mount = mount_covering(mounts, guest, false);
    if (mount == nullptr) {
        node->kind = mount_below(mounts, guest) ? DARWIN_NODE_DIRECTORY : DARWIN_NODE_MISSING;
        return true;
    }
    const char *suffix = guest + mount->guest_length;
    if (strlcpy(node->rel, suffix[0] == '\0' ? mount->leaf : suffix + 1, sizeof(node->rel)) >= sizeof(node->rel)) {
        errno = ENAMETOOLONG;
        return false;
    }
    node->kind = DARWIN_NODE_HOST;
    node->mount = mount;
    int saved = errno;
    if (fstatat(mount->fd, node->rel, &node->host, AT_SYMLINK_NOFOLLOW) == 0) {
        node->exists = true;
        *link = S_ISLNK(node->host.st_mode);
    } else {
        errno = saved;
        if (mount_below(mounts, guest)) {
            node->kind = DARWIN_NODE_DIRECTORY;
        }
    }
    return true;
}

static bool append_component(char *guest, const char *component, size_t length) {
    size_t used = strlen(guest);
    if (used + 1 + length >= DARWIN_PATH_MAX) {
        errno = ENAMETOOLONG;
        return false;
    }
    guest[used] = '/';
    memcpy(guest + used + 1, component, length);
    guest[used + 1 + length] = '\0';
    return true;
}

static void pop_component(char *guest) {
    char *slash = strrchr(guest, '/');
    if (slash != nullptr) {
        *slash = '\0';
    }
}

void darwin_node_attr(const darwin_node *node, darwin_attr *attr) {
    switch (node->kind) {
    case DARWIN_NODE_HOST:
        darwin_meta_get(node->mount, -1, node->rel, &node->host, attr);
        return;
    case DARWIN_NODE_SYNTHETIC:
        *attr = (darwin_attr){.mode = node->synthetic->mode};
        return;
    case DARWIN_NODE_DEVICE:
    case DARWIN_NODE_SYMLINK:
        *attr = (darwin_attr){.mode = node->device->mode};
        return;
    default:
        *attr = (darwin_attr){.mode = directory_mode};
        return;
    }
}

// Checks that the directory that `node` names can be searched by `cred` (nullptr for the runtime itself), and records
// its attributes as those of the parent of the next component.
static bool enter_directory(const darwin_cred *cred, darwin_node *node, darwin_attr *attr) {
    bool directory = node->kind == DARWIN_NODE_DIRECTORY ||
                     (node->kind == DARWIN_NODE_HOST && node->exists && S_ISDIR(node->host.st_mode));
    if (!directory) {
        errno = node->kind == DARWIN_NODE_MISSING || (node->kind == DARWIN_NODE_HOST && !node->exists) ? ENOENT
                                                                                                         : ENOTDIR;
        return false;
    }
    darwin_node_attr(node, attr);
    if (cred != nullptr && !darwin_cred_permits(cred, attr, X_OK, true)) {
        errno = EACCES;
        return false;
    }
    return true;
}

static bool resolve_with(darwin_container *container, const darwin_mounts *mounts, const darwin_cred *cred,
                         char *pending, bool follow, darwin_node *node) {
    node->guest[0] = '\0';
    node->has_parent = false;
    bool link;
    if (!classify(container, mounts, node, &link)) {
        return false;
    }
    int links = 0;
    char *cursor = pending;
    while (*cursor != '\0') {
        while (*cursor == '/') {
            cursor++;
        }
        if (*cursor == '\0') {
            break;
        }
        char *end = strchr(cursor, '/');
        size_t component_length = end == nullptr ? strlen(cursor) : (size_t)(end - cursor);
        char *rest = cursor + component_length;
        bool last = rest[strspn(rest, "/")] == '\0';
        bool trailing_slash = last && *rest == '/';
        darwin_attr parent;
        if (!enter_directory(cred, node, &parent)) {
            return false;
        }
        cursor = rest;
        if (component_length == 1 && cursor[-1] == '.') {
            continue;
        }
        if (component_length == 2 && cursor[-1] == '.' && cursor[-2] == '.') {
            pop_component(node->guest);
            node->has_parent = false;
            if (!classify(container, mounts, node, &link)) {
                return false;
            }
            continue;
        }
        bool parent_is_host = node->kind == DARWIN_NODE_HOST;
        if (!append_component(node->guest, cursor - component_length, component_length) ||
            !classify(container, mounts, node, &link)) {
            return false;
        }
        node->has_parent = parent_is_host;
        node->parent = parent;
        bool symlink = link || node->kind == DARWIN_NODE_SYMLINK;
        if (!symlink || (last && !follow && !trailing_slash)) {
            if (trailing_slash && node->kind == DARWIN_NODE_HOST && node->exists && !S_ISDIR(node->host.st_mode)) {
                errno = ENOTDIR;
                return false;
            }
            continue;
        }
        if (++links > MAX_SYMLINKS) {
            errno = ELOOP;
            return false;
        }
        char target[DARWIN_PATH_MAX];
        if (link) {
            ssize_t target_length = readlinkat(node->mount->fd, node->rel, target, sizeof(target) - 1);
            if (target_length <= 0) {
                errno = target_length == 0 ? ENOENT : errno;
                return false;
            }
            target[target_length] = '\0';
        } else {
            strcpy(target, node->device->target);
        }
        char next[DARWIN_PATH_MAX * 2];
        int length = snprintf(next, sizeof(next), "%s%s", target, cursor);
        if (length >= (int)DARWIN_PATH_MAX) {
            errno = ENAMETOOLONG;
            return false;
        }
        if (target[0] == '/') {
            node->guest[0] = '\0';
        } else {
            pop_component(node->guest);
        }
        node->has_parent = false;
        if (!classify(container, mounts, node, &link)) {
            return false;
        }
        memcpy(pending, next, (size_t)length + 1);
        cursor = pending;
    }
    return true;
}

static bool resolve_from(darwin_container *container, const darwin_cred *cred, const char *base, const char *path,
                         bool follow, darwin_node *node) {
    if (path[0] == '\0') {
        errno = ENOENT;
        return false;
    }
    char pending[DARWIN_PATH_MAX * 2];
    int length = snprintf(pending, sizeof(pending), "%s/%s", path[0] == '/' ? "" : base, path);
    if (length >= (int)DARWIN_PATH_MAX) {
        errno = ENAMETOOLONG;
        return false;
    }
    darwin_mounts *mounts = mounts_retain(container);
    bool resolved = resolve_with(container, mounts, cred, pending, follow, node);
    mounts_release(mounts);
    return resolved;
}

bool darwin_namespace_resolve(darwin_container *container, const char *path, bool follow, darwin_node *node) {
    return resolve_from(container, nullptr, "", path, follow, node);
}

// The guest path of the directory that relative paths of `dirfd` start from.
static bool resolve_base(darwin_process *process, int dirfd, char base[DARWIN_PATH_MAX]) {
    if (dirfd == AT_FDCWD) {
        pthread_mutex_lock(&process->fd_lock);
        darwin_file *cwd = process->cwd == nullptr ? nullptr : darwin_file_retain(process->cwd);
        pthread_mutex_unlock(&process->fd_lock);
        if (cwd == nullptr) {
            base[0] = '\0';
            return true;
        }
        bool found = darwin_file_guest_path(cwd, base);
        darwin_file_release(cwd);
        return found;
    }
    darwin_file *file = darwin_fd_borrow(process, dirfd);
    if (file == nullptr) {
        return false;
    }
    struct stat info;
    bool directory = file->fd >= 0 ? fstat(file->fd, &info) == 0 && S_ISDIR(info.st_mode)
                                   : file->ops == &directory_ops;
    bool found = directory ? darwin_file_guest_path(file, base) : (errno = ENOTDIR, false);
    darwin_file_put(file);
    return found;
}

bool darwin_node_resolve_at(darwin_process *process, int dirfd, const char *path, bool follow, darwin_node *node) {
    char base[DARWIN_PATH_MAX];
    if (path[0] != '/' && !resolve_base(process, dirfd, base)) {
        return false;
    }
    const darwin_cred *cred = darwin_process_cred(process);
    bool resolved = resolve_from(process->container, cred, path[0] == '/' ? "" : base, path, follow, node);
    if (path[0] != '/' || (resolved && (node->kind != DARWIN_NODE_HOST || node->exists)) ||
        (!resolved && errno != ENOENT)) {
        return resolved;
    }
    // Host frameworks hand guests the host paths of mounted files (in the URLs of bundles, say): a path that names
    // nothing in the namespace but lies in a mount names the file there.
    char guest[DARWIN_PATH_MAX];
    darwin_node mounted;
    if (!darwin_guest_path_from_host(process->container, path, guest) ||
        !resolve_from(process->container, cred, "", guest, follow, &mounted) ||
        (mounted.kind == DARWIN_NODE_HOST && !mounted.exists)) {
        errno = ENOENT;
        return resolved;
    }
    *node = mounted;
    return true;
}

// MARK: - Guest paths

// The guest path of the host file at `host` (canonical) within `mount`, or false when it lies outside.
static bool guest_in_mount(const darwin_mount *mount, const char *host, char guest[DARWIN_PATH_MAX]) {
    if (!path_within(host, mount->host, mount->host_length)) {
        return false;
    }
    int written = snprintf(guest, DARWIN_PATH_MAX, "%s%s", mount->guest, host + mount->host_length);
    if (written >= (int)DARWIN_PATH_MAX) {
        return false;
    }
    if (guest[0] == '\0') {
        strcpy(guest, "/");
    }
    return true;
}

// Finds the visible mount that holds the host file at `host` and its guest path there.
static darwin_mount *mount_of_host(const darwin_mounts *mounts, const char *host, char guest[DARWIN_PATH_MAX]) {
    darwin_mount *best = nullptr;
    char candidate[DARWIN_PATH_MAX];
    for (size_t index = 0; mounts != nullptr && index < mounts->count; ++index) {
        darwin_mount *mount = mounts->entries[index];
        if ((best != nullptr && mount->host_length <= best->host_length) ||
            !guest_in_mount(mount, host, candidate) ||
            mount_covering(mounts, strcmp(candidate, "/") == 0 ? "" : candidate, false) != mount) {
            continue;
        }
        best = mount;
        strcpy(guest, candidate);
    }
    return best;
}

bool darwin_guest_path_from_host(darwin_container *container, const char *host, char guest[DARWIN_PATH_MAX]) {
    darwin_mounts *mounts = mounts_retain(container);
    bool found = mount_of_host(mounts, host, guest) != nullptr;
    mounts_release(mounts);
    return found;
}

darwin_mount *darwin_mount_of_host_fd(darwin_container *container, int fd) {
    char host[PATH_MAX];
    if (fcntl(fd, F_GETPATH, host) != 0) {
        return nullptr;
    }
    char guest[DARWIN_PATH_MAX];
    darwin_mounts *mounts = mounts_retain(container);
    darwin_mount *mount = mount_of_host(mounts, host, guest);
    mounts_release(mounts);
    return mount;
}

bool darwin_file_guest_path(darwin_file *file, char guest[DARWIN_PATH_MAX]) {
    if (file->fd < 0) {
        if (file->path == nullptr) {
            errno = ENOTDIR;
            return false;
        }
        strlcpy(guest, file->path, DARWIN_PATH_MAX);
        return true;
    }
    char host[PATH_MAX];
    if (file->mount == nullptr || fcntl(file->fd, F_GETPATH, host) != 0) {
        errno = file->mount == nullptr ? ENOTDIR : errno;
        return false;
    }
    if (guest_in_mount(file->mount, host, guest) ||
        darwin_guest_path_from_host(darwin_process_current()->container, host, guest)) {
        return true;
    }
    errno = ENOENT;
    return false;
}

// MARK: - Node operations

int darwin_node_host_path(const darwin_node *node, char host[PATH_MAX]) {
    if (node->kind != DARWIN_NODE_HOST) {
        errno = node->kind == DARWIN_NODE_MISSING ? ENOENT : ENOTSUP;
        return -1;
    }
    const darwin_mount *mount = node->mount;
    int length = !mount->directory || strcmp(node->rel, ".") == 0
                     ? snprintf(host, PATH_MAX, "%s", mount->host)
                     : snprintf(host, PATH_MAX, "%s/%s", mount->host, node->rel);
    if (length >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

int darwin_node_open_host(const darwin_node *node, int flags) {
    if (node->kind != DARWIN_NODE_HOST || !node->exists) {
        errno = node->kind == DARWIN_NODE_HOST || node->kind == DARWIN_NODE_MISSING ? ENOENT : EACCES;
        return -1;
    }
    return openat(node->mount->fd, node->rel, flags | O_CLOEXEC | (S_ISLNK(node->host.st_mode) ? 0 : O_NOFOLLOW_ANY));
}

int darwin_namespace_open(darwin_container *container, const char *path, int flags) {
    darwin_node node;
    return darwin_namespace_resolve(container, path, true, &node) ? darwin_node_open_host(&node, flags) : -1;
}

static bool mount_root(const darwin_node *node) {
    return strcmp(node->rel, node->mount->leaf) == 0;
}

bool darwin_node_at(darwin_process *process, const darwin_node *node, darwin_access access, darwin_at *at) {
    if (node->kind != DARWIN_NODE_HOST) {
        switch (node->kind) {
        case DARWIN_NODE_MISSING:
            errno = access == DARWIN_ACCESS_CREATE ? EPERM : ENOENT;
            break;
        case DARWIN_NODE_DIRECTORY:
            errno = access == DARWIN_ACCESS_CREATE ? EEXIST : access == DARWIN_ACCESS_READ ? ENOTSUP : EPERM;
            break;
        default:
            errno = access == DARWIN_ACCESS_CREATE ? EEXIST : access == DARWIN_ACCESS_READ ? ENOTSUP : EPERM;
            break;
        }
        return false;
    }
    const darwin_cred *cred = darwin_process_cred(process);
    bool read_only = (node->mount->options.flags & MNT_RDONLY) != 0;
    if (access == DARWIN_ACCESS_CREATE) {
        if (node->exists) {
            errno = EEXIST;
            return false;
        }
        if (read_only || !node->has_parent) {
            errno = EROFS;
            return false;
        }
        if (!darwin_cred_permits(cred, &node->parent, W_OK | X_OK, true)) {
            errno = EACCES;
            return false;
        }
    } else if (access != DARWIN_ACCESS_READ) {
        if (!node->exists) {
            errno = ENOENT;
            return false;
        }
        if (read_only) {
            errno = EROFS;
            return false;
        }
        darwin_attr attr;
        darwin_node_attr(node, &attr);
        switch (access) {
        case DARWIN_ACCESS_WRITE:
            if (!darwin_cred_permits(cred, &attr, W_OK, true)) {
                errno = EACCES;
                return false;
            }
            break;
        case DARWIN_ACCESS_OWNER:
            if (cred->uid != 0 && cred->uid != attr.uid) {
                errno = EPERM;
                return false;
            }
            break;
        case DARWIN_ACCESS_REMOVE:
            if (mount_root(node)) {
                errno = EBUSY;
                return false;
            }
            if (!node->has_parent || !darwin_cred_permits(cred, &node->parent, W_OK | X_OK, true)) {
                errno = node->has_parent ? EACCES : EPERM;
                return false;
            }
            if ((node->parent.mode & S_ISVTX) != 0 && cred->uid != 0 && cred->uid != attr.uid &&
                cred->uid != node->parent.uid) {
                errno = EPERM;
                return false;
            }
            break;
        default:
            break;
        }
    }
    static const char *const operations[] = {
        [DARWIN_ACCESS_WRITE] = "file-write-data",
        [DARWIN_ACCESS_OWNER] = "file-write-flags",
        [DARWIN_ACCESS_CREATE] = "file-write-create",
        [DARWIN_ACCESS_REMOVE] = "file-write-unlink",
    };
    if (access != DARWIN_ACCESS_READ && !darwin_sandbox_permits(process, operations[access], node->guest)) {
        return false;
    }
    *at = (darwin_at){.fd = node->mount->fd, .name = node->rel};
    return true;
}

int darwin_file_stat(darwin_file *file, struct stat *info) {
    if (file->fd >= 0) {
        if (fstat(file->fd, info) != 0) {
            return -1;
        }
        if (file->mount != nullptr) {
            darwin_meta_stat(file->mount, file->fd, nullptr, info);
        }
        return 0;
    }
    if (file->ops->stat == nullptr) {
        errno = ENOTSUP;
        return -1;
    }
    return file->ops->stat(file, info);
}

int darwin_node_stat(darwin_process *process, const darwin_node *node, struct stat *info) {
    switch (node->kind) {
    case DARWIN_NODE_HOST:
        if (!node->exists) {
            errno = ENOENT;
            return -1;
        }
        *info = node->host;
        darwin_meta_stat(node->mount, -1, node->rel, info);
        return 0;
    case DARWIN_NODE_DESCRIPTOR: {
        darwin_file *file = darwin_fd_borrow(process, node->descriptor);
        if (file == nullptr) {
            return -1;
        }
        int result = darwin_file_stat(file, info);
        darwin_file_put(file);
        return result;
    }
    case DARWIN_NODE_MISSING:
        errno = ENOENT;
        return -1;
    case DARWIN_NODE_SYNTHETIC:
        synthetic_stat_of(process->container, node->synthetic, node->guest, info);
        return 0;
    case DARWIN_NODE_SYMLINK:
        virtual_stat(process->container, node->guest, node->device->mode, 0, (off_t)strlen(node->device->target), info);
        return 0;
    case DARWIN_NODE_DEVICE:
        if (node->device == &terminal_device) {
            int error = darwin_tty_stat(process->container, node->guest, info);
            errno = error;
            return error == 0 ? 0 : -1;
        }
        virtual_stat(process->container, node->guest, node->device->mode, node->device->rdev, 0, info);
        return 0;
    case DARWIN_NODE_DIRECTORY:
        virtual_stat(process->container, node->guest, directory_mode, 0, 0, info);
        return 0;
    }
    errno = EINVAL;
    return -1;
}

int darwin_node_access(darwin_process *process, const darwin_node *node, int mode, bool effective) {
    struct stat info;
    if (darwin_node_stat(process, node, &info) != 0) {
        return -1;
    }
    if (mode == F_OK || node->kind == DARWIN_NODE_DESCRIPTOR) {
        return 0;
    }
    if ((mode & W_OK) != 0 && ((node->kind == DARWIN_NODE_HOST && (node->mount->options.flags & MNT_RDONLY) != 0) ||
                               node->kind == DARWIN_NODE_SYNTHETIC)) {
        errno = EROFS;
        return -1;
    }
    darwin_attr attr = {.uid = info.st_uid, .gid = info.st_gid, .mode = info.st_mode};
    if (!darwin_cred_permits(darwin_process_cred(process), &attr, mode, effective)) {
        errno = EACCES;
        return -1;
    }
    return 0;
}

ssize_t darwin_node_readlink(const darwin_node *node, char *buffer, size_t size) {
    switch (node->kind) {
    case DARWIN_NODE_HOST:
        if (!node->exists) {
            errno = ENOENT;
            return -1;
        }
        return readlinkat(node->mount->fd, node->rel, buffer, size);
    case DARWIN_NODE_SYMLINK: {
        size_t length = strlen(node->device->target);
        length = length < size ? length : size;
        memcpy(buffer, node->device->target, length);
        return (ssize_t)length;
    }
    case DARWIN_NODE_MISSING:
        errno = ENOENT;
        return -1;
    default:
        errno = EINVAL;
        return -1;
    }
}

// Flags that the guest's open(2) takes and the host open must not see: the runtime implements them itself.
static const int guest_only_flags = O_NONBLOCK | O_RESOLVE_BENEATH | O_NOFOLLOW | O_NOFOLLOW_ANY | O_EXLOCK | O_SHLOCK |
                                    O_CREAT | O_EXCL | O_CLOEXEC;

// Creates the missing host node as a regular file owned by the caller.
static int create_file(darwin_process *process, const darwin_node *node, int flags, mode_t mode) {
    darwin_at at;
    if (!darwin_node_at(process, node, DARWIN_ACCESS_CREATE, &at)) {
        return -1;
    }
    const darwin_cred *cred = darwin_process_cred(process);
    darwin_attr attr = {
        .uid = cred->uid,
        .gid = node->parent.gid,
        .mode = S_IFREG | (mode & ~process->umask & ALLPERMS),
    };
    mode_t host_mode = darwin_meta_host_mode(attr.mode);
    int fd = openat(at.fd, at.name, (flags & ~guest_only_flags) | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW_ANY,
                    host_mode);
    if (fd < 0) {
        return -1;
    }
    struct stat info;
    if (fstat(fd, &info) == 0) {
        if ((info.st_mode & ALLPERMS) != host_mode && fchmod(fd, host_mode) == 0) {
            info.st_mode = (info.st_mode & S_IFMT) | host_mode;
        }
        darwin_meta_set(node->mount, fd, nullptr, &info, &attr);
    }
    return fd;
}

static int open_existing(darwin_process *process, const darwin_node *node, int flags) {
    if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
        errno = EEXIST;
        return -1;
    }
    const struct stat *info = &node->host;
    if (S_ISLNK(info->st_mode) && (flags & O_SYMLINK) == 0) {
        errno = ELOOP;
        return -1;
    }
    if ((flags & O_DIRECTORY) != 0 && !S_ISDIR(info->st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    int access_mode = flags & O_ACCMODE;
    bool writing = access_mode != O_RDONLY || (flags & O_TRUNC) != 0;
    if (writing && S_ISDIR(info->st_mode)) {
        errno = EISDIR;
        return -1;
    }
    if (writing && (node->mount->options.flags & MNT_RDONLY) != 0) {
        errno = EROFS;
        return -1;
    }
    // O_EXEC and O_SEARCH (O_EXEC | O_DIRECTORY) need only execute or search permission.
    int wanted = (flags & O_EXEC) != 0 ? X_OK
                                       : (access_mode == O_RDONLY || access_mode == O_RDWR ? R_OK : 0) |
                                             (writing ? W_OK : 0);
    darwin_attr attr;
    darwin_node_attr(node, &attr);
    if (!S_ISLNK(info->st_mode) && !darwin_cred_permits(darwin_process_cred(process), &attr, wanted, true)) {
        errno = EACCES;
        return -1;
    }
    if (writing && !darwin_sandbox_permits(process, "file-write-data", node->guest)) {
        return -1;
    }
    int host_flags = (flags & ~(guest_only_flags | O_EXEC)) | O_CLOEXEC;
    if ((flags & O_SYMLINK) == 0) {
        host_flags |= O_NOFOLLOW_ANY;
    }
    if (S_ISFIFO(info->st_mode)) {
        host_flags |= flags & O_NONBLOCK;
    }
    return openat(node->mount->fd, node->rel, host_flags);
}

darwin_file *darwin_node_open(darwin_process *process, const darwin_node *node, int flags, mode_t mode) {
    int access_mode = flags & O_ACCMODE;
    const char *path = guest_display(node->guest);
    if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL) && node->kind != DARWIN_NODE_HOST &&
        node->kind != DARWIN_NODE_MISSING) {
        errno = EEXIST;
        return nullptr;
    }
    switch (node->kind) {
    case DARWIN_NODE_HOST: {
        int host_fd;
        if (node->exists) {
            host_fd = open_existing(process, node, flags);
        } else if ((flags & O_CREAT) == 0) {
            errno = ENOENT;
            host_fd = -1;
        } else {
            host_fd = create_file(process, node, flags, mode);
        }
        if (host_fd < 0) {
            return nullptr;
        }
        return darwin_file_create(host_fd, flags & ~(O_CLOEXEC | O_CREAT | O_EXCL), node->mount);
    }
    case DARWIN_NODE_DIRECTORY:
        if (access_mode != O_RDONLY) {
            errno = EISDIR;
            return nullptr;
        }
        return darwin_file_create_object(&directory_ops, nullptr, flags & ~O_CLOEXEC, path);
    case DARWIN_NODE_DEVICE:
        if ((flags & O_DIRECTORY) != 0) {
            errno = ENOTDIR;
            return nullptr;
        }
        if (node->device->ops == nullptr) {
            return darwin_tty_open(process, path, flags);
        }
        return darwin_file_create_object(node->device->ops, (void *)node->device, flags & ~O_CLOEXEC, path);
    case DARWIN_NODE_DESCRIPTOR:
        return darwin_fd_get(process, node->descriptor);
    case DARWIN_NODE_SYNTHETIC: {
        if ((flags & O_DIRECTORY) != 0) {
            errno = ENOTDIR;
            return nullptr;
        }
        if (access_mode != O_RDONLY || (flags & O_TRUNC) != 0) {
            errno = darwin_process_cred(process)->uid == 0 ? EROFS : EACCES;
            return nullptr;
        }
        synthetic_state *state = calloc(1, sizeof(*state));
        state->synthetic = node->synthetic;
        pthread_mutex_init(&state->lock, nullptr);
        darwin_file *file = darwin_file_create_object(&synthetic_ops, state, flags & ~O_CLOEXEC, path);
        file->stream = false;
        return file;
    }
    case DARWIN_NODE_SYMLINK:
        errno = ELOOP;
        return nullptr;
    case DARWIN_NODE_MISSING:
        errno = (flags & O_CREAT) != 0 ? EPERM : ENOENT;
        return nullptr;
    }
    errno = EINVAL;
    return nullptr;
}

// MARK: - File systems

static void statfs_devfs(struct statfs *info) {
    *info = (struct statfs){
        .f_bsize = 512,
        .f_iosize = 4096,
        .f_fsid = {.val = {(int32_t)devfs_device, 0}},
        .f_type = 0x13,
        .f_flags = MNT_LOCAL | MNT_DONTBROWSE | MNT_NOSUID,
    };
    strcpy(info->f_fstypename, "devfs");
    strcpy(info->f_mntonname, "/dev");
    strcpy(info->f_mntfromname, "devfs");
}

// Describes the host file system statistics in `info` as the mount that holds a file.
static void statfs_place(const darwin_mount *mount, struct statfs *info) {
    strlcpy(info->f_mntonname, guest_display(mount->guest), sizeof(info->f_mntonname));
    strlcpy(info->f_mntfromname, mount->host, sizeof(info->f_mntfromname));
    info->f_fsid = (fsid_t){.val = {(int32_t)mount->device, 0}};
    info->f_flags &= ~(uint32_t)(MNT_ROOTFS | MNT_RDONLY | MNT_NOSUID);
    info->f_flags |= mount->options.flags & (MNT_RDONLY | MNT_NOSUID);
    if (mount->guest[0] == '\0') {
        info->f_flags |= MNT_ROOTFS;
    }
}

static int statfs_mount(const darwin_mount *mount, struct statfs *info) {
    if (fstatfs(mount->fd, info) != 0) {
        return -1;
    }
    statfs_place(mount, info);
    return 0;
}

int darwin_node_statfs(darwin_container *container, const darwin_node *node, struct statfs *info) {
    if (node->kind == DARWIN_NODE_HOST) {
        return statfs_mount(node->mount, info);
    }
    if ((node->kind == DARWIN_NODE_DIRECTORY || node->kind == DARWIN_NODE_SYNTHETIC) && !in_dev(node->guest)) {
        darwin_mounts *mounts = mounts_retain(container);
        darwin_mount *mount = mount_covering(mounts, node->guest, true);
        if (mount == nullptr) {
            mount = mount_covering(mounts, "", true);
        }
        int result = mount == nullptr ? (errno = ENOENT, -1) : statfs_mount(mount, info);
        mounts_release(mounts);
        return result;
    }
    if (node->kind == DARWIN_NODE_MISSING) {
        errno = ENOENT;
        return -1;
    }
    statfs_devfs(info);
    return 0;
}

int darwin_file_statfs(darwin_container *container, darwin_file *file, struct statfs *info) {
    (void)container;
    if (file->fd < 0) {
        statfs_devfs(info);
        return 0;
    }
    if (fstatfs(file->fd, info) != 0) {
        return -1;
    }
    if (file->mount != nullptr) {
        statfs_place(file->mount, info);
    }
    return 0;
}

static int mount_compare(const void *left, const void *right) {
    return strcmp((*(darwin_mount *const *)left)->guest, (*(darwin_mount *const *)right)->guest);
}

// Fills up to `capacity` entries of the mounted file systems and returns how many there are.
static int mounts_list(darwin_container *container, struct statfs *out, size_t capacity) {
    darwin_mounts *mounts = mounts_retain(container);
    size_t count = mounts == nullptr ? 0 : mounts->count;
    darwin_mount **sorted = malloc((count == 0 ? 1 : count) * sizeof(*sorted));
    if (count > 0) {
        memcpy(sorted, mounts->entries, count * sizeof(*sorted));
    }
    qsort(sorted, count, sizeof(*sorted), mount_compare);
    size_t total = 0;
    struct statfs info;
    for (size_t index = 0; index < count; ++index) {
        if (!sorted[index]->directory || statfs_mount(sorted[index], &info) != 0) {
            continue;
        }
        if (total < capacity) {
            out[total] = info;
        }
        total++;
        if (sorted[index]->guest[0] == '\0') {
            statfs_devfs(&info);
            if (total < capacity) {
                out[total] = info;
            }
            total++;
        }
    }
    free(sorted);
    mounts_release(mounts);
    return (int)total;
}

int shim_getfsstat(struct statfs *buffer, int size, int mode) {
    (void)mode;
    darwin_container *container = darwin_process_current()->container;
    size_t capacity = buffer == nullptr || size < 0 ? 0 : (size_t)size / sizeof(struct statfs);
    int total = mounts_list(container, buffer, capacity);
    return buffer == nullptr ? total : (int)((size_t)total < capacity ? (size_t)total : capacity);
}
DARWIN_SHIM(getfsstat)
DARWIN_SHIM_AS(getfsstat64, shim_getfsstat)

int shim_getmntinfo_r_np(struct statfs **result, int mode) {
    (void)mode;
    darwin_container *container = darwin_process_current()->container;
    int total = mounts_list(container, nullptr, 0);
    struct statfs *list = darwin_malloc((size_t)total * sizeof(*list));
    if (list == nullptr) {
        return 0;
    }
    total = mounts_list(container, list, (size_t)total);
    *result = list;
    return total;
}
DARWIN_SHIM(getmntinfo_r_np)

int shim_getmntinfo(struct statfs **result, int mode) {
    darwin_libc *libc = darwin_libc_current();
    struct statfs *list = nullptr;
    int total = shim_getmntinfo_r_np(&list, mode);
    if (total == 0) {
        return 0;
    }
    darwin_free(libc->mount_info);
    libc->mount_info = list;
    *result = list;
    return total;
}
DARWIN_SHIM(getmntinfo)
DARWIN_SHIM_AS(getmntinfo64, shim_getmntinfo)

static void statvfs_from(const struct statfs *source, struct statvfs *info) {
    uint64_t blocks = source->f_blocks;
    uint64_t free_blocks = source->f_bfree;
    uint64_t available = source->f_bavail;
    unsigned long fragment = source->f_bsize;
    while (blocks > UINT_MAX) {
        blocks >>= 1;
        free_blocks >>= 1;
        available >>= 1;
        fragment <<= 1;
    }
    *info = (struct statvfs){
        .f_bsize = source->f_iosize,
        .f_frsize = fragment,
        .f_blocks = (fsblkcnt_t)blocks,
        .f_bfree = (fsblkcnt_t)free_blocks,
        .f_bavail = (fsblkcnt_t)available,
        .f_files = (fsfilcnt_t)(source->f_files > UINT_MAX ? UINT_MAX : source->f_files),
        .f_ffree = (fsfilcnt_t)(source->f_ffree > UINT_MAX ? UINT_MAX : source->f_ffree),
        .f_favail = (fsfilcnt_t)(source->f_ffree > UINT_MAX ? UINT_MAX : source->f_ffree),
        .f_fsid = (unsigned long)source->f_fsid.val[0],
        .f_flag = ((source->f_flags & MNT_RDONLY) != 0 ? ST_RDONLY : 0) |
                  ((source->f_flags & MNT_NOSUID) != 0 ? ST_NOSUID : 0),
        .f_namemax = NAME_MAX,
    };
}

int shim_statvfs(const char *path, struct statvfs *info) {
    darwin_process *process = darwin_process_current();
    darwin_node node;
    struct statfs source;
    if (!darwin_node_resolve_at(process, AT_FDCWD, path, true, &node) ||
        darwin_node_statfs(process->container, &node, &source) != 0) {
        return -1;
    }
    statvfs_from(&source, info);
    return 0;
}
DARWIN_SHIM(statvfs)

int shim_fstatvfs(int fd, struct statvfs *info) {
    darwin_process *process = darwin_process_current();
    darwin_file *file = darwin_fd_borrow(process, fd);
    if (file == nullptr) {
        return -1;
    }
    struct statfs source;
    int result = darwin_file_statfs(process->container, file, &source);
    darwin_file_put(file);
    if (result == 0) {
        statvfs_from(&source, info);
    }
    return result;
}
DARWIN_SHIM(fstatvfs)

ssize_t shim_fsgetpath(char *buffer, size_t size, fsid_t *fsid, uint64_t object) {
    darwin_container *container = darwin_process_current()->container;
    darwin_mounts *mounts = mounts_retain(container);
    darwin_mount *mount = nullptr;
    for (size_t index = 0; mounts != nullptr && index < mounts->count && mount == nullptr; ++index) {
        if ((int32_t)mounts->entries[index]->device == fsid->val[0]) {
            mount = mounts->entries[index];
        }
    }
    char host[PATH_MAX];
    char guest[DARWIN_PATH_MAX];
    fsid_t host_fsid = mount == nullptr ? (fsid_t){} : mount->host_fsid;
    bool found = mount != nullptr && fsgetpath(host, sizeof(host), &host_fsid, object) >= 0 &&
                 (guest_in_mount(mount, host, guest) || mount_of_host(mounts, host, guest) != nullptr);
    mounts_release(mounts);
    if (!found) {
        errno = ENOENT;
        return -1;
    }
    size_t length = strlen(guest) + 1;
    if (length > size) {
        errno = ENOSPC;
        return -1;
    }
    memcpy(buffer, guest, length);
    return (ssize_t)length;
}
DARWIN_SHIM(fsgetpath)

// MARK: - Directories

typedef struct {
    char name[NAME_MAX + 1];
    // Shadows a host entry of the same name: a mount point, a synthetic file or a command.
    bool shadows;
    uint8_t type;
    ino_t inode;
    bool listed;
} extra_entry;

typedef struct {
    extra_entry *entries;
    size_t count;
    size_t capacity;
} extra_list;

static extra_entry *extra_add(extra_list *list, const char *name, size_t length) {
    for (size_t index = 0; index < list->count; ++index) {
        if (strlen(list->entries[index].name) == length && strncmp(list->entries[index].name, name, length) == 0) {
            return &list->entries[index];
        }
    }
    if (list->count == list->capacity) {
        list->capacity = list->capacity == 0 ? 8 : list->capacity * 2;
        list->entries = realloc(list->entries, list->capacity * sizeof(extra_entry));
    }
    extra_entry *entry = &list->entries[list->count++];
    *entry = (extra_entry){.type = DT_DIR};
    memcpy(entry->name, name, length < NAME_MAX ? length : NAME_MAX);
    return entry;
}

static void list_virtual(darwin_process *process, const char *guest, darwin_entry_visitor visit, void *context) {
    char path[DARWIN_PATH_MAX];
    visit(context, ".", DT_DIR, path_inode(guest));
    snprintf(path, sizeof(path), "%s", guest);
    pop_component(path);
    visit(context, "..", DT_DIR, path_inode(path));
    if (strcmp(guest, "/dev") == 0) {
        for (size_t index = 0; index < sizeof(devices) / sizeof(devices[0]); ++index) {
            snprintf(path, sizeof(path), "/dev/%s", devices[index].name);
            visit(context, devices[index].name, mode_type(devices[index].mode), path_inode(path));
        }
    } else if (strcmp(guest, "/dev/fd") == 0) {
        for (int fd = 0; fd < DARWIN_MAX_FDS; ++fd) {
            pthread_mutex_lock(&process->fd_lock);
            bool open = process->fds[fd] != nullptr;
            pthread_mutex_unlock(&process->fd_lock);
            if (open) {
                char name[16];
                snprintf(name, sizeof(name), "%d", fd);
                snprintf(path, sizeof(path), "/dev/fd/%d", fd);
                visit(context, name, DT_UNKNOWN, path_inode(path));
            }
        }
    }
}

typedef struct {
    extra_list *list;
    const char *directory;
} command_listing;

static void command_listed(void *context, const char *name) {
    command_listing *listing = context;
    extra_entry *entry = extra_add(listing->list, name, strlen(name));
    char path[DARWIN_PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", listing->directory, name);
    *entry = (extra_entry){.shadows = true, .type = DT_REG, .inode = path_inode(path)};
    strlcpy(entry->name, name, sizeof(entry->name));
}

// Collects the names that mounts, synthetic files and commands add to the listing of `guest`.
static void extras_collect(darwin_container *container, const darwin_mounts *mounts, const char *guest,
                           extra_list *list) {
    size_t length = strlen(guest);
    for (size_t index = 0; mounts != nullptr && index < mounts->count; ++index) {
        const darwin_mount *mount = mounts->entries[index];
        if (mount->guest_length <= length || strncmp(mount->guest, guest, length) != 0 || mount->guest[length] != '/') {
            continue;
        }
        const char *name = mount->guest + length + 1;
        size_t name_length = strcspn(name, "/");
        extra_entry *entry = extra_add(list, name, name_length);
        struct stat info;
        if (name[name_length] == '\0' && fstatat(mount->fd, mount->leaf, &info, AT_SYMLINK_NOFOLLOW) == 0) {
            entry->shadows = true;
            entry->type = mode_type(info.st_mode);
            entry->inode = info.st_ino;
        } else if (entry->inode == 0) {
            char path[DARWIN_PATH_MAX];
            snprintf(path, sizeof(path), "%s/%.*s", guest, (int)name_length, name);
            entry->inode = path_inode(path);
        }
    }
    for (darwin_synthetic *synthetic = atomic_load(&synthetics); synthetic != nullptr; synthetic = synthetic->next) {
        const char *slash = strrchr(synthetic->guest, '/');
        if ((size_t)(slash - synthetic->guest) == length && strncmp(synthetic->guest, guest, length) == 0) {
            extra_entry *entry = extra_add(list, slash + 1, strlen(slash + 1));
            *entry = (extra_entry){.shadows = true, .type = DT_REG, .inode = path_inode(synthetic->guest)};
            strlcpy(entry->name, slash + 1, sizeof(entry->name));
        }
    }
    command_listing listing = {.list = list, .directory = guest};
    darwin_commands_list(container, guest, command_listed, &listing);
    if (length == 0) {
        extra_entry *entry = extra_add(list, "dev", 3);
        entry->shadows = true;
        entry->inode = path_inode("/dev");
    }
}

static bool list_host(int host_fd, extra_list *extras, darwin_entry_visitor visit, void *context) {
    int fd = openat(host_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *source = fd < 0 ? nullptr : fdopendir(fd);
    if (source == nullptr) {
        if (fd >= 0) {
            close(fd);
        }
        return false;
    }
    struct dirent *entry;
    while ((entry = readdir(source)) != nullptr) {
        extra_entry *extra = nullptr;
        for (size_t index = 0; index < extras->count && extra == nullptr; ++index) {
            if (strcmp(extras->entries[index].name, entry->d_name) == 0) {
                extra = &extras->entries[index];
            }
        }
        if (extra != nullptr && extra->shadows) {
            continue;
        }
        if (extra != nullptr) {
            extra->listed = true;
        }
        visit(context, entry->d_name, entry->d_type, entry->d_ino);
    }
    closedir(source);
    return true;
}

bool darwin_directory_list(darwin_process *process, darwin_file *file, darwin_entry_visitor visit, void *context) {
    char guest[DARWIN_PATH_MAX];
    if (!darwin_file_guest_path(file, guest)) {
        return false;
    }
    if (strcmp(guest, "/") == 0) {
        guest[0] = '\0';
    }
    if (in_dev(guest)) {
        list_virtual(process, guest, visit, context);
        return true;
    }
    darwin_mounts *mounts = mounts_retain(process->container);
    extra_list extras = {};
    extras_collect(process->container, mounts, guest, &extras);
    bool listed = true;
    if (file->fd >= 0) {
        listed = list_host(file->fd, &extras, visit, context);
    } else {
        list_virtual(process, guest, visit, context);
    }
    for (size_t index = 0; listed && index < extras.count; ++index) {
        if (!extras.entries[index].listed) {
            visit(context, extras.entries[index].name, extras.entries[index].type, extras.entries[index].inode);
        }
    }
    free(extras.entries);
    mounts_release(mounts);
    return listed;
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
    int error = mount_open(host, true, mount);
    if (error == 0) {
        mount->marker = darwin_meta_probe_marker(mount->fd);
    }
    return error;
}

static void data_mount_close(darwin_mount *mount) {
    if (mount->fd >= 0) {
        close(mount->fd);
    }
    free(mount->guest);
    free(mount->host);
    free(mount->leaf);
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
