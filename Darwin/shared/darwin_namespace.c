#include "darwin_namespace.h"

#include <errno.h>
#include <fcntl.h>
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

static const char *darwin_mount_relative(const darwin_mount *mount, const char *guest) {
    const char *suffix = guest + mount->guest_length;
    if (*suffix == '\0' || (*suffix == '/' && suffix[1] == '\0')) {
        return mount->leaf;
    }
    return *suffix == '/' ? suffix + 1 : strrchr(guest, '/') + 1;
}

typedef enum {
    LOOKUP_NOFOLLOW,
    LOOKUP_NOFOLLOW_ANY,
    LOOKUP_NOFOLLOW_ANCESTORS,
    LOOKUP_FOLLOW,
    LOOKUP_EXCLUSIVE,
} lookup_mode;

typedef struct {
    directory_entry *directory;
    darwin_attr manifest;
    lookup_mode mode;
    bool link;
    char target[DARWIN_PATH_MAX];
} darwin_walk;

static void walk_set_directory(darwin_walk *walk, directory_entry *entry) {
    if (walk->directory != nullptr) {
        atomic_fetch_sub_explicit(&walk->directory->readers, 1, memory_order_release);
    }
    walk->directory = entry;
}

static int directory_stat_cached(darwin_mounts *mounts, darwin_node *node, darwin_at at, const char *name,
                                 darwin_walk *walk, directory_entry **opened) {
    directory_id parent = {
        .device = node->host.st_dev,
        .generation = node->host.st_gen,
        .inode = node->host.st_ino,
        .birth = node->host.st_birthtimespec,
        .change = node->host.st_ctimespec,
    };
    directory_bucket *bucket = &mounts->directories[(parent.inode ^ (path_inode(name) >> 1)) % DIRECTORY_BUCKETS];
    if (strlen(name) > NAME_MAX || atomic_exchange_explicit(&bucket->busy, true, memory_order_acquire)) {
        return fstatat(at.fd, at.name, &node->host, AT_SYMLINK_NOFOLLOW);
    }
    directory_entry *oldest = nullptr;
    for (size_t i = 0; i < DIRECTORY_WAYS; ++i) {
        directory_entry *entry = &bucket->entries[i];
        if (entry->mount == node->mount && memcmp(&entry->parent, &parent, sizeof(parent)) == 0 &&
            strcmp(entry->name, name) == 0) {
            entry->used = ++bucket->clock;
            if (entry->target[0] != '\0') {
                strcpy(walk->target, entry->target);
                atomic_store_explicit(&bucket->busy, false, memory_order_release);
                return 0;
            }
            if (entry->fd < 0) {
                entry->fd = darwin_fd_private(openat(at.fd, at.name,
                                                    O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW_ANY));
                if (entry->fd < 0) {
                    atomic_store_explicit(&bucket->busy, false, memory_order_release);
                    return fstatat(at.fd, at.name, &node->host, AT_SYMLINK_NOFOLLOW);
                }
            }
            atomic_fetch_add_explicit(&entry->readers, 1, memory_order_relaxed);
            atomic_store_explicit(&bucket->busy, false, memory_order_release);
            if (fstat(entry->fd, &node->host) == 0 && node->host.st_nlink != 0) {
                *opened = entry;
                return 0;
            }
            atomic_fetch_sub_explicit(&entry->readers, 1, memory_order_release);
            return fstatat(at.fd, at.name, &node->host, AT_SYMLINK_NOFOLLOW);
        }
        if ((oldest == nullptr || entry->used < oldest->used) &&
            atomic_load_explicit(&entry->readers, memory_order_acquire) == 0) {
            oldest = entry;
        }
    }
    struct stat info;
    int status = fstatat(at.fd, at.name, &info, AT_SYMLINK_NOFOLLOW);
    if (status == 0 && oldest != nullptr && (S_ISDIR(info.st_mode) || S_ISLNK(info.st_mode))) {
        if (oldest->fd >= 0) {
            close(oldest->fd);
            oldest->fd = -1;
        }
        oldest->mount = node->mount;
        oldest->parent = parent;
        oldest->used = ++bucket->clock;
        strcpy(oldest->name, name);
        oldest->target[0] = '\0';
        if (S_ISLNK(info.st_mode)) {
            ssize_t length = readlinkat(at.fd, at.name, walk->target, sizeof(walk->target) - 1);
            if (length > 0) {
                walk->target[length] = '\0';
                strcpy(oldest->target, walk->target);
            } else {
                walk->target[0] = '\0';
                oldest->mount = nullptr;
            }
        }
    }
    atomic_store_explicit(&bucket->busy, false, memory_order_release);
    if (status == 0 && walk->target[0] == '\0') {
        node->host = info;
    }
    return status;
}

static bool classify(darwin_mounts *mounts, darwin_node *node, darwin_mount *parent,
                     bool intermediate, darwin_walk *walk) {
    const char *guest = node->guest;
    node->exists = false;
    walk->manifest.mode = 0;
    walk->link = false;
    walk->target[0] = '\0';
    darwin_mount *mount = parent;
    if (parent == nullptr) {
        walk_set_directory(walk, nullptr);
    }
    if (terminal_slave(guest)) {
        mount = darwin_mount_covering(mounts, "/dev/tty");
    } else if (mount == nullptr || (mounts->path_lengths & (UINT64_C(1) << (strlen(guest) % 64))) != 0) {
        mount = darwin_mount_covering(mounts, guest);
    }
    node->mount = mount;
    strcpy(node->rel, darwin_mount_relative(mount, guest));
#if DARWIN_RUNNER
    if (mount->options.fd_directory == DARWIN_FD_DIR_PROCESS && guest[mount->guest_length] != '\0') {
        int fd = darwin_fd_number(node->rel);
        if (fd < 0) {
            errno = ENOENT;
            return false;
        }
        node->exists = darwin_fd_visible(fd) && fstat(fd, &node->host) == 0;
        return node->exists;
    }
#endif
    if (intermediate && mount->options.metadata == DARWIN_METADATA_MANIFEST &&
        (mount->options.flags & MNT_RDONLY) != 0 && (!mount->options.mount_points || guest[0] == '\0') &&
        darwin_manifest_attr(mount, node->rel, &walk->manifest) && S_ISDIR(walk->manifest.mode)) {
        walk_set_directory(walk, nullptr);
        return true;
    }
    int saved = errno;
    darwin_at at = {.fd = node->mount->fd, .name = node->rel};
    directory_entry *opened = nullptr;
    int status = -1;
    if (parent == mount && mount->options.metadata == DARWIN_METADATA_XATTR) {
        const char *slash = strrchr(node->rel, '/');
        const char *name = slash == nullptr ? node->rel : slash + 1;
        if (walk->directory != nullptr) {
            at = (darwin_at){.fd = walk->directory->fd, .name = name};
        }
        if (intermediate) {
            status = directory_stat_cached(mounts, node, at, name, walk, &opened);
        } else {
            if (walk->mode != LOOKUP_EXCLUSIVE) {
                status = fstatat(at.fd, at.name, &node->host, AT_SYMLINK_NOFOLLOW);
            }
            if (status != 0 || !S_ISLNK(node->host.st_mode)) {
                node->directory = walk->directory;
                walk->directory = nullptr;
            }
        }
    } else {
        status = guest[mount->guest_length] == '\0' && mount->directory
                     ? fstat(mount->fd, &node->host)
                     : fstatat(at.fd, at.name, &node->host, AT_SYMLINK_NOFOLLOW);
    }
    if (walk->target[0] == '\0') {
        walk_set_directory(walk, opened);
    }
    if (status == 0) {
        node->exists = true;
        walk->link = walk->target[0] != '\0' || S_ISLNK(node->host.st_mode);
    } else {
        errno = saved;
    }
    return true;
}

static bool append_component(char *guest, const char *component, size_t length) {
    size_t used = strlen(guest);
    if (used + 1 + length >= DARWIN_PATH_MAX) {
        errno = ENAMETOOLONG;
        return false;
    }
    guest[used] = '/';
    memcpy(guest + used + 1, component, length);
    guest[used + 1 + length] = '\0';
    return true;
}

static void pop_component(char *guest) {
    char *slash = strrchr(guest, '/');
    if (slash != nullptr) {
        *slash = '\0';
    }
}

void darwin_node_attr(const darwin_node *node, darwin_attr *attr) {
    darwin_meta_get(node->mount, -1, node->rel, &node->host, attr);
}

// Checks that the directory that `node` names can be searched by `cred` (nullptr for the runtime itself), and records
// its attributes as those of the parent of the next component.
static bool enter_directory(const darwin_cred *cred, const darwin_node *node, const darwin_walk *walk, darwin_attr *attr) {
    if (S_ISDIR(walk->manifest.mode)) {
        *attr = walk->manifest;
    } else if (node->exists && S_ISDIR(node->host.st_mode)) {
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

bool darwin_fd_resolve(int fd, darwin_node *node) {
    int saved = errno;
    char host[PATH_MAX];
    if (fcntl(fd, F_GETPATH, host) != 0) {
        errno = saved;
        return false;
    }
#if DARWIN_RUNNER
    if (node->mounts == nullptr) {
        node->mounts = darwin_mounts_acquire(&darwin_runtime);
    }
#endif
    node->mount = darwin_mount_of_host(node->mounts, host, node->guest);
    if (node->mount == nullptr) {
        errno = saved;
        return false;
    }
    strcpy(node->rel, darwin_mount_relative(node->mount, node->guest));
    errno = saved;
    return true;
}

static bool resolve_with(darwin_mounts *mounts, const darwin_cred *cred, int dirfd,
                         const char *path, darwin_node *node, darwin_walk *walk) {
    char pending[DARWIN_PATH_MAX];
    const char *cursor = path;
    node->has_parent = false;
    node->guest[0] = '\0';
    if (path[0] != '/') {
        if (dirfd == AT_FDCWD) {
            char host[PATH_MAX];
            if (getcwd(host, sizeof(host)) == nullptr) {
                return false;
            }
            if (darwin_mount_of_host(mounts, host, node->guest) == nullptr) {
                errno = ENOENT;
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
            if (!darwin_fd_resolve(dirfd, node)) {
                errno = ENOENT;
                return false;
            }
        }
        if (strcmp(node->guest, "/") == 0) {
            node->guest[0] = '\0';
        }
    }
    if (!classify(mounts, node, nullptr, path[0] == '/', walk)) {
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
        bool last = rest[strspn(rest, "/")] == '\0';
        bool trailing_slash = last && *rest == '/';
        darwin_attr parent;
        if (!enter_directory(cred, node, walk, &parent)) {
            return false;
        }
        cursor = rest;
        if (component_length == 1 && cursor[-1] == '.') {
            continue;
        }
        if (component_length == 2 && cursor[-1] == '.' && cursor[-2] == '.') {
            pop_component(node->guest);
            node->has_parent = false;
            if (!classify(mounts, node, nullptr, !last, walk)) {
                return false;
            }
            continue;
        }
        if (!append_component(node->guest, cursor - component_length, component_length) ||
            !classify(mounts, node, node->mount, !last, walk)) {
            return false;
        }
        node->has_parent = true;
        node->parent = parent;
        if (walk->link && (walk->mode == LOOKUP_NOFOLLOW_ANY ||
                           (walk->mode == LOOKUP_NOFOLLOW_ANCESTORS && (!last || trailing_slash)))) {
            errno = ELOOP;
            return false;
        }
        if (!walk->link || (last && walk->mode != LOOKUP_FOLLOW && !trailing_slash)) {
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
        bool kept_parent = walk->target[0] != '\0';
        if (!kept_parent) {
            darwin_at at = {.fd = node->mount->fd, .name = node->rel};
            ssize_t target_length = readlinkat(at.fd, at.name, walk->target, sizeof(walk->target) - 1);
            if (target_length <= 0) {
                errno = target_length == 0 ? ENOENT : errno;
                return false;
            }
            walk->target[target_length] = '\0';
        }
        size_t target_length = strlen(walk->target);
        size_t rest_length = strlen(cursor);
        if (target_length + rest_length >= sizeof(pending)) {
            errno = ENAMETOOLONG;
            return false;
        }
        memmove(pending + target_length, cursor, rest_length + 1);
        memcpy(pending, walk->target, target_length);
        if (walk->target[0] == '/') {
            node->guest[0] = '\0';
            kept_parent = false;
        } else {
            pop_component(node->guest);
        }
        node->has_parent = false;
        if (kept_parent) {
            if (node->guest[node->mount->guest_length] == '\0') {
                strcpy(node->rel, node->mount->leaf);
            } else {
                pop_component(node->rel);
            }
        } else if (!classify(mounts, node, nullptr, true, walk)) {
            return false;
        }
        cursor = pending;
    }
    return !S_ISDIR(walk->manifest.mode) || classify(mounts, node, nullptr, false, walk);
}

static bool resolve_from(darwin_container *container, const darwin_cred *cred, int dirfd, const char *path,
                         lookup_mode mode, darwin_node *node) {
    if (path[0] == '\0') {
        errno = ENOENT;
        return false;
    }
    size_t length = strnlen(path, DARWIN_PATH_MAX);
    if (length == DARWIN_PATH_MAX) {
        errno = ENAMETOOLONG;
        return false;
    }
    darwin_node_release(node);
    darwin_mounts *mounts = darwin_mounts_acquire(container);
    node->mounts = mounts;
    darwin_walk walk;
    walk.directory = nullptr;
    walk.mode = mode == LOOKUP_EXCLUSIVE && path[length - 1] == '/' ? LOOKUP_NOFOLLOW : mode;
    bool resolved = resolve_with(mounts, cred, dirfd, path, node, &walk);
    walk_set_directory(&walk, nullptr);
    return resolved;
}

bool darwin_namespace_resolve(darwin_container *container, const char *path, bool follow, darwin_node *node) {
    return resolve_from(container, nullptr, AT_FDCWD, path, follow ? LOOKUP_FOLLOW : LOOKUP_NOFOLLOW, node);
}

#if DARWIN_RUNNER
static bool resolve_at(int dirfd, const char *path, lookup_mode mode, darwin_node *node) {
    if (path == nullptr) {
        errno = EFAULT;
        return false;
    }
    if (path[0] != '/' && dirfd != AT_FDCWD && !darwin_fd_visible(dirfd)) {
        return false;
    }
    const darwin_cred *cred = darwin_cred_current();
    bool resolved = resolve_from(&darwin_runtime, cred, dirfd, path, mode, node);
    if (path[0] != '/' || (resolved ? node->exists : errno != ENOENT)) {
        return resolved;
    }

    // Host frameworks can return the backing paths of mounted files in bundle URLs.
    char guest[DARWIN_PATH_MAX];
    if (!darwin_guest_path_from_host(&darwin_runtime, path, guest)) {
        return resolved;
    }
    if (resolved && mode == LOOKUP_EXCLUSIVE) {
        darwin_at at = darwin_node_location(node);
        struct stat info;
        if (fstatat(at.fd, at.name, &info, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT) {
            return true;
        }
    }
    return resolve_from(&darwin_runtime, cred, AT_FDCWD, guest, mode, node);
}

bool darwin_node_resolve_at(int dirfd, const char *path, bool follow, darwin_node *node) {
    return resolve_at(dirfd, path, follow ? LOOKUP_FOLLOW : LOOKUP_NOFOLLOW, node);
}

bool darwin_node_resolve_at_flags(int dirfd, const char *path, int flags, darwin_node *node) {
    if ((flags & AT_SYMLINK_NOFOLLOW_ANY) != 0) {
        return resolve_at(dirfd, path, LOOKUP_NOFOLLOW_ANCESTORS, node);
    }
    return darwin_node_resolve_at(dirfd, path, (flags & AT_SYMLINK_NOFOLLOW) == 0, node);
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

bool darwin_node_resolve_open_at(int dirfd, const char *path, int flags, darwin_node *node) {
    lookup_mode mode = (flags & (O_NOFOLLOW | O_SYMLINK)) != 0 ? LOOKUP_NOFOLLOW : LOOKUP_FOLLOW;
    if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
        mode = LOOKUP_EXCLUSIVE;
    }
    if ((flags & O_NOFOLLOW_ANY) != 0) {
        if ((flags & O_NOFOLLOW) != 0) {
            errno = EINVAL;
            return false;
        }
        mode = mode == LOOKUP_FOLLOW ? LOOKUP_NOFOLLOW_ANY : LOOKUP_NOFOLLOW_ANCESTORS;
    }
    return resolve_at(dirfd, path, mode, node);
}

static const char *leaf_name(const char *path) {
    const char *slash = strrchr(path, '/');
    const char *name = slash == nullptr ? path : slash + 1;
    return *name == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ? nullptr : name;
}

bool darwin_node_resolve_pair(int fromfd, const char *from, int tofd, const char *to, bool follow,
                              darwin_node *source, darwin_node *target) {
    if (!darwin_node_resolve_at(fromfd, from, follow, source)) {
        return false;
    }
    const char *old_name = leaf_name(from);
    const char *new_name = to != nullptr && strnlen(to, DARWIN_PATH_MAX) < DARWIN_PATH_MAX ? leaf_name(to) : nullptr;
    if (follow || old_name == nullptr || new_name == nullptr || old_name - from != new_name - to ||
        memcmp(from, to, (size_t)(old_name - from)) != 0 ||
        (from[0] == '/' ? strcmp(from, source->guest) != 0 : fromfd != tofd) ||
        !source->has_parent || !source->mount->directory || source->guest[source->mount->guest_length] == '\0') {
        return darwin_node_resolve_at(tofd, to, false, target);
    }
    darwin_node_release(target);
    strcpy(target->guest, source->guest);
    pop_component(target->guest);
    if (!append_component(target->guest, new_name, strlen(new_name))) {
        return false;
    }
    target->mounts = source->mounts;
    atomic_fetch_add_explicit(&target->mounts->refs, 1, memory_order_relaxed);
    target->parent = source->parent;
    target->has_parent = true;
    darwin_walk walk = {.directory = source->directory};
    if (walk.directory != nullptr) {
        atomic_fetch_add_explicit(&walk.directory->readers, 1, memory_order_relaxed);
    }
    bool resolved = classify(target->mounts, target, source->mount, false, &walk);
    walk_set_directory(&walk, nullptr);
    return resolved;
}
#endif

// MARK: - Guest paths

// The guest path of the host file at `host` (canonical) within `mount`, or false when it lies outside.
bool darwin_guest_in_mount(const darwin_mount *mount, const char *host, char guest[DARWIN_PATH_MAX]) {
    if (!path_within(host, mount->host, mount->host_length)) {
        return false;
    }
    int written = snprintf(guest, DARWIN_PATH_MAX, "%s%s", mount->guest, host + mount->host_length);
    if (written >= (int)DARWIN_PATH_MAX) {
        return false;
    }
    if (guest[0] == '\0') {
        strcpy(guest, "/");
    }
    return true;
}

// Finds the visible mount that holds the host file at `host` and its guest path there.
darwin_mount *darwin_mount_of_host(const darwin_mounts *mounts, const char *host, char guest[DARWIN_PATH_MAX]) {
    if (terminal_slave(host)) {
        return strlcpy(guest, host, DARWIN_PATH_MAX) < DARWIN_PATH_MAX ? darwin_mount_covering(mounts, "/dev/tty")
                                                                      : nullptr;
    }
    darwin_mount *best = nullptr;
    char candidate[DARWIN_PATH_MAX];
    for (size_t index = 0; index < mounts->count; ++index) {
        darwin_mount *mount = mounts->entries[index];
        if ((best != nullptr && mount->host_length <= best->host_length) ||
            !darwin_guest_in_mount(mount, host, candidate) || darwin_mount_covering(mounts, candidate) != mount) {
            continue;
        }
        best = mount;
        strcpy(guest, candidate);
    }
    return best;
}

bool darwin_guest_path_from_host(darwin_container *container, const char *host, char guest[DARWIN_PATH_MAX]) {
    darwin_mounts *mounts = darwin_mounts_acquire(container);
    bool found = darwin_mount_of_host(mounts, host, guest) != nullptr;
    // File URLs and the dynamic loader can return /var while the mount's canonical path starts with /private/var.
    if (!found && strncmp(host, "/var/", 5) == 0) {
        char canonical[PATH_MAX];
        if (snprintf(canonical, sizeof(canonical), "/private%s", host) < (int)sizeof(canonical)) {
            found = darwin_mount_of_host(mounts, canonical, guest) != nullptr;
        }
    }
    darwin_mounts_release(mounts);
    return found;
}

// MARK: - Node operations

int darwin_node_host_path(const darwin_node *node, char host[PATH_MAX]) {
    const darwin_mount *mount = node->mount;
    int length;
    if (strcmp(node->rel, mount->leaf) == 0) {
        length = snprintf(host, PATH_MAX, "%s", mount->host);
    } else if (mount->directory) {
        length = snprintf(host, PATH_MAX, "%s/%s", mount->host, node->rel);
    } else {
        length = snprintf(host, PATH_MAX, "%.*s%s", (int)(mount->leaf - mount->host), mount->host, node->rel);
    }
    if (length >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

int darwin_node_open_host(const darwin_node *node, int flags) {
    if (!node->exists) {
        errno = ENOENT;
        return -1;
    }
    darwin_at at = darwin_node_location(node);
    return openat(at.fd, at.name, flags | O_CLOEXEC | (S_ISLNK(node->host.st_mode) ? 0 : O_NOFOLLOW_ANY));
}

int darwin_namespace_open(darwin_container *container, const char *path, int flags) {
    DARWIN_NODE(node);
    return darwin_namespace_resolve(container, path, true, &node) ? darwin_node_open_host(&node, flags) : -1;
}

