#include "runner/filesystem/nodes.h"

#include "runner/sandbox/sandbox.h"
#include "shared/descriptors.h"
#include "shared/metadata.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

static bool mount_root(const darwin_node *node) {
    return strcmp(node->rel, node->mount->leaf) == 0;
}

bool darwin_node_permits(const darwin_node *node, darwin_access access) {
    if (access == DARWIN_ACCESS_READ) {
        return true;
    }
    if (!node->exists) {
        errno = ENOENT;
        return false;
    }
    if ((node->mount->options.flags & MNT_RDONLY) != 0) {
        errno = EROFS;
        return false;
    }
    const darwin_cred *cred = darwin_cred_current();
    bool check_owner = access == DARWIN_ACCESS_OWNER;
    if (access == DARWIN_ACCESS_REMOVE) {
        if (mount_root(node)) {
            errno = EBUSY;
            return false;
        }
        if (!node->has_parent) {
            errno = EPERM;
            return false;
        }
        if (!darwin_cred_permits(cred, &node->parent, W_OK | X_OK, true)) {
            errno = EACCES;
            return false;
        }
        check_owner = (node->parent.mode & S_ISVTX) != 0 && cred->uid != node->parent.uid;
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
        [DARWIN_ACCESS_REMOVE] = "file-write-unlink",
    };
    return darwin_sandbox_permits(operations[access], node, node->host.st_mode);
}

bool darwin_node_permits_create(const darwin_node *node, mode_t type) {
    if (node->exists) {
        errno = EEXIST;
        return false;
    }
    if ((node->mount->options.flags & MNT_RDONLY) != 0 || !node->has_parent) {
        errno = EROFS;
        return false;
    }
    if (!darwin_cred_permits(darwin_cred_current(), &node->parent, W_OK | X_OK, true)) {
        errno = EACCES;
        return false;
    }
    return darwin_sandbox_permits("file-write-create", node, type);
}

bool darwin_node_at(const darwin_node *node, darwin_access access, darwin_at *at) {
    if (!darwin_node_permits(node, access)) {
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

bool darwin_node_writable(const darwin_node *node, const char *operation) {
    if ((node->mount->options.flags & MNT_RDONLY) != 0) {
        errno = EROFS;
        return false;
    }
    return darwin_sandbox_permits(operation, node, node->host.st_mode);
}

bool darwin_fd_writable(int fd, const char *operation, darwin_node *node) {
    return darwin_fd_visible(fd) &&
           (!darwin_fd_resolve(fd, node) || (fstat(fd, &node->host) == 0 && darwin_node_writable(node, operation)));
}

bool darwin_node_lookup(int dirfd, const char *path, bool follow, darwin_access access, darwin_node *node,
                        darwin_at *at) {
    return darwin_node_resolve_at(dirfd, path, follow, node) && darwin_node_at(node, access, at);
}

bool darwin_node_lookup_create(int dirfd, const char *path, mode_t type, darwin_node *node, darwin_at *at) {
    if (!darwin_node_resolve_at(dirfd, path, false, node) || !darwin_node_permits_create(node, type)) {
        return false;
    }
    *at = darwin_node_location(node);
    return true;
}

bool darwin_node_lookup_host(int dirfd, const char *path, bool follow, darwin_access access, darwin_node *node,
                             char host[PATH_MAX]) {
    darwin_at at;
    return darwin_node_lookup(dirfd, path, follow, access, node, &at) && darwin_node_host_path(node, host) == 0;
}

void darwin_node_created(const darwin_node *node, mode_t mode) {
    darwin_attr attr = {.uid = darwin_cred_current()->uid, .gid = node->parent.gid, .mode = mode};
    struct stat info;
    darwin_at at = darwin_node_location(node);
    if (fstatat(at.fd, at.name, &info, AT_SYMLINK_NOFOLLOW) == 0) {
        attr.mode &= info.st_mode | S_ISUID | S_ISGID | S_ISVTX;
        darwin_meta_set(node->mount, -1, node->rel, &info, &attr);
    }
}
