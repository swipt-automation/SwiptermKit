#include "runner/filesystem/nodes.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/sandbox/sandbox.h"
#include "shared/descriptors.h"
#include "shared/gate.h"
#include "shared/volume.h"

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
DARWIN_ENTRY(darwin_node_permits)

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
    if (!darwin_sandbox_permits("file-write-create", node, type)) {
        if (darwin_node_occupied(node)) {
            errno = EEXIST;
        }
        return false;
    }
    return true;
}
DARWIN_ENTRY(darwin_node_permits_create)

int darwin_node_stat(const darwin_node *node, struct stat *info) {
    if (!node->exists) {
        errno = ENOENT;
        return -1;
    }
    return darwin_node_ops(node)->stat(node, -1, info);
}
DARWIN_ENTRY(darwin_node_stat)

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
    struct stat info;
    if (darwin_node_ops(node)->stat(node, -1, &info) != 0) {
        return -1;
    }
    darwin_attr attr = darwin_attr_from(&info);
    if (!darwin_cred_permits(darwin_cred_current(), &attr, mode, effective)) {
        errno = EACCES;
        return -1;
    }
    return 0;
}
DARWIN_ENTRY(darwin_node_access)

bool darwin_node_writable(const darwin_node *node, const char *operation) {
    if ((node->mount->options.flags & MNT_RDONLY) != 0) {
        errno = EROFS;
        return false;
    }
    return darwin_sandbox_permits(operation, node, node->host.st_mode);
}

bool darwin_fd_writable(int fd, const char *operation, darwin_node *node) {
    // Only the sandbox asks where the file is, but the one of the host also decides whether it is in the container.
    bool need_path = !darwin_vfd_is_virtual(fd) || darwin_sandbox_profile() != nullptr;
    return darwin_fd_find(fd, node, need_path) && (node->mount == nullptr || darwin_node_writable(node, operation));
}
DARWIN_ENTRY(darwin_fd_writable)

bool darwin_node_lookup(int dirfd, const char *path, bool follow, darwin_access access, darwin_node *node) {
    return darwin_node_resolve_at(dirfd, path, follow, node) && darwin_node_permits(node, access);
}
DARWIN_ENTRY(darwin_node_lookup)

bool darwin_node_lookup_create(int dirfd, const char *path, mode_t type, darwin_node *node) {
    return darwin_node_resolve_open_at(dirfd, path, O_CREAT | O_EXCL, node) && darwin_node_permits_create(node, type);
}

darwin_attr darwin_node_new_attr(const darwin_node *node, mode_t mode) {
    return (darwin_attr){
        .uid = darwin_cred_current()->uid,
        .gid = node->parent.gid,
        .mode = (mode & S_IFMT) | (mode & ALLPERMS & ~darwin_current_umask()),
    };
}
DARWIN_ENTRY(darwin_node_new_attr)
