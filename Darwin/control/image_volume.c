// The files of an image that the app has open.
#include "control/fs_volume.h"
#include "shared/volume.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

static darwin_fs_volume *enter(const darwin_node *node) {
    darwin_fs_volume *volume = node->mount->options.image;
    if (!darwin_fs_volume_lock(volume)) {
        errno = EIO;
        return nullptr;
    }
    return volume;
}

// Return what the operation returned the way the system does.
static ssize_t leave_size(darwin_fs_volume *volume, ssize_t result) {
    darwin_fs_volume_unlock(volume);
    if (result < 0) {
        errno = -(int)result;
        return -1;
    }
    return result;
}

static int leave(darwin_fs_volume *volume, int result) {
    return (int)leave_size(volume, result);
}

// MARK: - Mounts and lookup

static int image_attach(darwin_mount *mount, char **) {
    mount->fd = -1;
    mount->leaf = ".";
    mount->directory = true;
    darwin_fs_volume *volume = mount->options.image;
    if (!darwin_fs_volume_lock(volume)) {
        return EIO;
    }
    mount->root_ino = APFS_ROOT_INO;
    uint8_t type = DT_DIR;
    int error = 0;
    for (const char *cursor = mount->host; error == 0 && *(cursor += strspn(cursor, "/")) != '\0';) {
        size_t length = strcspn(cursor, "/");
        error = darwin_fs_lookup(volume, mount->root_ino, cursor, length, &mount->root_ino, &type, nullptr);
        cursor += length;
    }
    darwin_fs_volume_unlock(volume);
    return error != 0 ? -error : type == DT_DIR ? 0 : ENOTDIR;
}

static int read_lookup(void *volume, apfs_ino_t dir, const char *name, size_t length, apfs_ino_t *ino, uint8_t *type,
                       apfs_stat *stat) {
    return darwin_fs_lookup(volume, dir, name, length, ino, type, stat);
}

static int read_getattr(void *volume, apfs_ino_t ino, apfs_stat *stat) {
    return darwin_fs_getattr(volume, ino, stat);
}

static int image_find(darwin_node *node, darwin_walk *walk) {
    static const darwin_image_reader reader = {.lookup = read_lookup, .getattr = read_getattr};
    darwin_fs_volume *volume = enter(node);
    if (volume == nullptr) {
        return -1;
    }
    int result = darwin_image_find(node, walk, &reader);
    darwin_fs_volume_unlock(volume);
    return result;
}

// MARK: - Attributes

static int image_stat(const darwin_node *node, int, struct stat *info) {
    *info = node->host;
    return 0;
}

static int change(const darwin_node *node, uint32_t mask, apfs_stat *stat) {
    darwin_fs_volume *volume = enter(node);
    return volume == nullptr ? -1 : leave(volume, darwin_fs_setattr(volume, node->ino, mask, stat));
}

static int image_set_attr(const darwin_node *node, int, const darwin_attr *attr) {
    return change(node, APFS_SETATTR_MODE | APFS_SETATTR_UID | APFS_SETATTR_GID,
                  &(apfs_stat){.mode = (uint16_t)attr->mode, .uid = attr->uid, .gid = attr->gid});
}

static int image_set_times(const darwin_node *node, int, const struct timespec times[2]) {
    apfs_stat stat = {};
    uint32_t mask = darwin_image_times(times, &stat);
    return change(node, mask, &stat);
}

// MARK: - Content

static ssize_t image_read(const darwin_node *node, void *buffer, size_t size, off_t offset) {
    darwin_fs_volume *volume = enter(node);
    return volume == nullptr ? -1
                             : leave_size(volume, darwin_fs_read(volume, node->ino, buffer, size, (uint64_t)offset));
}

static ssize_t image_write(const darwin_node *node, const void *buffer, size_t size, off_t offset) {
    darwin_fs_volume *volume = enter(node);
    if (volume == nullptr) {
        return -1;
    }
    int error = darwin_fs_wait_writable(volume, node->ino);
    return leave_size(volume,
                      error != 0 ? error : darwin_fs_write(volume, node->ino, buffer, size, (uint64_t)offset, nullptr));
}

static ssize_t image_append(const darwin_node *node, const void *buffer, size_t size) {
    darwin_fs_volume *volume = enter(node);
    if (volume == nullptr) {
        return -1;
    }
    apfs_stat stat;
    int error = darwin_fs_wait_writable(volume, node->ino) ?: darwin_fs_getattr(volume, node->ino, &stat);
    return leave_size(volume,
                      error != 0 ? error : darwin_fs_write(volume, node->ino, buffer, size, stat.size, nullptr));
}

static int image_lock(const darwin_node *node, off_t start, void (^locked)(void)) {
    darwin_fs_volume *volume = enter(node);
    return volume == nullptr ? -1 : leave(volume, darwin_fs_lock_file(volume, node->ino, start, locked));
}

static int image_truncate(const darwin_node *node, off_t size) {
    darwin_fs_volume *volume = enter(node);
    return volume == nullptr ? -1
                             : leave(volume, darwin_fs_wait_writable(volume, node->ino)
                                                 ?: darwin_fs_truncate(volume, node->ino, (uint64_t)size));
}

static ssize_t image_readlink(const darwin_node *node, int, char *target, size_t size) {
    darwin_fs_volume *volume = enter(node);
    return volume == nullptr ? -1 : leave_size(volume, darwin_fs_readlink(volume, node->ino, target, size));
}

static int image_list(const darwin_node *node, bool (^entry)(const char *name, uint8_t type)) {
    apfs_dirent entries[32];
    size_t count = 0;
    uint64_t cookie = 0;
    do {
        darwin_fs_volume *volume = enter(node);
        if (volume == nullptr || leave(volume, darwin_fs_readdir(volume, node->ino, &cookie, entries,
                                                                 sizeof(entries) / sizeof(entries[0]), &count)) != 0) {
            return -1;
        }
        for (size_t i = 0; i < count; ++i) {
            if (!entry(entries[i].name, entries[i].dtype)) {
                return 0;
            }
        }
    } while (count != 0);
    return 0;
}

// MARK: - Creation

// Completes the node for the file that was made for it.
static int made(darwin_fs_volume *volume, darwin_node *node, int error, const apfs_stat *stat) {
    if (leave(volume, error) != 0) {
        return -1;
    }
    darwin_image_found(node, stat);
    return 0;
}

static int image_make(darwin_node *node, const darwin_attr *attr) {
    darwin_fs_volume *volume = enter(node);
    if (volume == nullptr) {
        return -1;
    }
    const char *name = darwin_node_name(node);
    size_t length = strlen(name);
    apfs_stat stat = {};
    int error;
    switch (attr->mode & S_IFMT) {
    case S_IFDIR:
        error = darwin_fs_mkdir(volume, node->parent_ino, name, length, attr->mode, attr->uid, attr->gid, &stat);
        break;
    case S_IFREG:
        error = darwin_fs_create(volume, node->parent_ino, name, length, attr->mode, attr->uid, attr->gid, &stat);
        break;
    default:
        error = darwin_fs_mknod(volume, node->parent_ino, name, length, attr->mode, attr->uid, attr->gid, 0, &stat);
    }
    return made(volume, node, error, &stat);
}

static int image_endpoint(const darwin_node *node, char host[PATH_MAX]) {
    darwin_fs_volume *volume = enter(node);
    if (volume == nullptr) {
        return -1;
    }
    return leave(volume, darwin_fs_endpoint_path(volume, node->ino, host));
}

static int image_remove(const darwin_node *node, bool directory) {
    darwin_fs_volume *volume = enter(node);
    if (volume == nullptr) {
        return -1;
    }
    const char *name = darwin_node_name(node);
    return leave(volume, directory ? darwin_fs_rmdir(volume, node->parent_ino, name, strlen(name))
                                   : darwin_fs_unlink(volume, node->parent_ino, name, strlen(name)));
}

static int image_make_socket(darwin_node *node, const darwin_attr *attr, int (^bind)(const char *host)) {
    char host[PATH_MAX];
    if (image_make(node, attr) != 0) {
        return -1;
    }
    if (image_endpoint(node, host) == 0 && bind(host) == 0) {
        return 0;
    }
    int saved = errno;
    image_remove(node, false);
    node->exists = false;
    errno = saved;
    return -1;
}

static int image_symlink(darwin_node *node, const char *target, const darwin_attr *attr) {
    darwin_fs_volume *volume = enter(node);
    if (volume == nullptr) {
        return -1;
    }
    const char *name = darwin_node_name(node);
    apfs_stat stat = {};
    int error = darwin_fs_symlink(volume, node->parent_ino, name, strlen(name), target, strlen(target), attr->mode,
                                  attr->uid, attr->gid, &stat);
    return made(volume, node, error, &stat);
}

static int image_link(const darwin_node *from, const darwin_node *to) {
    darwin_fs_volume *volume = enter(from);
    const char *name = darwin_node_name(to);
    return volume == nullptr ? -1
                             : leave(volume, darwin_fs_link(volume, from->ino, to->parent_ino, name, strlen(name)));
}

static int image_rename(const darwin_node *from, const darwin_node *to, unsigned flags) {
    darwin_fs_volume *volume = enter(from);
    const char *old_name = darwin_node_name(from);
    const char *new_name = darwin_node_name(to);
    return volume == nullptr
               ? -1
               : leave(volume, darwin_fs_rename(volume, from->parent_ino, old_name, strlen(old_name), to->parent_ino,
                                                new_name, strlen(new_name), darwin_image_rename_flags(flags)));
}

// MARK: - Host files

static int image_open(const darwin_node *node, int flags, const darwin_protection *) {
    char host[PATH_MAX];
    if (!S_ISFIFO(node->host.st_mode)) {
        errno = ENOTSUP;
        return -1;
    }
    if (image_endpoint(node, host) != 0 || (mkfifo(host, S_IRUSR | S_IWUSR) != 0 && errno != EEXIST)) {
        return -1;
    }
    return open(host, flags | O_NOFOLLOW);
}

static int image_host_path(const darwin_node *, char[PATH_MAX]) {
    errno = ENOTSUP;
    return -1;
}

const darwin_volume_ops darwin_image_volume = {
    .attach = image_attach,
    .find = image_find,
    .stat = image_stat,
    .set_attr = image_set_attr,
    .set_times = image_set_times,
    .read_at = image_read,
    .write_at = image_write,
    .append = image_append,
    .truncate = image_truncate,
    .lock = image_lock,
    .readlink = image_readlink,
    .list = image_list,
    .make = image_make,
    .make_socket = image_make_socket,
    .symlink = image_symlink,
    .link = image_link,
    .rename = image_rename,
    .remove = image_remove,
    .open = image_open,
    .host_path = image_host_path,
    .endpoint = image_endpoint,
};
