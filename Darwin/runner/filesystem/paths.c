#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/root.h"
#include "runner/shim.h"
#include "shared/files.h"
#include "shared/descriptors.h"
#include "shared/metadata.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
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
DARWIN_SHIM_AS(lstat64, shim_lstat)
DARWIN_SHIM_AS(fstatat64, shim_fstatat)

int shim_fsctlat(int dirfd, const char *path, unsigned long command, void *data, unsigned int options) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!darwin_node_lookup_host(dirfd, path, (options & FSOPT_NOFOLLOW) == 0, DARWIN_ACCESS_READ, &node, host)) {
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
    return darwin_fd_visible(fd) ? ffsctl(fd, command, data, options) : -1;
}
DARWIN_SHIM(ffsctl)

long shim_pathconf(const char *path, int name) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!darwin_node_lookup_host(AT_FDCWD, path, true, DARWIN_ACCESS_READ, &node, host)) {
        return -1;
    }
    return pathconf(host, name);
}
DARWIN_SHIM(pathconf)

int shim_faccessat(int dirfd, const char *path, int mode, int flags) {
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at_flags(dirfd, path, flags, &node)) {
        return -1;
    }
    return darwin_node_access(&node, mode, (flags & AT_EACCESS) != 0);
}
DARWIN_SHIM(faccessat)

int shim_access(const char *path, int mode) {
    return shim_faccessat(AT_FDCWD, path, mode, 0);
}
DARWIN_SHIM(access)

int shim_unlinkat(int dirfd, const char *path, int flags) {
    DARWIN_NODE(node);
    darwin_at at;
    if (!darwin_node_lookup(dirfd, path, false, DARWIN_ACCESS_REMOVE, &node, &at)) {
        return -1;
    }
    return unlinkat(at.fd, at.name, flags & (AT_REMOVEDIR | AT_REMOVEDIR_DATALESS));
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
    darwin_at at;
    if (!darwin_node_lookup(AT_FDCWD, path, false, DARWIN_ACCESS_REMOVE, &node, &at)) {
        return -1;
    }
    return unlinkat(at.fd, at.name, S_ISDIR(node.host.st_mode) ? AT_REMOVEDIR : 0);
}
DARWIN_SHIM(remove)

int shim_mkdirat(int dirfd, const char *path, mode_t mode) {
    DARWIN_NODE(node);
    darwin_at at;
    mode_t guest_mode = S_IFDIR | (mode & ALLPERMS);
    if (!darwin_node_lookup_create(dirfd, path, guest_mode, &node, &at)) {
        return -1;
    }
    if (mkdirat(at.fd, at.name, darwin_meta_host_mode(guest_mode)) != 0) {
        return -1;
    }
    darwin_node_created(&node, guest_mode);
    return 0;
}
DARWIN_SHIM(mkdirat)

int shim_mkdir(const char *path, mode_t mode) {
    return shim_mkdirat(AT_FDCWD, path, mode);
}
DARWIN_SHIM(mkdir)

int shim_mkfifoat(int dirfd, const char *path, mode_t mode) {
    DARWIN_NODE(node);
    darwin_at at;
    mode_t guest_mode = S_IFIFO | (mode & ALLPERMS);
    if (!darwin_node_lookup_create(dirfd, path, guest_mode, &node, &at)) {
        return -1;
    }
    mode_t host_mode = darwin_meta_host_mode(guest_mode);
    if (__builtin_available(iOS 16, *)) {
        if (mkfifoat(at.fd, at.name, host_mode) != 0) {
            return -1;
        }
    } else {
        char host[PATH_MAX];
        if (darwin_node_host_path(&node, host) != 0 || mkfifo(host, host_mode) != 0) {
            return -1;
        }
    }
    darwin_node_created(&node, guest_mode);
    return 0;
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

int shim_renameatx_np(int fromfd, const char *from, int tofd, const char *to, unsigned int flags) {
    DARWIN_NODE(source);
    DARWIN_NODE(target);
    darwin_at source_at;
    if (!darwin_node_resolve_pair(fromfd, from, tofd, to, false, &source, &target)) {
        return -1;
    }
    bool replaces = target.exists && (flags & RENAME_EXCL) == 0;
    if (!darwin_node_at(&source, DARWIN_ACCESS_REMOVE, &source_at) ||
        !(replaces ? darwin_node_permits(&target, DARWIN_ACCESS_REMOVE)
                   : darwin_node_permits_create(&target, source.host.st_mode))) {
        return -1;
    }
    if (source.mount->device != target.mount->device) {
        errno = EXDEV;
        return -1;
    }
    darwin_at target_at = darwin_node_location(&target);
    if (renameatx_np(source_at.fd, source_at.name, target_at.fd, target_at.name, flags) != 0) {
        return -1;
    }
    if (S_ISDIR(source.host.st_mode) || (target.exists && S_ISDIR(target.host.st_mode))) {
        darwin_cwd_invalidate(source.mounts);
    }
    return 0;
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
    darwin_at source_at;
    if (!darwin_node_resolve_pair(fromfd, from, tofd, to, (flags & AT_SYMLINK_FOLLOW) != 0, &source, &target) ||
        !darwin_node_at(&source, DARWIN_ACCESS_READ, &source_at) ||
        !darwin_node_permits_create(&target, source.host.st_mode)) {
        return -1;
    }
    if (source.mount->device != target.mount->device) {
        errno = EXDEV;
        return -1;
    }
    darwin_at target_at = darwin_node_location(&target);
    return linkat(source_at.fd, source_at.name, target_at.fd, target_at.name, 0);
}
DARWIN_SHIM(linkat)

int shim_link(const char *from, const char *to) {
    return shim_linkat(AT_FDCWD, from, AT_FDCWD, to, 0);
}
DARWIN_SHIM(link)

int shim_symlinkat(const char *target, int dirfd, const char *path) {
    DARWIN_NODE(node);
    darwin_at at;
    if (!darwin_node_lookup_create(dirfd, path, S_IFLNK, &node, &at) || symlinkat(target, at.fd, at.name) != 0) {
        return -1;
    }
    darwin_node_created(&node, S_IFLNK | ACCESSPERMS);
    return 0;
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
    darwin_at at = darwin_node_location(&node);
    return readlinkat(at.fd, at.name, buffer, size);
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
    if (__builtin_available(iOS 16, *)) {
        return freadlink(fd, buffer, size);
    }
    DARWIN_NODE(node);
    if (darwin_fd_resolve(fd, &node)) {
        return readlinkat(node.mount->fd, node.rel, buffer, size);
    }
    errno = EINVAL;
    return -1;
}
DARWIN_SHIM(freadlink)

int shim_truncate(const char *path, off_t length) {
    DARWIN_NODE(node);
    darwin_at at;
    if (!darwin_node_lookup(AT_FDCWD, path, true, DARWIN_ACCESS_WRITE, &node, &at)) {
        return -1;
    }
    int fd = openat(at.fd, at.name, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return -1;
    }
    int result = ftruncate(fd, length);
    int saved = errno;
    (close)(fd);
    errno = saved;
    return result;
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
        ssize_t length = node.exists ? readlinkat(node.mount->fd, node.rel, target, sizeof(target) - 1) : -1;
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
