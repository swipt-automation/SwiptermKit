#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/root.h"
#include "runner/filesystem/vfd.h"
#include "runner/shim.h"
#include "shared/descriptors.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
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
    return darwin_node_stat(&node, info);
}
DARWIN_SHIM(fstatat)

int shim_stat(const char *path, struct stat *info) {
    return shim_fstatat(AT_FDCWD, path, info, 0);
}
DARWIN_SHIM(stat)

int shim_lstat(const char *path, struct stat *info) {
    return shim_fstatat(AT_FDCWD, path, info, AT_SYMLINK_NOFOLLOW);
}
DARWIN_SHIM(lstat)

DARWIN_SHIM_AS(stat64, shim_stat)

static key_t shim_ftok(const char *path, int id) {
    struct stat info;
    if (shim_stat(path, &info) != 0) {
        return (key_t)-1;
    }
    return (key_t)((uint32_t)id << 24 | ((uint32_t)info.st_dev & 0xff) << 16 | ((uint32_t)info.st_ino & 0xffff));
}
DARWIN_SHIM(ftok)
DARWIN_SHIM_AS(lstat64, shim_lstat)
DARWIN_SHIM_AS(fstatat64, shim_fstatat)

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
DARWIN_SHIM(fsctlat)

int shim_fsctl(const char *path, unsigned long command, void *data, unsigned int options) {
    return shim_fsctlat(AT_FDCWD, path, command, data, options);
}
DARWIN_SHIM(fsctl)

int shim_ffsctl(int fd, unsigned long command, void *data, unsigned int options) {
    if (darwin_fd_public(fd) && darwin_vfd_is_virtual(fd)) {
        errno = ENOTSUP;
        return -1;
    }
    return darwin_fd_visible(fd) ? ffsctl(fd, command, data, options) : -1;
}
DARWIN_SHIM(ffsctl)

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
DARWIN_SHIM(pathconf)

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
DARWIN_SHIM(faccessat)

int shim_access(const char *path, int mode) {
    return shim_faccessat(AT_FDCWD, path, mode, 0);
}
DARWIN_SHIM(access)

int darwin_accessx(const struct accessx_descriptor *list, size_t size, int *results, bool aliases) {
    size_t count = size < sizeof(*list) ? 0 : MIN(size, list[0].ad_name_offset) / sizeof(*list);
    if (size > ACCESSX_MAX_TABLESIZE || count > ACCESSX_MAX_DESCRIPTORS) {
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
    return 0;
}

static int shim_accessx_np(const struct accessx_descriptor *list, size_t size, int *results, uid_t) {
    return darwin_accessx(list, size, results, false);
}
DARWIN_SHIM(accessx_np)

int shim_unlinkat(int dirfd, const char *path, int flags) {
    DARWIN_NODE(node);
    return darwin_node_lookup(dirfd, path, false, DARWIN_ACCESS_REMOVE, &node)
               ? darwin_node_ops(&node)->remove(&node, (flags & (AT_REMOVEDIR | AT_REMOVEDIR_DATALESS)) != 0)
               : -1;
}
DARWIN_SHIM(unlinkat)

int shim_unlink(const char *path) {
    return shim_unlinkat(AT_FDCWD, path, 0);
}
DARWIN_SHIM(unlink)

int shim_rmdir(const char *path) {
    return shim_unlinkat(AT_FDCWD, path, AT_REMOVEDIR);
}
DARWIN_SHIM(rmdir)

int shim_remove(const char *path) {
    DARWIN_NODE(node);
    return darwin_node_lookup(AT_FDCWD, path, false, DARWIN_ACCESS_REMOVE, &node)
               ? darwin_node_ops(&node)->remove(&node, S_ISDIR(node.host.st_mode))
               : -1;
}
DARWIN_SHIM(remove)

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
DARWIN_SHIM(mkdirat)

int shim_mkdir(const char *path, mode_t mode) {
    return shim_mkdirat(AT_FDCWD, path, mode);
}
DARWIN_SHIM(mkdir)

int shim_mkfifoat(int dirfd, const char *path, mode_t mode) {
    return make_at(dirfd, path, S_IFIFO | (mode & ALLPERMS));
}
DARWIN_SHIM(mkfifoat)

int shim_mkfifo(const char *path, mode_t mode) {
    return shim_mkfifoat(AT_FDCWD, path, mode);
}
DARWIN_SHIM(mkfifo)

int shim_mknodat(int dirfd, const char *path, mode_t mode, dev_t device) {
    (void)device;
    if (!S_ISFIFO(mode)) {
        errno = EPERM;
        return -1;
    }
    return shim_mkfifoat(dirfd, path, mode & ~S_IFMT);
}
DARWIN_SHIM(mknodat)

int shim_mknod(const char *path, mode_t mode, dev_t device) {
    return shim_mknodat(AT_FDCWD, path, mode, device);
}
DARWIN_SHIM(mknod)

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
DARWIN_SHIM(renameatx_np)

int shim_renamex_np(const char *from, const char *to, unsigned int flags) {
    return shim_renameatx_np(AT_FDCWD, from, AT_FDCWD, to, flags);
}
DARWIN_SHIM(renamex_np)

int shim_renameat(int fromfd, const char *from, int tofd, const char *to) {
    return shim_renameatx_np(fromfd, from, tofd, to, 0);
}
DARWIN_SHIM(renameat)

int shim_rename(const char *from, const char *to) {
    return shim_renameatx_np(AT_FDCWD, from, AT_FDCWD, to, 0);
}
DARWIN_SHIM(rename)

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
DARWIN_SHIM(linkat)

int shim_link(const char *from, const char *to) {
    return shim_linkat(AT_FDCWD, from, AT_FDCWD, to, 0);
}
DARWIN_SHIM(link)

int shim_symlinkat(const char *target, int dirfd, const char *path) {
    DARWIN_NODE(node);
    if (!darwin_node_lookup_create(dirfd, path, S_IFLNK, &node)) {
        return -1;
    }
    darwin_attr attr = darwin_node_new_attr(&node, S_IFLNK | ACCESSPERMS);
    return darwin_node_ops(&node)->symlink(&node, target, &attr);
}
DARWIN_SHIM(symlinkat)

int shim_symlink(const char *target, const char *path) {
    return shim_symlinkat(target, AT_FDCWD, path);
}
DARWIN_SHIM(symlink)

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
    return darwin_node_ops(&node)->readlink(&node, -1, buffer, size);
}
DARWIN_SHIM(readlinkat)

ssize_t shim_readlink(const char *path, char *buffer, size_t size) {
    return shim_readlinkat(AT_FDCWD, path, buffer, size);
}
DARWIN_SHIM(readlink)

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
    return darwin_fd_find(fd, &node, true) ? darwin_node_ops(&node)->readlink(&node, fd, buffer, size) : -1;
}
DARWIN_SHIM(freadlink)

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
DARWIN_SHIM(truncate)

static void realpath_result(darwin_node *node, char resolved[PATH_MAX]) {
    darwin_root_strip(node->guest);
    strlcpy(resolved, guest_display(node->guest), PATH_MAX);
}

// macOS leaves the resolved path of the component that failed in the buffer, and programs use it for files that they
// are about to create.
static void realpath_failure(const char *path, char resolved[PATH_MAX]) {
    char rest[PATH_MAX], target[PATH_MAX];
    if (strlcpy(rest, path, sizeof(rest)) >= sizeof(rest)) {
        return;
    }
    int links = 0;
    for (char *end = rest; *end != '\0';) {
        end += strspn(end, "/");
        end += strcspn(end, "/");
        char next = *end;
        *end = '\0';
        DARWIN_NODE(node);
        bool found = darwin_node_resolve_at(AT_FDCWD, rest, true, &node);
        if (!found && errno == ENOTDIR) {
            return;
        }
        if (found) {
            realpath_result(&node, resolved);
            if (!node.exists) {
                return;
            }
            *end = next;
            continue;
        }
        bool looped = errno == ELOOP;
        if (!darwin_node_resolve_at(AT_FDCWD, rest, false, &node)) {
            return;
        }
        ssize_t length = -1;
        if (node.exists) {
            length = darwin_node_ops(&node)->readlink(&node, -1, target, sizeof(target) - 1);
        }
        realpath_result(&node, resolved);
        if (looped || length < 0 || ++links > MAXSYMLINKS) {
            return;
        }
        // The target of this link has the component that failed.
        target[length] = '\0';
        *rest = '\0';
        if (*target != '/') {
            strlcpy(rest, resolved, sizeof(rest));
            *(strrchr(rest, '/') + 1) = '\0';
        }
        if (strlcat(rest, target, sizeof(rest)) >= sizeof(rest)) {
            return;
        }
        end = rest;
    }
}

char *shim_realpath(const char *path, char *resolved) {
    DARWIN_NODE(node);
    // Unlike other functions, it takes files with slashes at the end.
    char trimmed[PATH_MAX];
    size_t length = path == nullptr ? 0 : strnlen(path, PATH_MAX);
    if (length > 1 && length < PATH_MAX && path[length - 1] == '/') {
        while (length > 1 && path[length - 1] == '/') {
            --length;
        }
        memcpy(trimmed, path, length);
        trimmed[length] = '\0';
        path = trimmed;
    }
    struct stat info;
    if (!darwin_node_resolve_at(AT_FDCWD, path, true, &node) || darwin_node_stat(&node, &info) != 0) {
        if (path != nullptr && resolved != nullptr) {
            int saved = errno;
            realpath_failure(path, resolved);
            errno = saved;
        }
        return nullptr;
    }
    darwin_root_strip(node.guest);
    const char *display = guest_display(node.guest);
    if (resolved == nullptr) {
        return strdup(display);
    }
    strlcpy(resolved, display, PATH_MAX);
    return resolved;
}
DARWIN_SHIM(realpath)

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
    parent = strdup(path);
    if (parent == nullptr) {
        result = ENOMEM;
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
    char *target = strdup(parent);
    if (target == nullptr) {
        result = ENOMEM;
        goto done;
    }
    if (shim_mkdirat(dirfd, target, mode) == 0) {
        free(target);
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
    free(target);
done:
    free(parent);
    errno = saved;
    return result;
}
DARWIN_SHIM(mkpathat_np)

int shim_mkpath_np(const char *path, mode_t mode) {
    return shim_mkpathat_np(AT_FDCWD, path, mode);
}
DARWIN_SHIM(mkpath_np)
