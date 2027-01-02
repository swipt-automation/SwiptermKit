#include "shared/namespace.h"

#include "shared/allocation.h"
#include "shared/container.h"
#include "shared/descriptors.h"
#include "shared/files.h"
#include "shared/gate.h"
#include "shared/host_call.h"
#include "shared/lock.h"
#include "shared/metadata.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

enum { MAX_SYMLINKS = 32 };

static bool terminal_slave(const char *path) {
    static const char prefix[] = "/dev/ttys";
    const size_t length = sizeof(prefix) - 1;
    return strncmp(path, prefix, length) == 0 && path[length] != '\0' &&
           path[length + strspn(path + length, "0123456789")] == '\0';
}

darwin_mount *darwin_mount_covering(const darwin_mounts *mounts, const char *guest) {
    darwin_mount *best = nullptr;
    for (size_t index = 0; index < mounts->count; ++index) {
        darwin_mount *mount = mounts->entries[index];
        if ((best == nullptr || mount->guest_length > best->guest_length) &&
            path_within(guest, mount->guest, mount->guest_length)) {
            best = mount;
        }
    }
    return best;
}

static const char *mount_relative(const darwin_mount *mount, const char *guest) {
    const char *suffix = guest + mount->guest_length;
    if (*suffix == '\0' || (*suffix == '/' && suffix[1] == '\0')) {
        return mount->leaf;
    }
    // A terminal such as /dev/ttys000 belongs to the mount of /dev/tty and is at the same path on the host.
    return *suffix == '/' ? suffix + 1 : mount->directory ? strrchr(guest, '/') + 1 : guest;
}

void darwin_node_place(darwin_node *node, darwin_mount *mount) {
    node->mount = mount;
    strcpy(node->rel, mount_relative(mount, node->guest));
}

static void walk_leave(darwin_walk *walk) {
    if (walk->directory != nullptr) {
        atomic_fetch_sub_explicit(&walk->directory->readers, 1, memory_order_release);
        walk->directory = nullptr;
    }
    walk->has_base_fd = false;
}

static int descriptor_number(const char *name) {
    if (*name < '0' || *name > '9') {
        return -1;
    }
    char *end;
    long fd = strtol(name, &end, 10);
    return *end == '\0' && fd <= INT_MAX ? (int)fd : -1;
}

static bool classify(darwin_node *node, darwin_mount *parent, size_t guest_length, darwin_walk *walk) {
    const darwin_mounts *mounts = node->mounts;
    const char *guest = node->guest;
    node->exists = false;
    node->has_base_fd = false;
    walk->link = false;
    walk->target[0] = '\0';
    darwin_mount *mount = parent;
    if (guest[0] == '/' && guest[1] == 'd' && terminal_slave(guest)) {
        mount = darwin_mount_covering(mounts, "/dev/tty");
    } else if (mount == nullptr) {
        mount = darwin_mount_covering(mounts, guest);
    } else if ((mounts->path_lengths & (UINT64_C(1) << (guest_length % 64))) != 0) {
        for (size_t i = 0; i < mounts->count; ++i) {
            darwin_mount *candidate = mounts->entries[i];
            if (candidate->guest_length == guest_length && memcmp(guest, candidate->guest, guest_length) == 0) {
                mount = candidate;
                break;
            }
        }
    }
    walk->from_parent = mount == parent;
    if (!walk->from_parent) {
        walk_leave(walk);
    }
    darwin_node_place(node, mount);
    if (mount->options.fd_directory == DARWIN_FD_DIR_PROCESS && guest[mount->guest_length] != '\0') {
        int fd = descriptor_number(node->rel);
        if (fd < 0) {
            errno = ENOENT;
            return false;
        }
        if (darwin_fd_visible(fd)) {
            darwin_node file = {};
            int located = mounts->locate == nullptr ? 0 : mounts->locate(mounts, fd, &file);
            if (located < 0) {
                errno = -located;
                return false;
            }
            if (located > 0) {
                node->host = file.host;
            }
            node->exists = located > 0 || (located == 0 && fstat(fd, &node->host) == 0);
        }
#ifdef DARWIN_WORKER
        if (node->exists) {
            terminal_stat(fd, &node->host);
        }
#endif
        return node->exists;
    }
#ifdef DARWIN_WORKER
    if (terminal_stat_path(guest, &node->host)) {
        walk_leave(walk);
        node->exists = true;
        return true;
    }
#endif
    return mount->ops->find(node, walk) == 0;
}

// The mount that shows the part of the volume which `host` is in, or nullptr when only the volume itself does.
static const darwin_mount *firmlink(const darwin_mounts *mounts, const darwin_mount *volume, const char *host) {
    const darwin_mount *best = nullptr;
    for (size_t index = 0; index < mounts->count; ++index) {
        const darwin_mount *mount = mounts->entries[index];
        if (mount != volume && mount->volume == volume && mount->ops == volume->ops &&
            (best == nullptr || mount->host_length > best->host_length) &&
            path_within(host, mount->host, mount->host_length)) {
            best = mount;
        }
    }
    return best;
}

static bool guest_path_in_volume(const darwin_mounts *mounts, const darwin_mount *volume, const char *path,
                                 char guest[DARWIN_PATH_MAX]) {
    char host[PATH_MAX];
    strlcpy(host, volume->host, sizeof(host));
    if (strlcat(host, path, sizeof(host)) >= sizeof(host)) {
        return false;
    }
    const darwin_mount *mount = firmlink(mounts, volume, host) ?: volume;
    strlcpy(guest, mount->guest, DARWIN_PATH_MAX);
    return strlcat(guest, host + mount->host_length, DARWIN_PATH_MAX) < DARWIN_PATH_MAX;
}

static bool cross_firmlink(darwin_node *node) {
    const darwin_mount *volume = node->mount;
    if (strcmp(volume->guest, DARWIN_DATA_VOLUME) != 0) {
        return false;
    }
    char guest[DARWIN_PATH_MAX];
    if (!guest_path_in_volume(node->mounts, volume, node->guest + volume->guest_length, guest) ||
        strcmp(guest, node->guest) == 0) {
        return false;
    }
    strcpy(node->guest, guest);
    return true;
}

darwin_mount *darwin_mount_of_image(const darwin_mounts *mounts, const void *image) {
    darwin_mount *part = nullptr;
    for (size_t index = 0; index < mounts->count; ++index) {
        darwin_mount *mount = mounts->entries[index];
        if (mount->options.image == image) {
            if (mount->host_length == 0) {
                return mount;
            }
            part = part ?: mount;
        }
    }
    return part;
}

static bool append_component(char *guest, size_t *used_io, const char *component, size_t length) {
    size_t used = *used_io;
    if (used + 1 + length >= DARWIN_PATH_MAX) {
        errno = ENAMETOOLONG;
        return false;
    }
    guest[used] = '/';
    memcpy(guest + used + 1, component, length);
    guest[used + 1 + length] = '\0';
    *used_io = used + 1 + length;
    return true;
}

static void pop_component(char *guest, size_t *used_io) {
    size_t pos = *used_io;
    while (pos > 0 && guest[pos - 1] != '/') {
        --pos;
    }
    if (pos > 0) {
        guest[pos - 1] = '\0';
        *used_io = pos - 1;
    }
}

void darwin_node_attr(const darwin_node *node, darwin_attr *attr) {
    bool base = node->has_base_fd && node->rel[node->base_offset] == '\0';
    darwin_meta_get(node->mount, base ? node->base_fd : -1, node->rel, &node->host, attr);
}

static bool enter_directory(const darwin_cred *cred, const darwin_node *node, const darwin_walk *walk,
                            darwin_attr *attr) {
    (void)walk;
    if (node->exists && S_ISDIR(node->host.st_mode)) {
        darwin_node_attr(node, attr);
    } else {
        errno = node->exists ? ENOTDIR : ENOENT;
        return false;
    }
    if (cred != nullptr && !darwin_cred_permits(cred, attr, X_OK, true)) {
        errno = EACCES;
        return false;
    }
    return true;
}

bool darwin_node_locate(int fd, darwin_node *node) {
    char host[PATH_MAX];
    if (HOST_CALL(fcntl(fd, F_GETPATH, host)) != 0) {
        return false;
    }
    node->mount = darwin_mount_of_host(node->mounts, host, node->guest);
    if (node->mount == nullptr) {
        return false;
    }
    strcpy(node->rel, mount_relative(node->mount, node->guest));
    return true;
}

void darwin_cwd_invalidate(darwin_mounts *mounts) {
    if (mounts == nullptr) {
        return;
    }
    while (!darwin_flag_trylock(&mounts->cwd.busy)) {
        darwin_yield();
    }
    mounts->cwd.valid = false;
    darwin_flag_unlock(&mounts->cwd.busy);
}

// Places a directory that has no path any more, which ".." still leads out of.
static bool place_removed(int dirfd, darwin_node *node) {
    int fd = openat(dirfd, "..", O_SEARCH | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    bool located = darwin_node_locate(fd, node);
    (close)(fd);
    size_t length = strlen(node->guest);
    if (!located || snprintf(node->guest + length, sizeof(node->guest) - length, "/%llu", node->host.st_ino) >=
                        (int)(sizeof(node->guest) - length)) {
        errno = ENOENT;
        return false;
    }
    darwin_node_place(node, node->mount);
    return true;
}

static bool resolve_cwd(darwin_mounts *mounts, darwin_node *node) {
    if (fstatat(AT_FDCWD, ".", &node->host, 0) != 0) {
        return false;
    }
    if (node->host.st_nlink != 0 && darwin_flag_trylock(&mounts->cwd.busy)) {
        bool hit = mounts->cwd.valid && mounts->cwd.device == node->host.st_dev &&
                   mounts->cwd.inode == node->host.st_ino && mounts->cwd.file_gen == node->host.st_gen &&
                   mounts->cwd.birth.tv_sec == node->host.st_birthtimespec.tv_sec &&
                   mounts->cwd.birth.tv_nsec == node->host.st_birthtimespec.tv_nsec;
        if (hit) {
            node->mount = mounts->cwd.mount;
            strcpy(node->guest, mounts->cwd.guest);
            strcpy(node->rel, mounts->cwd.rel);
            darwin_flag_unlock(&mounts->cwd.busy);
            return true;
        }
        darwin_flag_unlock(&mounts->cwd.busy);
    }
    char host[PATH_MAX];
    if (darwin_host_directory(host) != 0) {
        return errno == ENOENT && place_removed(AT_FDCWD, node);
    }
    node->mount = darwin_mount_of_host(mounts, host, node->guest);
    if (node->mount == nullptr) {
        errno = ENOENT;
        return false;
    }
    if (strcmp(node->guest, "/") == 0) {
        node->guest[0] = '\0';
    }
    strcpy(node->rel, mount_relative(node->mount, node->guest));
    struct stat verify;
    if (fstatat(AT_FDCWD, ".", &verify, 0) == 0 && verify.st_nlink != 0 &&
        darwin_same_directory(&verify, &node->host) && darwin_flag_trylock(&mounts->cwd.busy)) {
        mounts->cwd.valid = true;
        mounts->cwd.device = verify.st_dev;
        mounts->cwd.inode = verify.st_ino;
        mounts->cwd.file_gen = verify.st_gen;
        mounts->cwd.birth = verify.st_birthtimespec;
        mounts->cwd.mount = node->mount;
        strcpy(mounts->cwd.guest, node->guest);
        strcpy(mounts->cwd.rel, node->rel);
        darwin_flag_unlock(&mounts->cwd.busy);
    }
    return true;
}

// Finds the directory that a relative path starts from.
static bool resolve_base(int dirfd, darwin_node *node, darwin_walk *walk) {
    int located = node->mounts->locate == nullptr ? 0 : node->mounts->locate(node->mounts, dirfd, node);
    if (located != 0) {
        if (located < 0 || !S_ISDIR(node->host.st_mode)) {
            errno = located < 0 ? -located : ENOTDIR;
            return false;
        }
        return true;
    }
    if (dirfd == AT_FDCWD) {
        if (!resolve_cwd(node->mounts, node)) {
            return false;
        }
    } else {
        if (fstat(dirfd, &node->host) != 0) {
            return false;
        }
        if (!S_ISDIR(node->host.st_mode)) {
            errno = ENOTDIR;
            return false;
        }
        if (!darwin_node_locate(dirfd, node) && !place_removed(dirfd, node)) {
            errno = ENOENT;
            return false;
        }
        if (strcmp(node->guest, "/") == 0) {
            node->guest[0] = '\0';
        }
    }
    node->exists = true;
    walk->base_fd = dirfd;
    walk->base_offset = strcmp(node->rel, node->mount->leaf) == 0 ? 0 : strlen(node->rel) + 1;
    walk->has_base_fd = true;
    node->base_fd = dirfd;
    node->base_offset = strlen(node->rel);
    node->has_base_fd = true;
    return true;
}

static bool resolve_with(const darwin_cred *cred, const char *root, int dirfd, const char *path, darwin_lookup mode,
                         darwin_node *node, darwin_walk *walk) {
    char pending[DARWIN_PATH_MAX];
    const char *cursor = path;
    node->has_parent = false;
    node->has_base_fd = false;
    size_t guest_length = strlen(root);
    memcpy(node->guest, root, guest_length + 1);
    if (path[0] != '/') {
        if (!resolve_base(dirfd, node, walk)) {
            return false;
        }
        guest_length = strlen(node->guest);
    } else if (!classify(node, nullptr, guest_length, walk)) {
        return false;
    }
    int links = 0;
    while (*cursor != '\0') {
        while (*cursor == '/') {
            cursor++;
        }
        if (*cursor == '\0') {
            break;
        }
        const char *end = strchr(cursor, '/');
        size_t component_length = end == nullptr ? strlen(cursor) : (size_t)(end - cursor);
        const char *rest = cursor + component_length;
        walk->last = rest[strspn(rest, "/")] == '\0';
        walk->creating = false;
        bool trailing_slash = walk->last && *rest == '/';
        darwin_attr parent;
        if (!enter_directory(cred, node, walk, &parent)) {
            return false;
        }
        const char *component = cursor;
        cursor = rest;
        if (component_length == 1 && component[0] == '.') {
            continue;
        }
        if (component_length == 2 && component[0] == '.' && component[1] == '.') {
            if (strcmp(node->guest, root) != 0) {
                pop_component(node->guest, &guest_length);
            }
            node->has_parent = false;
            if (!classify(node, nullptr, guest_length, walk)) {
                return false;
            }
            continue;
        }

        struct {
            darwin_mount *mount;
            bool exists;
            struct stat host;
            apfs_ino_t ino;
            apfs_ino_t parent_ino;
        } directory = {
            .mount = node->mount,
            .exists = node->exists,
            .host = node->host,
            .ino = node->ino,
            .parent_ino = node->parent_ino,
        };

        if (!append_component(node->guest, &guest_length, component, component_length)) {
            return false;
        }
        if (cross_firmlink(node)) {
            guest_length = strlen(node->guest);
            directory.mount = nullptr;
        }
        walk->creating = walk->last && !trailing_slash && mode == LOOKUP_EXCLUSIVE &&
                         (cred == nullptr || darwin_cred_permits(cred, &parent, W_OK | X_OK, true));
        if (!classify(node, directory.mount, guest_length, walk)) {
            return false;
        }
        node->has_parent = true;
        node->parent = parent;
        if (walk->link &&
            (mode == LOOKUP_NOFOLLOW_ANY || (mode == LOOKUP_NOFOLLOW_ANCESTORS && (!walk->last || trailing_slash)))) {
            errno = ELOOP;
            return false;
        }
        if (!walk->link || (walk->last && mode != LOOKUP_FOLLOW && !trailing_slash)) {
            if (trailing_slash && node->exists && !S_ISDIR(node->host.st_mode)) {
                errno = ENOTDIR;
                return false;
            }
            continue;
        }
        if (++links > MAX_SYMLINKS) {
            errno = ELOOP;
            return false;
        }
        size_t target_length = strlen(walk->target);
        if (target_length == 0) {
            ssize_t length = darwin_node_ops(node)->readlink(node, -1, walk->target, sizeof(walk->target) - 1);
            if (length <= 0) {
                errno = length == 0 ? ENOENT : errno;
                return false;
            }
            target_length = (size_t)length;
            walk->target[target_length] = '\0';
        }
        size_t rest_length = strlen(cursor);
        if (target_length + rest_length >= sizeof(pending)) {
            errno = ENAMETOOLONG;
            return false;
        }
        memmove(pending + target_length, cursor, rest_length + 1);
        memcpy(pending, walk->target, target_length);
        cursor = pending;
        node->has_parent = false;
        walk->last = false;
        if (*pending != '/' && node->mount == directory.mount) {
            pop_component(node->guest, &guest_length);
            darwin_node_place(node, directory.mount);
            node->has_base_fd = false;
            node->exists = directory.exists;
            node->host = directory.host;
            node->ino = directory.ino;
            node->parent_ino = directory.parent_ino;
            continue;
        }
        if (*pending == '/') {
            guest_length = strlen(root);
            memcpy(node->guest, root, guest_length + 1);
        } else {
            pop_component(node->guest, &guest_length);
        }
        if (!classify(node, nullptr, guest_length, walk)) {
            return false;
        }
    }
    walk->last = true;
    walk->creating = false;
    return true;
}

void darwin_node_release(darwin_node *node) {
    if (node->directory != nullptr) {
        atomic_fetch_sub_explicit(&node->directory->readers, 1, memory_order_release);
        node->directory = nullptr;
    }
    node->has_base_fd = false;
    darwin_mounts_release(node->mounts);
    node->mounts = nullptr;
}
DARWIN_ENTRY(darwin_node_release)

// Takes over `mounts`.
static bool resolve(darwin_mounts *mounts, const darwin_cred *cred, const char *root, int dirfd, const char *path,
                    darwin_lookup mode, darwin_node *node) {
    darwin_node_release(node);
    node->mounts = mounts;
    size_t length = strnlen(path, DARWIN_PATH_MAX);
    if (length == 0 || length == DARWIN_PATH_MAX) {
        errno = length == 0 ? ENOENT : ENAMETOOLONG;
        return false;
    }
    darwin_walk walk;
    walk.directory = nullptr;
    walk.has_base_fd = false;
    walk.last = false;
    walk.creating = false;
    bool resolved =
        resolve_with(cred, root, dirfd, path,
                     mode == LOOKUP_EXCLUSIVE && path[length - 1] == '/' ? LOOKUP_NOFOLLOW : mode, node, &walk);
    walk_leave(&walk);
    return resolved;
}

bool darwin_node_resolve(darwin_container *container, const darwin_cred *cred, const char *root, int dirfd,
                         const char *path, darwin_lookup mode, darwin_node *node) {
    return resolve(darwin_mounts_acquire(container), cred, root, dirfd, path, mode, node);
}
DARWIN_ENTRY(darwin_node_resolve)

bool darwin_mounts_resolve(darwin_mounts *mounts, const char *path, bool follow, darwin_node *node) {
    atomic_fetch_add_explicit(&mounts->refs, 1, memory_order_relaxed);
    return resolve(mounts, nullptr, "", AT_FDCWD, path, follow ? LOOKUP_FOLLOW : LOOKUP_NOFOLLOW, node);
}

bool darwin_namespace_resolve(darwin_container *container, const char *path, bool follow, darwin_node *node) {
    return darwin_node_resolve(container, nullptr, "", AT_FDCWD, path, follow ? LOOKUP_FOLLOW : LOOKUP_NOFOLLOW, node);
}
DARWIN_ENTRY(darwin_namespace_resolve)

static bool neighbor(const darwin_node *source, const char *name, darwin_node *target, size_t guest_length,
                     darwin_walk *walk) {
    darwin_mount *mount = source->mount;
    if (!append_component(target->guest, &guest_length, name, strlen(name))) {
        return false;
    }
    target->mounts = source->mounts;
    atomic_fetch_add_explicit(&target->mounts->refs, 1, memory_order_relaxed);
    target->has_parent = true;
    target->mount = mount;
    if (cross_firmlink(target)) {
        guest_length = strlen(target->guest);
        mount = nullptr;
    }
    bool found = classify(target, mount, guest_length, walk);
    walk_leave(walk);
    return found;
}

bool darwin_node_sibling(const darwin_node *source, const char *name, darwin_node *target) {
    darwin_node_release(target);
    size_t guest_length = strlen(source->guest);
    memcpy(target->guest, source->guest, guest_length + 1);
    pop_component(target->guest, &guest_length);
    target->parent = source->parent;
    target->ino = source->parent_ino;
    darwin_walk walk;
    walk.directory = source->directory;
    walk.base_fd = source->base_fd;
    walk.base_offset = source->base_offset;
    walk.has_base_fd = source->has_base_fd;
    walk.last = true;
    walk.creating = false;
    if (walk.directory != nullptr) {
        atomic_fetch_add_explicit(&walk.directory->readers, 1, memory_order_relaxed);
    }
    return neighbor(source, name, target, guest_length, &walk);
}

bool darwin_node_child(const darwin_node *directory, const char *name, darwin_node *target) {
    darwin_node_release(target);
    size_t guest_length = strlen(directory->guest);
    memcpy(target->guest, directory->guest, guest_length + 1);
    darwin_node_attr(directory, &target->parent);
    target->ino = directory->ino;
    target->host = directory->host;
    darwin_walk walk;
    walk.directory = nullptr;
    walk.has_base_fd = false;
    walk.last = true;
    walk.creating = false;
    return neighbor(directory, name, target, guest_length, &walk);
}
DARWIN_ENTRY(darwin_node_child)

// MARK: - Guest paths

// `path` is one of the host, or one in the image.
static bool guest_in_mount(const darwin_mount *mount, const void *image, const char *host,
                           char guest[DARWIN_PATH_MAX]) {
    if (mount->options.image != image || !path_within(host, mount->host, mount->host_length)) {
        return false;
    }
    strlcpy(guest, mount->guest, DARWIN_PATH_MAX);
    if (strlcat(guest, host + mount->host_length, DARWIN_PATH_MAX) >= DARWIN_PATH_MAX) {
        return false;
    }
    if (guest[0] == '\0') {
        strcpy(guest, "/");
    }
    return true;
}

bool darwin_guest_in_mount(const darwin_mount *mount, const char *host, char guest[DARWIN_PATH_MAX]) {
    return guest_in_mount(mount, nullptr, host, guest);
}

static darwin_mount *mount_of_path(const darwin_mounts *mounts, const void *image, const char *host, bool covered,
                                   char guest[DARWIN_PATH_MAX]) {
    darwin_mount *best = nullptr;
    char candidate[DARWIN_PATH_MAX];
    for (size_t index = 0; index < mounts->count; ++index) {
        darwin_mount *mount = mounts->entries[index];
        if ((best != nullptr && mount->host_length <= best->host_length) ||
            !guest_in_mount(mount, image, host, candidate) ||
            (!covered && darwin_mount_covering(mounts, candidate) != mount) ||
            (strcmp(mount->guest, DARWIN_DATA_VOLUME) == 0 && firmlink(mounts, mount, host) != nullptr)) {
            continue;
        }
        best = mount;
        strcpy(guest, candidate);
    }
    return best;
}

static darwin_mount *mount_of_host(const darwin_mounts *mounts, const char *host, bool covered,
                                   char guest[DARWIN_PATH_MAX]) {
    if (terminal_slave(host)) {
        return strlcpy(guest, host, DARWIN_PATH_MAX) < DARWIN_PATH_MAX ? darwin_mount_covering(mounts, "/dev/tty")
                                                                       : nullptr;
    }
    return mount_of_path(mounts, nullptr, host, covered, guest);
}

darwin_mount *darwin_mount_of_host(const darwin_mounts *mounts, const char *host, char guest[DARWIN_PATH_MAX]) {
    return mount_of_host(mounts, host, false, guest);
}

bool darwin_guest_path_in_image(const darwin_mounts *mounts, const void *image, const char *path,
                                char guest[DARWIN_PATH_MAX]) {
    return mount_of_path(mounts, image, path, false, guest) != nullptr ||
           mount_of_path(mounts, image, path, true, guest) != nullptr;
}

bool darwin_guest_path_from_host(darwin_container *container, const char *host, char guest[DARWIN_PATH_MAX]) {
    // File URLs and the dynamic loader can return /var while the mount's canonical path starts with /private/var.
    char canonical[PATH_MAX] = "";
    if (strncmp(host, "/var/", 5) == 0) {
        strlcpy(canonical, "/private", sizeof(canonical));
        if (strlcat(canonical, host, sizeof(canonical)) >= sizeof(canonical)) {
            *canonical = '\0';
        }
    }
    darwin_mounts *mounts = darwin_mounts_acquire(container);
    bool found = false;
    // A path keeps its name when something mounts over it, such as that of a mount point.
    for (int covered = 0; covered < 2 && !found; ++covered) {
        found = mount_of_host(mounts, host, covered, guest) != nullptr ||
                (*canonical != '\0' && mount_of_host(mounts, canonical, covered, guest) != nullptr);
    }
    darwin_mounts_release(mounts);
    return found;
}
DARWIN_ENTRY(darwin_guest_path_from_host)

// MARK: - Node operations

int darwin_namespace_open(darwin_container *container, const char *path, int flags) {
    DARWIN_NODE(node);
    if (!darwin_namespace_resolve(container, path, true, &node)) {
        return -1;
    }
    if (!node.exists) {
        errno = ENOENT;
        return -1;
    }
    return darwin_node_ops(&node)->open(&node, flags, nullptr);
}
DARWIN_ENTRY(darwin_namespace_open)

int darwin_node_load(const darwin_node *node, void **content, size_t *size) {
    if (!node->exists) {
        return ENOENT;
    }
    // Reads up to the end instead of the size, which can change.
    size_t capacity = (size_t)node->host.st_size + 1;
    char *buffer = nullptr;
    for (*size = 0;;) {
        char *grown = process_realloc(buffer, capacity);
        if (grown == nullptr) {
            process_free(buffer);
            return ENOMEM;
        }
        buffer = grown;
        ssize_t length = darwin_node_ops(node)->read_at(node, buffer + *size, capacity - *size, (off_t)*size);
        if (length < 0) {
            int error = errno;
            process_free(buffer);
            return error;
        }
        *size += (size_t)length;
        if (*size < capacity) {
            break;
        }
        capacity *= 2;
    }
    buffer[*size] = '\0';
    *content = buffer;
    return 0;
}
DARWIN_ENTRY(darwin_node_load)
