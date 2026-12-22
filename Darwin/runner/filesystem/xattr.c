#include "runner/filesystem/filesystem.h"

#include "runner/shim.h"
#include "shared/descriptors.h"
#include "shared/metadata.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/acl.h>
#include <sys/xattr.h>
#include <unistd.h>

static bool xattr_visible(const char *name, bool changing) {
    if (name != nullptr && darwin_meta_hidden(name)) {
        errno = changing ? EPERM : ENOATTR;
        return false;
    }
    return true;
}

static bool xattr_node(const char *path, int options, bool changing, darwin_node *node, char host[PATH_MAX]) {
    darwin_access access = changing ? DARWIN_ACCESS_WRITE : DARWIN_ACCESS_READ;
    if (!darwin_node_lookup_host(AT_FDCWD, path, (options & XATTR_NOFOLLOW) == 0, access, node, host)) {
        return false;
    }
    return changing || !node->exists || darwin_node_access(node, R_OK, true) == 0;
}

ssize_t darwin_xattr_list(const char *path, int fd, char *names, size_t size, int options) {
    ssize_t length = path ? listxattr(path, nullptr, 0, options) : flistxattr(fd, nullptr, 0, options);
    if (length <= 0) {
        return length;
    }
    char *all = malloc((size_t)length);
    if (all == nullptr) {
        return -1;
    }
    length = path ? listxattr(path, all, (size_t)length, options) : flistxattr(fd, all, (size_t)length, options);
    ssize_t kept = length < 0 ? -1 : 0;
    for (ssize_t offset = 0; offset < length;) {
        size_t entry = strlen(all + offset) + 1;
        if (!darwin_meta_hidden(all + offset)) {
            memmove(all + kept, all + offset, entry);
            kept += (ssize_t)entry;
        }
        offset += (ssize_t)entry;
    }
    if (names != nullptr && kept > 0) {
        if ((size_t)kept > size) {
            errno = ERANGE;
            kept = -1;
        } else {
            memcpy(names, all, (size_t)kept);
        }
    }
    int saved = errno;
    free(all);
    errno = saved;
    return kept;
}

ssize_t shim_getxattr(const char *path, const char *name, void *value, size_t size, uint32_t position, int options) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!xattr_visible(name, false) || !xattr_node(path, options, false, &node, host)) {
        return -1;
    }
    return getxattr(host, name, value, size, position, options | XATTR_NOFOLLOW);
}
DARWIN_SHIM(getxattr)

ssize_t shim_fgetxattr(int fd, const char *name, void *value, size_t size, uint32_t position, int options) {
    if (!xattr_visible(name, false)) {
        return -1;
    }
    return darwin_fd_visible(fd) ? fgetxattr(fd, name, value, size, position, options) : -1;
}
DARWIN_SHIM(fgetxattr)

int shim_setxattr(const char *path, const char *name, const void *value, size_t size, uint32_t position, int options) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!xattr_visible(name, true) || !xattr_node(path, options, true, &node, host)) {
        return -1;
    }
    return setxattr(host, name, value, size, position, options | XATTR_NOFOLLOW);
}
DARWIN_SHIM(setxattr)

int shim_fsetxattr(int fd, const char *name, const void *value, size_t size, uint32_t position, int options) {
    if (!xattr_visible(name, true)) {
        return -1;
    }
    DARWIN_NODE(node);
    return darwin_fd_writable(fd, "file-write-xattr", &node) ? fsetxattr(fd, name, value, size, position, options) : -1;
}
DARWIN_SHIM(fsetxattr)

ssize_t shim_listxattr(const char *path, char *names, size_t size, int options) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!xattr_node(path, options, false, &node, host)) {
        return -1;
    }
    return darwin_xattr_list(host, -1, names, size, options | XATTR_NOFOLLOW);
}
DARWIN_SHIM(listxattr)

ssize_t shim_flistxattr(int fd, char *names, size_t size, int options) {
    return darwin_fd_visible(fd) ? darwin_xattr_list(nullptr, fd, names, size, options) : -1;
}
DARWIN_SHIM(flistxattr)

int shim_removexattr(const char *path, const char *name, int options) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!xattr_visible(name, true) || !xattr_node(path, options, true, &node, host)) {
        return -1;
    }
    return removexattr(host, name, options | XATTR_NOFOLLOW);
}
DARWIN_SHIM(removexattr)

int shim_fremovexattr(int fd, const char *name, int options) {
    if (!xattr_visible(name, true)) {
        return -1;
    }
    DARWIN_NODE(node);
    return darwin_fd_writable(fd, "file-write-xattr", &node) ? fremovexattr(fd, name, options) : -1;
}
DARWIN_SHIM(fremovexattr)

// MARK: - Access control lists

acl_t shim_acl_get_file(const char *path, acl_type_t type) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    return darwin_node_lookup_host(AT_FDCWD, path, true, DARWIN_ACCESS_READ, &node, host) ? acl_get_link_np(host, type)
                                                                                          : nullptr;
}
DARWIN_SHIM(acl_get_file)

acl_t shim_acl_get_link_np(const char *path, acl_type_t type) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    return darwin_node_lookup_host(AT_FDCWD, path, false, DARWIN_ACCESS_READ, &node, host) ? acl_get_link_np(host, type)
                                                                                           : nullptr;
}
DARWIN_SHIM(acl_get_link_np)

int shim_acl_set_fd_np(int fd, acl_t acl, acl_type_t type) {
    DARWIN_NODE(node);
    return darwin_fd_writable(fd, "file-write-xattr", &node) ? acl_set_fd_np(fd, acl, type) : -1;
}
DARWIN_SHIM(acl_set_fd_np)

int shim_acl_set_fd(int fd, acl_t acl) {
    return shim_acl_set_fd_np(fd, acl, ACL_TYPE_EXTENDED);
}
DARWIN_SHIM(acl_set_fd)

int shim_acl_set_file(const char *path, acl_type_t type, acl_t acl) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    return darwin_node_lookup_host(AT_FDCWD, path, true, DARWIN_ACCESS_OWNER, &node, host)
               ? acl_set_link_np(host, type, acl)
               : -1;
}
DARWIN_SHIM(acl_set_file)

int shim_acl_set_link_np(const char *path, acl_type_t type, acl_t acl) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    return darwin_node_lookup_host(AT_FDCWD, path, false, DARWIN_ACCESS_OWNER, &node, host)
               ? acl_set_link_np(host, type, acl)
               : -1;
}
DARWIN_SHIM(acl_set_link_np)

int shim_acl_delete_def_file(const char *path) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    return darwin_node_lookup_host(AT_FDCWD, path, true, DARWIN_ACCESS_OWNER, &node, host) ? acl_delete_def_file(host)
                                                                                           : -1;
}
DARWIN_SHIM(acl_delete_def_file)
