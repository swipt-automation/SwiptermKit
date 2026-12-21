#include "darwin_namespace.h"
#include "darwin_ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/fsgetpath.h>
#include <sys/statvfs.h>
#include <unistd.h>

static bool mount_root(const darwin_node *node) {
    return strcmp(node->rel, node->mount->leaf) == 0;
}

static bool node_permits(const darwin_node *node, darwin_access access) {
    if (access == DARWIN_ACCESS_READ) {
        return true;
    }
    if (access == DARWIN_ACCESS_CREATE) {
        if (node->exists) {
            errno = EEXIST;
            return false;
        }
    } else if (!node->exists) {
        errno = ENOENT;
        return false;
    }
    if ((node->mount->options.flags & MNT_RDONLY) != 0) {
        errno = EROFS;
        return false;
    }
    const darwin_cred *cred = darwin_cred_current();
    bool check_owner = access == DARWIN_ACCESS_OWNER;
    if (access == DARWIN_ACCESS_CREATE || access == DARWIN_ACCESS_REMOVE) {
        if (access == DARWIN_ACCESS_REMOVE && mount_root(node)) {
            errno = EBUSY;
            return false;
        }
        if (!node->has_parent) {
            errno = access == DARWIN_ACCESS_CREATE ? EROFS : EPERM;
            return false;
        }
        if (!darwin_cred_permits(cred, &node->parent, W_OK | X_OK, true)) {
            errno = EACCES;
            return false;
        }
        check_owner = access == DARWIN_ACCESS_REMOVE && (node->parent.mode & S_ISVTX) != 0 &&
                      cred->uid != node->parent.uid;
    }
    if (cred->uid != 0 && (check_owner || access == DARWIN_ACCESS_WRITE)) {
        darwin_attr attr;
        darwin_node_attr(node, &attr);
        if (check_owner && cred->uid != attr.uid) {
            errno = EPERM;
            return false;
        }
        if (access == DARWIN_ACCESS_WRITE && !darwin_cred_permits(cred, &attr, W_OK, true)) {
            errno = EACCES;
            return false;
        }
    }
    static const char *const operations[] = {
        [DARWIN_ACCESS_WRITE] = "file-write-data",
        [DARWIN_ACCESS_OWNER] = "file-write-flags",
        [DARWIN_ACCESS_CREATE] = "file-write-create",
        [DARWIN_ACCESS_REMOVE] = "file-write-unlink",
    };
    return darwin_sandbox_permits(operations[access], node->guest);
}

bool darwin_node_at(const darwin_node *node, darwin_access access, darwin_at *at) {
    if (!node_permits(node, access)) {
        return false;
    }
    *at = darwin_node_location(node);
    return true;
}

int darwin_node_stat(const darwin_node *node, struct stat *info) {
    if (!node->exists) {
        errno = ENOENT;
        return -1;
    }
    *info = node->host;
    darwin_meta_stat(node->mount, -1, node->rel, info);
    return 0;
}

int darwin_node_access(const darwin_node *node, int mode, bool effective) {
    if (!node->exists) {
        errno = ENOENT;
        return -1;
    }
    if (mode == F_OK) {
        return 0;
    }
    if ((mode & W_OK) != 0 && (node->mount->options.flags & MNT_RDONLY) != 0) {
        errno = EROFS;
        return -1;
    }
    darwin_attr attr;
    darwin_node_attr(node, &attr);
    if (!darwin_cred_permits(darwin_cred_current(), &attr, mode, effective)) {
        errno = EACCES;
        return -1;
    }
    return 0;
}

static const int guest_only_flags = O_RESOLVE_BENEATH | O_NOFOLLOW | O_NOFOLLOW_ANY | O_CREAT | O_EXCL;

typedef struct {
    int protection_class;
    int flags;
} protection_options;

static int open_location(darwin_at at, int flags, mode_t mode, const protection_options *protection) {
    if (protection) {
        return openat_dprotected_np(at.fd, at.name, flags, protection->protection_class, protection->flags, mode);
    }
    return openat(at.fd, at.name, flags, mode);
}

static int create_file(const darwin_node *node, int flags, mode_t mode, const protection_options *protection) {
    darwin_at at = darwin_node_location(node);
    int fd = -1;
    if (node_permits(node, DARWIN_ACCESS_CREATE)) {
        fd = open_location(at, (flags & ~guest_only_flags) | O_CREAT | O_EXCL | O_NOFOLLOW_ANY,
                           darwin_meta_host_mode(mode), protection);
    }
    struct stat info;
    if (fd < 0) {
        if ((flags & O_EXCL) != 0 && errno != EEXIST) {
            int saved = errno;
            errno = fstatat(at.fd, at.name, &info, AT_SYMLINK_NOFOLLOW) == 0 ? EEXIST : saved;
        }
        return -1;
    }
    if (fstat(fd, &info) == 0) {
        darwin_attr attr = {
            .uid = darwin_cred_current()->uid,
            .gid = node->parent.gid,
            .mode = S_IFREG | (mode & ALLPERMS & (info.st_mode | S_ISUID | S_ISGID | S_ISVTX)),
        };
        darwin_meta_set(node->mount, fd, node->rel, &info, &attr);
    }
    darwin_quarantine_created(fd);
    return fd;
}

static int open_existing(const darwin_node *node, int flags, const protection_options *protection) {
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
    const darwin_cred *cred = darwin_cred_current();
    if (!S_ISLNK(info->st_mode) && (cred->uid != 0 || (wanted & X_OK) != 0)) {
        darwin_attr attr;
        darwin_node_attr(node, &attr);
        if (!darwin_cred_permits(cred, &attr, wanted, true)) {
            errno = EACCES;
            return -1;
        }
    }
    if (writing && !darwin_sandbox_permits("file-write-data", node->guest)) {
        return -1;
    }
    if (node->mount->options.fd_directory == DARWIN_FD_DIR_PROCESS && !mount_root(node)) {
        int fd = darwin_fd_number(node->rel);
        int status = fcntl(fd, F_GETFL);
        if (status < 0) {
            return -1;
        }
        if ((status & O_ACCMODE) != O_RDWR && (status & O_ACCMODE) != access_mode) {
            errno = EACCES;
            return -1;
        }
        return fcntl(fd, flags & O_CLOEXEC ? F_DUPFD_CLOEXEC : F_DUPFD, 0);
    }
    int host_flags = flags & ~(guest_only_flags | O_EXEC);
    if ((flags & O_SYMLINK) == 0) {
        host_flags |= O_NOFOLLOW_ANY;
    }
    darwin_at at = darwin_node_location(node);
    return open_location(at, host_flags, 0, protection);
}

static int open_guest(int dirfd, const char *path, int flags, mode_t mode, const protection_options *protection) {
    bool create_or_open = (flags & (O_CREAT | O_EXCL)) == O_CREAT;
    for (;;) {
        DARWIN_NODE(node);
        if (!darwin_node_resolve_open_at(dirfd, path, flags, &node)) {
            return -1;
        }
        if ((flags & O_RESOLVE_BENEATH) != 0) {
            DARWIN_NODE(base);
            if (path[0] == '/' ||
                (dirfd == AT_FDCWD ? shim_getcwd(base.guest, sizeof(base.guest)) == nullptr
                                   : !darwin_fd_resolve(dirfd, &base)) ||
                (strcmp(base.guest, "/") != 0 && !path_within(node.guest, base.guest, strlen(base.guest)))) {
                errno = ENOTCAPABLE;
                return -1;
            }
        }
        if (!node.exists && (flags & O_CREAT) == 0) {
            errno = ENOENT;
            return -1;
        }
        int fd = node.exists ? open_existing(&node, flags, protection)
                             : create_file(&node, flags, mode, protection);
        if (fd >= 0 || !create_or_open || errno != (node.exists ? ENOENT : EEXIST)) {
            return darwin_fd_created(fd);
        }
    }
}

int darwin_open_at(int dirfd, const char *path, int flags, mode_t mode) {
    return open_guest(dirfd, path, flags, mode, nullptr);
}

static int shim_open_dprotected_np(const char *path, int flags, int protection_class, int dpflags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, dpflags);
        mode = (mode_t)va_arg(args, int);
        va_end(args);
    }
    return open_guest(AT_FDCWD, path, flags, mode, &(protection_options){protection_class, dpflags});
}
DARWIN_SHIM(open_dprotected_np)

// MARK: - File systems

static int shim_unmount(const char *path, int flags) {
    dev_t device = darwin_mount_device(path, flags);
    if (device == -1) {
        return -1;
    }
    // The controller owns the mount table. A replacement at the same path has a different device.
    int fd = ipc_socket(&darwin_runtime, "control.sock", false);
    if (fd < 0) {
        return -1;
    }
    ipc_packet request = {.header = {.kind = IPC_UNMOUNT, .id = (uint32_t)device | ((uint64_t)(flags & MNT_FORCE) << 32)}};
    ipc_packet reply;
    int error;
    if (ipc_send(fd, &request) && ipc_receive(fd, &reply)) {
        error = (int)reply.header.id;
        ipc_dispose(&reply);
    } else {
        error = errno;
    }
    close(fd);
    if (error) {
        errno = error;
        return -1;
    }
    return 0;
}
DARWIN_SHIM(unmount)

// Describes the host file system statistics in `info` as the mount that holds a file.
static void statfs_place(const darwin_mount *mount, struct statfs *info) {
    mount = mount->volume;
    strlcpy(info->f_mntonname, guest_display(mount->guest), sizeof(info->f_mntonname));
    snprintf(info->f_mntfromname, sizeof(info->f_mntfromname), "/dev/disk%u", (unsigned)mount->device);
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

int darwin_node_statfs(const darwin_node *node, struct statfs *info) {
    if (!node->exists) {
        errno = ENOENT;
        return -1;
    }
    return statfs_mount(node->mount, info);
}

int darwin_fd_statfs(int fd, struct statfs *info) {
    if (!darwin_fd_visible(fd) || fstatfs(fd, info) != 0) {
        return -1;
    }
    DARWIN_NODE(node);
    if (darwin_fd_resolve(fd, &node)) {
        statfs_place(node.mount, info);
    }
    return 0;
}
DARWIN_SHIM_AS(fstatfs, darwin_fd_statfs)
DARWIN_SHIM_AS(fstatfs64, darwin_fd_statfs)

static int mount_compare(const void *left, const void *right) {
    return strcmp((*(darwin_mount *const *)left)->guest, (*(darwin_mount *const *)right)->guest);
}

// Fills up to `capacity` entries of the mounted file systems and returns how many there are.
static int mounts_list(darwin_container *container, struct statfs *out, size_t capacity) {
    darwin_mounts *mounts = darwin_mounts_acquire(container);
    size_t count = mounts->count;
    darwin_mount **sorted = malloc(count * sizeof(*sorted));
    memcpy(sorted, mounts->entries, count * sizeof(*sorted));
    qsort(sorted, count, sizeof(*sorted), mount_compare);
    size_t total = 0;
    struct statfs info;
    for (size_t index = 0; index < count; ++index) {
        if (!sorted[index]->directory || sorted[index]->volume != sorted[index] ||
            statfs_mount(sorted[index], &info) != 0) {
            continue;
        }
        if (total < capacity) {
            out[total] = info;
        }
        total++;
    }
    free(sorted);
    darwin_mounts_release(mounts);
    return (int)total;
}

int shim_getfsstat(struct statfs *buffer, int size, int mode) {
    (void)mode;
    darwin_container *container = &darwin_runtime;
    size_t capacity = buffer == nullptr || size < 0 ? 0 : (size_t)size / sizeof(struct statfs);
    int total = mounts_list(container, buffer, capacity);
    return buffer == nullptr ? total : (int)((size_t)total < capacity ? (size_t)total : capacity);
}
DARWIN_SHIM(getfsstat)
DARWIN_SHIM_AS(getfsstat64, shim_getfsstat)

int shim_getmntinfo_r_np(struct statfs **result, int mode) {
    (void)mode;
    darwin_container *container = &darwin_runtime;
    int total = mounts_list(container, nullptr, 0);
    struct statfs *list = malloc((size_t)total * sizeof(*list));
    if (list == nullptr) {
        return 0;
    }
    int capacity = total;
    total = mounts_list(container, list, (size_t)capacity);
    total = total < capacity ? total : capacity;
    *result = list;
    return total;
}
DARWIN_SHIM(getmntinfo_r_np)

int shim_getmntinfo(struct statfs **result, int mode) {
    static struct statfs *mount_info;
    struct statfs *list = nullptr;
    int total = shim_getmntinfo_r_np(&list, mode);
    if (total == 0) {
        return 0;
    }
    free(mount_info);
    mount_info = list;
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
    DARWIN_NODE(node);
    struct statfs source;
    if (!darwin_node_resolve_at(AT_FDCWD, path, true, &node) ||
        darwin_node_statfs(&node, &source) != 0) {
        return -1;
    }
    statvfs_from(&source, info);
    return 0;
}
DARWIN_SHIM(statvfs)

int shim_fstatvfs(int fd, struct statvfs *info) {
    struct statfs source;
    int result = darwin_fd_statfs(fd, &source);
    if (result == 0) {
        statvfs_from(&source, info);
    }
    return result;
}
DARWIN_SHIM(fstatvfs)

ssize_t shim_fsgetpath(char *buffer, size_t size, fsid_t *fsid, uint64_t object) {
    darwin_container *container = &darwin_runtime;
    darwin_mounts *mounts = darwin_mounts_acquire(container);
    char host[PATH_MAX];
    char guest[DARWIN_PATH_MAX];
    bool found = false;
    // Parts of the root volume share its device.
    for (size_t index = 0; index < mounts->count && !found; ++index) {
        darwin_mount *mount = mounts->entries[index];
        fsid_t host_fsid = mount->host_fsid;
        found = (int32_t)mount->device == fsid->val[0] && fsgetpath(host, sizeof(host), &host_fsid, object) >= 0 &&
                (darwin_guest_in_mount(mount, host, guest) || darwin_mount_of_host(mounts, host, guest) != nullptr);
    }
    darwin_mounts_release(mounts);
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
