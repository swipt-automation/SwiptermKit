#include "runner/filesystem/resolve.h"

#include "runner/filesystem/root.h"
#include "runner/filesystem/vfd.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/copy.h"
#include "shared/descriptors.h"
#include "shared/fs_protocol.h"
#include "shared/gate.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>

static bool resolve_at(int dirfd, const char *given, darwin_lookup lookup, darwin_node *node) {
    char path[DARWIN_PATH_MAX];
    if (!copyin_string(given, path, sizeof(path))) {
        return false;
    }
    if (path[0] != '/' && dirfd != AT_FDCWD && !darwin_fd_visible(dirfd)) {
        return false;
    }
    const darwin_cred *cred = darwin_cred_current();
    if (path[0] != '/') {
        return darwin_node_resolve(&darwin_runtime, cred, darwin_root(), dirfd, path, lookup, node);
    }
    int result =
        HOST_CALL(darwin_node_resolve(&darwin_runtime, cred, darwin_root(), dirfd, path, lookup, node) ? 0 : -1);
    if (result == 0 && node->exists) {
        return true;
    }

    // Host frameworks can return the backing paths of mounted files in bundle URLs.
    char guest[DARWIN_PATH_MAX];
    if ((result != 0 && result != -ENOENT) ||
        !HOST_CALL((int)darwin_guest_path_from_host(&darwin_runtime, path, guest))) {
        if (result < 0) {
            errno = -result;
        }
        return result == 0;
    }
    if (result == 0 && lookup == LOOKUP_EXCLUSIVE && HOST_CALL((int)darwin_node_occupied(node))) {
        return true;
    }
    return darwin_node_resolve(&darwin_runtime, cred, "", AT_FDCWD, guest, lookup, node);
}

bool darwin_node_resolve_at(int dirfd, const char *path, bool follow, darwin_node *node) {
    return resolve_at(dirfd, path, follow ? LOOKUP_FOLLOW : LOOKUP_NOFOLLOW, node);
}
DARWIN_ENTRY(darwin_node_resolve_at)

bool darwin_node_resolve_at_flags(int dirfd, const char *path, int flags, darwin_node *node) {
    if ((flags & AT_SYMLINK_NOFOLLOW_ANY) != 0) {
        return resolve_at(dirfd, path, LOOKUP_NOFOLLOW_ANCESTORS, node);
    }
    return darwin_node_resolve_at(dirfd, path, (flags & AT_SYMLINK_NOFOLLOW) == 0, node);
}

bool darwin_node_resolve_open_at(int dirfd, const char *path, int flags, darwin_node *node) {
    darwin_lookup lookup = (flags & (O_NOFOLLOW | O_SYMLINK)) != 0 ? LOOKUP_NOFOLLOW : LOOKUP_FOLLOW;
    if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
        lookup = LOOKUP_EXCLUSIVE;
    }
    if ((flags & O_NOFOLLOW_ANY) != 0) {
        if ((flags & O_NOFOLLOW) != 0) {
            errno = EINVAL;
            return false;
        }
        lookup = lookup == LOOKUP_FOLLOW ? LOOKUP_NOFOLLOW_ANY : LOOKUP_NOFOLLOW_ANCESTORS;
    }
    return resolve_at(dirfd, path, lookup, node);
}

static const char *leaf_name(const char *path) {
    const char *slash = strrchr(path, '/');
    const char *name = slash == nullptr ? path : slash + 1;
    return *name == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ? nullptr : name;
}

bool darwin_node_resolve_pair(int fromfd, const char *old_path, int tofd, const char *new_path, bool follow,
                              darwin_node *source, darwin_node *target) {
    char from[DARWIN_PATH_MAX], to[DARWIN_PATH_MAX];
    if (!copyin_string(old_path, from, sizeof(from)) || !darwin_node_resolve_at(fromfd, from, follow, source) ||
        !copyin_string(new_path, to, sizeof(to))) {
        return false;
    }
    const char *old_name = leaf_name(from);
    const char *new_name = leaf_name(to);
    if (follow || old_name == nullptr || new_name == nullptr || old_name - from != new_name - to ||
        memcmp(from, to, (size_t)(old_name - from)) != 0 ||
        (from[0] == '/' ? strcmp(from, source->guest) != 0 : fromfd != tofd) || !source->has_parent ||
        !source->mount->directory || source->guest[source->mount->guest_length] == '\0') {
        return darwin_node_resolve_at(tofd, to, false, target);
    }
    return darwin_node_sibling(source, new_name, target);
}

bool darwin_endpoint_find(const darwin_mounts *mounts, const char *host, darwin_vfd_file *file) {
    dev_t device;
    apfs_ino_t ino;
    if (!fs_endpoint_parse(host, &device, &ino)) {
        return false;
    }
    for (size_t index = 0; index < mounts->count; ++index) {
        const darwin_mount *mount = mounts->entries[index];
        if (mount->options.image != nullptr && mount->options.image_device == device) {
            *file = (darwin_vfd_file){.client = mount->options.image, .ino = ino};
            return true;
        }
    }
    return false;
}

bool darwin_fd_resolve(int fd, darwin_node *node, bool need_path) {
    if (node->mounts == nullptr) {
        node->mounts = darwin_mounts_acquire(&darwin_runtime);
    }
    if (darwin_vfd_is_virtual(fd)) {
        return shim_result(darwin_vfd_locate(node->mounts, fd, need_path, node)) == 0;
    }
    if (darwin_node_locate(fd, node)) {
        return true;
    }
    char host[PATH_MAX];
    darwin_vfd_file file;
    return node->mounts->locate != nullptr && fcntl(fd, F_GETPATH, host) == 0 &&
           darwin_endpoint_find(node->mounts, host, &file) &&
           shim_result(darwin_vfd_locate_file(node->mounts, &file, need_path, node)) == 0;
}

bool darwin_fd_find(int fd, darwin_node *node, bool need_path) {
    if (!darwin_fd_visible(fd)) {
        return false;
    }
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_fd_resolve(fd, node, need_path);
    }
    if (!need_path) {
        return true;
    }
    if (fstat(fd, &node->host) != 0) {
        return false;
    }
    node->exists = HOST_CALL((int)darwin_fd_resolve(fd, node, true));
    return true;
}
DARWIN_ENTRY(darwin_fd_find)

bool darwin_node_occupied(const darwin_node *node) {
    DARWIN_NODE(current);
    return HOST_CALL((int)darwin_node_sibling(node, darwin_node_name(node), &current)) && current.exists;
}

dev_t darwin_mount_device(const char *path, int flags) {
    DARWIN_NODE(node);
    if (!resolve_at(AT_FDCWD, path, (flags & MNT_NOFOLLOW) ? LOOKUP_NOFOLLOW_ANY : LOOKUP_FOLLOW, &node)) {
        return -1;
    }
    if (!node.exists) {
        errno = ENOENT;
        return -1;
    }
    if (strcmp(node.guest, node.mount->volume->guest) != 0) {
        errno = EINVAL;
        return -1;
    }
    return node.mount->device;
}
