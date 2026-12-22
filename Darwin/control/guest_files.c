#include "LibSwiptermDarwin.h"
#include "control/files.h"
#include "shared/container.h"
#include "shared/directory.h"
#include "shared/metadata.h"
#include "shared/namespace.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int resolve(darwin_container *container, const char *path, bool follow, bool writable, darwin_node *node) {
    if (path[0] != '/') {
        return EINVAL;
    }
    if (!darwin_namespace_resolve(container, path, follow, node)) {
        return errno;
    }
    return writable && (node->mount->options.flags & MNT_RDONLY) != 0 ? EROFS : 0;
}

// Gives the new file that `node` names to the owner of its directory.
static int node_own(darwin_node *node, mode_t mode) {
    if (fstatat(node->mount->fd, node->rel, &node->host, AT_SYMLINK_NOFOLLOW) != 0) {
        return errno;
    }
    darwin_attr attr = {.uid = node->parent.uid, .gid = node->parent.gid, .mode = mode};
    return darwin_meta_set(node->mount, -1, node->rel, &node->host, &attr) == 0 ? 0 : errno;
}

int swipterm_darwin_host_path(darwin_container *container, const char *path, bool follow, bool writable,
                              char host_out[PATH_MAX]) {
    DARWIN_NODE(node);
    int error = resolve(container, path, follow, writable, &node);
    return error != 0 ? error : darwin_node_host_path(&node, host_out) == 0 ? 0 : errno;
}

int swipterm_darwin_write_file(darwin_container *container, const char *path, const void *content, size_t size,
                               mode_t mode) {
    DARWIN_NODE(node);
    mode = S_IFREG | (mode & ALLPERMS);
    int error = resolve(container, path, true, true, &node);
    if (error == 0) {
        error = darwin_file_provide(node.mount->fd, node.rel, content, size, darwin_meta_host_mode(mode));
    }
    return error == 0 ? node_own(&node, mode) : error;
}

int swipterm_darwin_make_directory(darwin_container *container, const char *path, mode_t mode, bool ancestors) {
    char current[DARWIN_PATH_MAX];
    mode = S_IFDIR | (mode & ALLPERMS);
    for (const char *end = ancestors ? path : path + strlen(path);;) {
        if (ancestors) {
            end += strspn(end, "/");
            end += strcspn(end, "/");
        }
        if (snprintf(current, sizeof(current), "%.*s", (int)(end - path), path) >= (int)sizeof(current)) {
            return ENAMETOOLONG;
        }
        DARWIN_NODE(node);
        int error = resolve(container, current, true, false, &node);
        if (error != 0) {
            return error;
        }
        bool last = end[strspn(end, "/")] == '\0';
        if (node.exists) {
            if (!S_ISDIR(node.host.st_mode)) {
                return last ? EEXIST : ENOTDIR;
            }
            if (!ancestors) {
                return EEXIST;
            }
        } else {
            if ((node.mount->options.flags & MNT_RDONLY) != 0) {
                return EROFS;
            }
            if (mkdirat(node.mount->fd, node.rel, darwin_meta_host_mode(mode)) != 0) {
                return errno;
            }
            error = node_own(&node, mode);
            if (error != 0) {
                return error;
            }
        }
        if (last) {
            return 0;
        }
    }
}

int swipterm_darwin_find_user(darwin_container *container, const char *name, char home_out[PATH_MAX],
                              char shell_out[PATH_MAX]) {
    const user_entry *user = darwin_user_by_name(darwin_directory_lock(container), name);
    if (user != nullptr) {
        strlcpy(home_out, user->home ?: "", PATH_MAX);
        strlcpy(shell_out, user->shell ?: "", PATH_MAX);
    }
    darwin_directory_unlock(container);
    return user != nullptr ? 0 : ENOENT;
}
