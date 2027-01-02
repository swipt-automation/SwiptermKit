#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/root.h"
#include "runner/filesystem/vfd.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/copy.h"
#include "shared/descriptors.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/ipc.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

enum : int {
    // Private in <sys/fcntl.h>; rm(1) removes directories with it.
    AT_REMOVEDIR_DATALESS = 0x0100,
};

int shim_fstatat(int dirfd, const char *path, struct stat *info, int flags) {
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at_flags(dirfd, path, flags, &node)) {
        return -1;
    }
    struct stat found;
    return darwin_node_stat(&node, &found) == 0 && copyout(&found, info, sizeof(found)) ? 0 : -1;
}
DARWIN_CALL(fstatat)

int shim_stat(const char *path, struct stat *info) {
    return shim_fstatat(AT_FDCWD, path, info, 0);
}
DARWIN_CALL(stat)

int shim_lstat(const char *path, struct stat *info) {
    return shim_fstatat(AT_FDCWD, path, info, AT_SYMLINK_NOFOLLOW);
}
DARWIN_CALL(lstat)

DARWIN_CALL_AS(stat64, shim_stat)

static key_t shim_ftok(const char *path, int id) {
    struct stat info;
    if (shim_stat(path, &info) != 0) {
        return (key_t)-1;
    }
    return (key_t)((uint32_t)id << 24 | ((uint32_t)info.st_dev & 0xff) << 16 | ((uint32_t)info.st_ino & 0xffff));
}
DARWIN_CALL(ftok)
DARWIN_CALL_AS(lstat64, shim_lstat)
DARWIN_CALL_AS(fstatat64, shim_fstatat)

int shim_fsctlat(int dirfd, const char *path, unsigned long command, void *data, unsigned int options) {
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at(dirfd, path, (options & FSOPT_NOFOLLOW) == 0, &node) ||
        !darwin_node_permits(&node, DARWIN_ACCESS_READ)) {
        return -1;
    }
    char host[PATH_MAX];
    if (darwin_node_ops(&node)->host_path(&node, host) != 0) {
        return -1;
    }
    return fsctl(host, command, data, options | FSOPT_NOFOLLOW);
}
DARWIN_CALL(fsctlat)

int shim_fsctl(const char *path, unsigned long command, void *data, unsigned int options) {
    return shim_fsctlat(AT_FDCWD, path, command, data, options);
}
DARWIN_CALL(fsctl)

int shim_ffsctl(int fd, unsigned long command, void *data, unsigned int options) {
    if (darwin_fd_public(fd) && darwin_vfd_is_virtual(fd)) {
        errno = ENOTSUP;
        return -1;
    }
    return darwin_fd_visible(fd) ? ffsctl(fd, command, data, options) : -1;
}
DARWIN_CALL(ffsctl)

long shim_pathconf(const char *path, int name) {
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at(AT_FDCWD, path, true, &node) || !darwin_node_permits(&node, DARWIN_ACCESS_READ)) {
        return -1;
    }
    if (!node.exists) {
        errno = ENOENT;
        return -1;
    }
    return darwin_node_ops(&node)->pathconf(&node, -1, name);
}
DARWIN_CALL(pathconf)

static int access_node(const darwin_node *node, int mode, bool effective) {
    enum : int {
        READS = _READ_OK | _REXT_OK,
        WRITES = _WRITE_OK | _APPEND_OK | _RMFILE_OK | _WEXT_OK,
        EXECUTES = _EXECUTE_OK | _RMFILE_OK,
        OWNS = _WATTR_OK | _WPERM_OK | _CHOWN_OK,
    };

    int simple = (mode & (R_OK | W_OK | X_OK)) | ((mode & READS) != 0 ? R_OK : 0) | ((mode & WRITES) != 0 ? W_OK : 0) |
                 ((mode & EXECUTES) != 0 ? X_OK : 0);
    if (darwin_node_access(node, simple, effective) != 0) {
        return -1;
    }
    return ((mode & OWNS) == 0 || darwin_node_permits(node, DARWIN_ACCESS_OWNER)) &&
                   ((mode & _DELETE_OK) == 0 || darwin_node_permits(node, DARWIN_ACCESS_REMOVE))
               ? 0
               : -1;
}

int shim_faccessat(int dirfd, const char *path, int mode, int flags) {
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at_flags(dirfd, path, flags, &node)) {
        return -1;
    }
    return access_node(&node, mode, (flags & AT_EACCESS) != 0);
}
DARWIN_CALL(faccessat)

int shim_access(const char *path, int mode) {
    return shim_faccessat(AT_FDCWD, path, mode, 0);
}
DARWIN_CALL(access)

static int access_all(const struct accessx_descriptor *list, size_t size, int *out, bool aliases) {
    int results[ACCESSX_MAX_DESCRIPTORS];
    size_t count = size < sizeof(*list) ? 0 : MIN(size, list[0].ad_name_offset) / sizeof(*list);
    if (count > ACCESSX_MAX_DESCRIPTORS) {
        errno = ENOMEM;
        return -1;
    }
    const char *path = nullptr;
    for (size_t i = 0; i < count; ++i) {
        size_t offset = list[i].ad_name_offset;
        if (offset != 0) {
            if (offset >= size || offset < sizeof(*list)) {
                errno = EINVAL;
                return -1;
            }
            count = MIN(count, offset / sizeof(*list));
            path = (const char *)list + offset;
            const char *guest = aliases ? darwin_host_path_alias(path) : nullptr;
            path = guest != nullptr ? guest : path;
        }
        results[i] = shim_faccessat(AT_FDCWD, path, list[i].ad_flags, AT_EACCESS) == 0 ? 0 : errno;
    }
    return copyout(results, out, count * sizeof(*results)) ? 0 : -1;
}

int darwin_accessx(const struct accessx_descriptor *list, size_t size, int *results, bool aliases) {
    if (size > ACCESSX_MAX_TABLESIZE) {
        errno = ENOMEM;
        return -1;
    }
    struct accessx_descriptor *copy = copyin_memory(list, size);
    if (copy == nullptr) {
        return -1;
    }
    int result = access_all(copy, size, results, aliases);
    int saved = errno;
    runtime_free(copy);
    errno = saved;
    return result;
}
DARWIN_ENTRY(darwin_accessx)

static int shim_accessx_np(const struct accessx_descriptor *list, size_t size, int *results, uid_t) {
    return darwin_accessx(list, size, results, false);
}
DARWIN_CALL(accessx_np)

int shim_unlinkat(int dirfd, const char *path, int flags) {
    DARWIN_NODE(node);
    return darwin_node_lookup(dirfd, path, false, DARWIN_ACCESS_REMOVE, &node)
               ? darwin_node_ops(&node)->remove(&node, (flags & (AT_REMOVEDIR | AT_REMOVEDIR_DATALESS)) != 0)
               : -1;
}
DARWIN_CALL(unlinkat)

int shim_unlink(const char *path) {
    return shim_unlinkat(AT_FDCWD, path, 0);
}
DARWIN_CALL(unlink)

int shim_rmdir(const char *path) {
    return shim_unlinkat(AT_FDCWD, path, AT_REMOVEDIR);
}
DARWIN_CALL(rmdir)

int shim_remove(const char *path) {
    DARWIN_NODE(node);
    return darwin_node_lookup(AT_FDCWD, path, false, DARWIN_ACCESS_REMOVE, &node)
               ? darwin_node_ops(&node)->remove(&node, S_ISDIR(node.host.st_mode))
               : -1;
}
DARWIN_CALL(remove)

static int make_at(int dirfd, const char *path, mode_t mode) {
    DARWIN_NODE(node);
    if (!darwin_node_lookup_create(dirfd, path, mode, &node)) {
        return -1;
    }
    darwin_attr attr = darwin_node_new_attr(&node, mode);
    return darwin_node_ops(&node)->make(&node, &attr);
}

int shim_mkdirat(int dirfd, const char *path, mode_t mode) {
    return make_at(dirfd, path, S_IFDIR | (mode & ALLPERMS));
}
DARWIN_CALL(mkdirat)

int shim_mkdir(const char *path, mode_t mode) {
    return shim_mkdirat(AT_FDCWD, path, mode);
}
DARWIN_CALL(mkdir)

int shim_mkfifoat(int dirfd, const char *path, mode_t mode) {
    return make_at(dirfd, path, S_IFIFO | (mode & ALLPERMS));
}
DARWIN_CALL(mkfifoat)

int shim_mkfifo(const char *path, mode_t mode) {
    return shim_mkfifoat(AT_FDCWD, path, mode);
}
DARWIN_CALL(mkfifo)

int shim_mknodat(int dirfd, const char *path, mode_t mode, dev_t device) {
    (void)device;
    if (!S_ISFIFO(mode)) {
        errno = EPERM;
        return -1;
    }
    return shim_mkfifoat(dirfd, path, mode & ~S_IFMT);
}
DARWIN_CALL(mknodat)

int shim_mknod(const char *path, mode_t mode, dev_t device) {
    return shim_mknodat(AT_FDCWD, path, mode, device);
}
DARWIN_CALL(mknod)

static bool same_volume(const darwin_node *left, const darwin_node *right) {
    return left->mount->device == right->mount->device && darwin_node_ops(left) == darwin_node_ops(right);
}

int shim_renameatx_np(int fromfd, const char *from, int tofd, const char *to, unsigned int flags) {
    DARWIN_NODE(source);
    DARWIN_NODE(target);
    if (!darwin_node_resolve_pair(fromfd, from, tofd, to, false, &source, &target)) {
        return -1;
    }
    bool replaces = target.exists && (flags & RENAME_EXCL) == 0;
    if (!darwin_node_permits(&source, DARWIN_ACCESS_REMOVE) ||
        !(replaces ? darwin_node_permits(&target, DARWIN_ACCESS_REMOVE)
                   : darwin_node_permits_create(&target, source.host.st_mode))) {
        return -1;
    }
    if (!same_volume(&source, &target)) {
        errno = EXDEV;
        return -1;
    }
    return darwin_node_ops(&source)->rename(&source, &target, flags);
}
DARWIN_CALL(renameatx_np)

int shim_renamex_np(const char *from, const char *to, unsigned int flags) {
    return shim_renameatx_np(AT_FDCWD, from, AT_FDCWD, to, flags);
}
DARWIN_CALL(renamex_np)

int shim_renameat(int fromfd, const char *from, int tofd, const char *to) {
    return shim_renameatx_np(fromfd, from, tofd, to, 0);
}
DARWIN_CALL(renameat)

int shim_rename(const char *from, const char *to) {
    return shim_renameatx_np(AT_FDCWD, from, AT_FDCWD, to, 0);
}
DARWIN_CALL(rename)

int shim_linkat(int fromfd, const char *from, int tofd, const char *to, int flags) {
    DARWIN_NODE(source);
    DARWIN_NODE(target);
    if (!darwin_node_resolve_pair(fromfd, from, tofd, to, (flags & AT_SYMLINK_FOLLOW) != 0, &source, &target)) {
        return -1;
    }
    if (!source.exists) {
        errno = ENOENT;
        return -1;
    }
    if (!darwin_node_permits_create(&target, source.host.st_mode)) {
        return -1;
    }
    if (!same_volume(&source, &target)) {
        errno = EXDEV;
        return -1;
    }
    return darwin_node_ops(&source)->link(&source, &target);
}
DARWIN_CALL(linkat)

int shim_link(const char *from, const char *to) {
    return shim_linkat(AT_FDCWD, from, AT_FDCWD, to, 0);
}
DARWIN_CALL(link)

int shim_symlinkat(const char *target, int dirfd, const char *path) {
    DARWIN_NODE(node);
    char text[DARWIN_PATH_MAX];
    if (!copyin_string(target, text, sizeof(text)) || !darwin_node_lookup_create(dirfd, path, S_IFLNK, &node)) {
        return -1;
    }
    darwin_attr attr = darwin_node_new_attr(&node, S_IFLNK | ACCESSPERMS);
    return darwin_node_ops(&node)->symlink(&node, text, &attr);
}
DARWIN_CALL(symlinkat)

int shim_symlink(const char *target, const char *path) {
    return shim_symlinkat(target, AT_FDCWD, path);
}
DARWIN_CALL(symlink)

static ssize_t read_link(const darwin_node *node, int fd, char *buffer, size_t size) {
    char text[DARWIN_PATH_MAX];
    ssize_t length = darwin_node_ops(node)->readlink(node, fd, text, MIN(size, sizeof(text)));
    return length < 0 || copyout(text, buffer, (size_t)length) ? length : -1;
}

ssize_t shim_readlinkat(int dirfd, const char *path, char *buffer, size_t size) {
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at(dirfd, path, false, &node) ||
        (S_ISLNK(node.host.st_mode) && darwin_node_access(&node, R_OK, true) != 0)) {
        return -1;
    }
    if (!node.exists) {
        errno = ENOENT;
        return -1;
    }
    return read_link(&node, -1, buffer, size);
}
DARWIN_CALL(readlinkat)

ssize_t shim_readlink(const char *path, char *buffer, size_t size) {
    return shim_readlinkat(AT_FDCWD, path, buffer, size);
}
DARWIN_CALL(readlink)

ssize_t shim_freadlink(int fd, char *buffer, size_t size) {
    struct stat info;
    if (shim_fstat(fd, &info) != 0) {
        return -1;
    }
    darwin_attr attr = darwin_attr_from(&info);
    if (S_ISLNK(attr.mode) && !darwin_cred_permits(darwin_cred_current(), &attr, R_OK, true)) {
        errno = EACCES;
        return -1;
    }
    DARWIN_NODE(node);
    return darwin_fd_find(fd, &node, true) ? read_link(&node, fd, buffer, size) : -1;
}
DARWIN_CALL(freadlink)

int shim_truncate(const char *path, off_t length) {
    if (length < 0) {
        errno = EINVAL;
        return -1;
    }
    DARWIN_NODE(node);
    return darwin_node_lookup(AT_FDCWD, path, true, DARWIN_ACCESS_WRITE, &node)
               ? darwin_node_ops(&node)->truncate(&node, length)
               : -1;
}
DARWIN_CALL(truncate)

int shim_mkpathat_np(int dirfd, const char *path, mode_t mode) {
    int saved = errno;
    int result = 0;
    struct stat info;
    char *parent = nullptr;
    if (shim_mkdirat(dirfd, path, mode) == 0) {
        goto done;
    }
    if (errno == EEXIST || errno == EISDIR) {
        result = errno == EISDIR                            ? EEXIST
                 : shim_fstatat(dirfd, path, &info, 0) != 0 ? EIO
                 : S_ISDIR(info.st_mode)                    ? EEXIST
                                                            : ENOTDIR;
        goto done;
    }
    if (errno != ENOENT) {
        result = errno;
        goto done;
    }
    parent = copyin_text(path);
    if (parent == nullptr) {
        result = errno;
        goto done;
    }
    size_t length = strlen(parent);
    for (;;) {
        if (length > 2 && parent[length - 1] == '.' && parent[length - 2] == '/') {
            length -= 2;
        } else if (length > 1 && parent[length - 1] == '/') {
            length--;
        } else {
            break;
        }
    }
    parent[length] = '\0';
    char *target = runtime_strdup(parent);
    if (target == nullptr) {
        result = ENOMEM;
        goto done;
    }
    if (shim_mkdirat(dirfd, target, mode) == 0) {
        runtime_free(target);
        goto done;
    }
    unsigned depth = 0;
    mode_t fixed_mode = 0;
    for (;;) {
        char *slash = strrchr(parent, '/');
        if (slash == nullptr) {
            result = ENOENT;
            break;
        }
        *slash = '\0';
        depth++;
        if (shim_mkdirat(dirfd, parent, S_IRWXU | S_IRWXG | S_IRWXO) == 0) {
            if (shim_fstatat(dirfd, parent, &info, 0) != 0) {
                result = ENOENT;
                break;
            }
            if ((info.st_mode & (S_IWUSR | S_IXUSR)) != (S_IWUSR | S_IXUSR)) {
                fixed_mode = info.st_mode | S_IWUSR | S_IXUSR;
                if (shim_fchmodat(dirfd, parent, fixed_mode, 0) != 0) {
                    result = ENOENT;
                }
            }
            break;
        }
        if (errno == EEXIST) {
            if (shim_fstatat(dirfd, parent, &info, 0) != 0 || !S_ISDIR(info.st_mode)) {
                result = ENOTDIR;
            }
            break;
        }
        if (errno != ENOENT) {
            result = errno;
            break;
        }
    }
    while (result == 0 && depth > 1) {
        parent[strlen(parent)] = '/';
        depth--;
        if (shim_mkdirat(dirfd, parent, S_IRWXU | S_IRWXG | S_IRWXO) != 0) {
            if (errno != EEXIST) {
                result = errno;
            }
            continue;
        }
        if (fixed_mode != 0 && shim_fchmodat(dirfd, parent, fixed_mode, 0) != 0) {
            result = ENOENT;
        }
    }
    if (result == 0 && shim_mkdirat(dirfd, target, mode) != 0) {
        result = errno;
        if (errno == EEXIST && shim_fstatat(dirfd, target, &info, 0) == 0 && !S_ISDIR(info.st_mode)) {
            result = ENOTDIR;
        }
    }
    runtime_free(target);
done:
    runtime_free(parent);
    errno = saved;
    return result;
}
DARWIN_CALL(mkpathat_np)

int shim_mkpath_np(const char *path, mode_t mode) {
    return shim_mkpathat_np(AT_FDCWD, path, mode);
}
DARWIN_CALL(mkpath_np)

// MARK: - Clones

static int clone_file(const darwin_node *source, int fd, darwin_node *target, uint32_t flags) {
    const darwin_volume_ops *ops = darwin_node_ops(source);
    if (ops != darwin_node_ops(target) ||
        (!ops->host_files && source->mount->options.image != target->mount->options.image)) {
        errno = EXDEV;
        return -1;
    }
    struct stat info;
    if (ops->stat(source, fd, &info) != 0) {
        return -1;
    }
    darwin_attr attr = darwin_attr_from(&info);
    const darwin_cred *cred = darwin_cred_current();
    if (cred->uid != 0 || (flags & CLONE_NOOWNERCOPY) != 0) {
        attr = (darwin_attr){
            .uid = cred->uid,
            .gid = target->parent.gid,
            .mode = attr.mode & ~(S_ISUID | S_ISGID),
        };
    }
    return ops->clone(source, fd, target, &attr, flags);
}

int shim_fclonefileat(int fd, int dirfd, const char *path, uint32_t flags) {
    DARWIN_NODE(source);
    DARWIN_NODE(target);
    if (!darwin_fd_find(fd, &source, true) || !darwin_node_lookup_create(dirfd, path, source.host.st_mode, &target)) {
        return -1;
    }
    return clone_file(&source, fd, &target, flags);
}
DARWIN_CALL(fclonefileat)

int shim_clonefileat(int fromfd, const char *from, int tofd, const char *to, uint32_t flags) {
    DARWIN_NODE(source);
    DARWIN_NODE(target);
    if (!darwin_node_resolve_at(fromfd, from, (flags & CLONE_NOFOLLOW) == 0, &source) ||
        !darwin_node_resolve_at(tofd, to, false, &target)) {
        return -1;
    }
    if (!source.exists) {
        errno = ENOENT;
        return -1;
    }
    // XNU compares the volumes before it looks at what they allow.
    if (!target.exists && target.mount != source.mount && (target.mount->options.flags & MNT_RDONLY) != 0) {
        errno = EXDEV;
        return -1;
    }
    if (!darwin_node_permits_create(&target, source.host.st_mode)) {
        return -1;
    }
    darwin_attr attr;
    darwin_node_attr(&source, &attr);
    if (!darwin_cred_permits(darwin_cred_current(), &attr, R_OK, true)) {
        errno = EACCES;
        return -1;
    }
    return clone_file(&source, -1, &target, flags);
}
DARWIN_CALL(clonefileat)

int shim_clonefile(const char *from, const char *to, uint32_t flags) {
    return shim_clonefileat(AT_FDCWD, from, AT_FDCWD, to, flags);
}
DARWIN_CALL(clonefile)
