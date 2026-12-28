#include "shared/namespace.h"

#include "shared/container.h"
#include "shared/descriptors.h"
#include "shared/metadata.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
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

typedef struct {
    directory_entry *directory;
    darwin_attr manifest;
    darwin_lookup mode;
    int base_fd;
    size_t base_offset;
    bool has_base_fd;
    bool link;
    bool kept_parent;
    char target[DARWIN_PATH_MAX];
} lookup_walk;

static void walk_set_directory(lookup_walk *walk, directory_entry *entry) {
    if (walk->directory != nullptr) {
        atomic_fetch_sub_explicit(&walk->directory->readers, 1, memory_order_release);
    }
    walk->directory = entry;
}

static bool same_directory_entry(const struct stat *cached, const struct stat *current) {
    return cached->st_dev == current->st_dev && cached->st_ino == current->st_ino &&
           cached->st_gen == current->st_gen && cached->st_birthtimespec.tv_sec == current->st_birthtimespec.tv_sec &&
           cached->st_birthtimespec.tv_nsec == current->st_birthtimespec.tv_nsec && cached->st_nlink != 0;
}

static int directory_stat_cached(darwin_mounts *mounts, darwin_node *node, darwin_at at, const char *name,
                                 lookup_walk *walk, directory_entry **opened) {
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
    directory_entry *matched = nullptr;
    directory_entry *oldest = nullptr;
    for (size_t i = 0; i < DIRECTORY_WAYS; ++i) {
        directory_entry *entry = &bucket->entries[i];
        if (entry->mount == node->mount && entry->parent.device == parent.device &&
            entry->parent.inode == parent.inode && strcmp(entry->name, name) == 0) {
            if (memcmp(&entry->parent, &parent, sizeof(parent)) == 0) {
                entry->used = ++bucket->clock;
                if (entry->target[0] != '\0') {
                    strcpy(walk->target, entry->target);
                    walk->kept_parent = true;
                    atomic_store_explicit(&bucket->busy, false, memory_order_release);
                    return 0;
                }
                if (entry->fd < 0) {
                    entry->fd =
                        darwin_fd_private(openat(at.fd, at.name, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW_ANY));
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
            matched = entry;
            break;
        }
        if ((oldest == nullptr || entry->used < oldest->used) &&
            atomic_load_explicit(&entry->readers, memory_order_acquire) == 0) {
            oldest = entry;
        }
    }
    struct stat info;
    int status = fstatat(at.fd, at.name, &info, AT_SYMLINK_NOFOLLOW);
    if (matched != nullptr) {
        if (status == 0 && S_ISDIR(info.st_mode) && matched->fd >= 0) {
            struct stat current;
            if (fstat(matched->fd, &current) == 0 && same_directory_entry(&current, &info)) {
                matched->parent = parent;
                matched->used = ++bucket->clock;
                atomic_fetch_add_explicit(&matched->readers, 1, memory_order_relaxed);
                atomic_store_explicit(&bucket->busy, false, memory_order_release);
                node->host = current;
                *opened = matched;
                return 0;
            }
        }
        oldest = atomic_load_explicit(&matched->readers, memory_order_acquire) == 0 ? matched : nullptr;
        if (oldest != nullptr && (status != 0 || (!S_ISDIR(info.st_mode) && !S_ISLNK(info.st_mode)))) {
            if (oldest->fd >= 0) {
                (close)(oldest->fd);
                oldest->fd = -1;
            }
            oldest->mount = nullptr;
            oldest->used = 0;
            oldest->target[0] = '\0';
        }
    }
    if (status == 0 && oldest != nullptr && (S_ISDIR(info.st_mode) || S_ISLNK(info.st_mode))) {
        if (oldest->fd >= 0) {
            (close)(oldest->fd);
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
                walk->kept_parent = true;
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

static int descriptor_number(const char *name) {
    if (*name < '0' || *name > '9') {
        return -1;
    }
    char *end;
    long fd = strtol(name, &end, 10);
    return *end == '\0' && fd <= INT_MAX ? (int)fd : -1;
}

static bool manifest_symlink_lookup(darwin_mounts *mounts, const darwin_mount *mount, const char *rel,
                                    char target[DARWIN_PATH_MAX]) {
    manifest_symlink_cache *cache = &mounts->manifest_symlinks;
    if (atomic_load_explicit(&cache->count, memory_order_acquire) == 0) {
        return false;
    }
    if (atomic_exchange_explicit(&cache->busy, true, memory_order_acquire)) {
        return false;
    }
    for (size_t i = 0; i < MANIFEST_SYMLINK_SLOTS; ++i) {
        manifest_symlink_entry *entry = &cache->entries[i];
        if (entry->valid && entry->mount == mount && strcmp(entry->rel, rel) == 0) {
            entry->used = ++cache->clock;
            strcpy(target, entry->target);
            atomic_store_explicit(&cache->busy, false, memory_order_release);
            return true;
        }
    }
    atomic_store_explicit(&cache->busy, false, memory_order_release);
    return false;
}

static bool manifest_symlink_resolve(darwin_mounts *mounts, const darwin_mount *mount, const char *rel,
                                     char target[DARWIN_PATH_MAX]) {
    int saved = errno;
    size_t rel_len = strlen(rel);
    manifest_symlink_cache *cache = &mounts->manifest_symlinks;
    ssize_t length = readlinkat(mount->fd, rel, target, DARWIN_PATH_MAX - 1);
    if (length <= 0) {
        errno = saved;
        return false;
    }
    target[length] = '\0';

    if (rel_len < sizeof(cache->entries[0].rel) && (size_t)length < sizeof(cache->entries[0].target) &&
        !atomic_exchange_explicit(&cache->busy, true, memory_order_acquire)) {
        manifest_symlink_entry *slot = nullptr;
        for (size_t i = 0; i < MANIFEST_SYMLINK_SLOTS; ++i) {
            manifest_symlink_entry *entry = &cache->entries[i];
            if (entry->valid && entry->mount == mount && strcmp(entry->rel, rel) == 0) {
                entry->used = ++cache->clock;
                slot = nullptr;
                break;
            }
            if (!entry->valid) {
                slot = entry;
            } else if (slot == nullptr || (slot->valid && entry->used < slot->used)) {
                slot = entry;
            }
        }
        if (slot != nullptr) {
            bool was_empty = !slot->valid;
            slot->mount = mount;
            slot->used = ++cache->clock;
            memcpy(slot->rel, rel, rel_len + 1);
            memcpy(slot->target, target, (size_t)length + 1);
            slot->valid = true;
            if (was_empty) {
                atomic_fetch_add_explicit(&cache->count, 1, memory_order_release);
            }
        }
        atomic_store_explicit(&cache->busy, false, memory_order_release);
    }
    errno = saved;
    return true;
}

static bool classify(darwin_mounts *mounts, darwin_node *node, darwin_mount *parent, bool intermediate,
                     lookup_walk *walk) {
    const char *guest = node->guest;
    node->exists = false;
    node->has_base_fd = false;
    walk->manifest.mode = 0;
    walk->link = false;
    walk->kept_parent = false;
    walk->target[0] = '\0';
    // Fast path for the container root "/": O(1) without scanning mount table or manifest binary search.
    if (intermediate && guest[0] == '\0' && mounts->has_root_attr && mounts->root_mount != nullptr) {
        node->mount = mounts->root_mount;
        strcpy(node->rel, mounts->root_mount->leaf);
        walk->manifest = (darwin_attr){
            .uid = mounts->root_uid,
            .gid = mounts->root_gid,
            .mode = mounts->root_mode,
        };
        walk_set_directory(walk, nullptr);
        walk->has_base_fd = false;
        return true;
    }
    darwin_mount *mount = parent;
    if (terminal_slave(guest)) {
        mount = darwin_mount_covering(mounts, "/dev/tty");
    } else if (mount == nullptr || (mounts->path_lengths & (UINT64_C(1) << (strlen(guest) % 64))) != 0) {
        mount = darwin_mount_covering(mounts, guest);
    }
    if (mount != parent) {
        walk_set_directory(walk, nullptr);
        walk->has_base_fd = false;
    }
    node->mount = mount;
    strcpy(node->rel, mount_relative(mount, guest));
    if (mount->options.fd_directory == DARWIN_FD_DIR_PROCESS && guest[mount->guest_length] != '\0') {
        int fd = descriptor_number(node->rel);
        if (fd < 0) {
            errno = ENOENT;
            return false;
        }
        node->exists = darwin_fd_visible(fd) && fstat(fd, &node->host) == 0;
#ifdef DARWIN_WORKER
        if (node->exists) {
            terminal_stat(fd, &node->host);
        }
#endif
        return node->exists;
    }
#ifdef DARWIN_WORKER
    if (terminal_stat_path(guest, &node->host)) {
        walk_set_directory(walk, nullptr);
        walk->has_base_fd = false;
        node->exists = true;
        return true;
    }
#endif
    if (intermediate && mount->options.metadata == DARWIN_METADATA_MANIFEST &&
        (mount->options.flags & MNT_RDONLY) != 0) {
        if (manifest_symlink_lookup(mounts, mount, node->rel, walk->target)) {
            walk_set_directory(walk, nullptr);
            walk->has_base_fd = false;
            walk->link = true;
            return true;
        }
        darwin_attr attr;
        if (darwin_manifest_attr(mount, node->rel, &attr)) {
            if ((!mount->options.mount_points || guest[0] == '\0') && S_ISDIR(attr.mode)) {
                walk->manifest = attr;
                walk_set_directory(walk, nullptr);
                return true;
            }
            if (S_ISLNK(attr.mode) && manifest_symlink_resolve(mounts, mount, node->rel, walk->target)) {
                walk_set_directory(walk, nullptr);
                walk->has_base_fd = false;
                walk->link = true;
                return true;
            }
        }
    }
    int saved = errno;
    darwin_at at = {.fd = node->mount->fd, .name = node->rel};
    directory_entry *opened = nullptr;
    int status = -1;
    if (parent == mount && mount->directory) {
        const char *slash = strrchr(node->rel, '/');
        const char *name = slash == nullptr ? node->rel : slash + 1;
        if (walk->directory != nullptr) {
            at = (darwin_at){.fd = walk->directory->fd, .name = name};
        } else if (walk->has_base_fd) {
            at = (darwin_at){.fd = walk->base_fd, .name = node->rel + walk->base_offset};
        }
        if (mount->options.metadata == DARWIN_METADATA_XATTR || mount->options.metadata == DARWIN_METADATA_NONE) {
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
                if (node->directory == nullptr && walk->has_base_fd) {
                    node->base_fd = walk->base_fd;
                    node->base_offset = walk->base_offset;
                    node->has_base_fd = true;
                }
            }
        } else {
            status = fstatat(at.fd, at.name, &node->host, AT_SYMLINK_NOFOLLOW);
            if (!intermediate && walk->has_base_fd) {
                node->base_fd = walk->base_fd;
                node->base_offset = walk->base_offset;
                node->has_base_fd = true;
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

// The mount that shows the part of the data volume which `host` is in, or nullptr when only the volume itself does.
static const darwin_mount *firmlink(const darwin_mounts *mounts, const darwin_mount *volume, const char *host) {
    for (size_t index = 0; index < mounts->count; ++index) {
        const darwin_mount *mount = mounts->entries[index];
        if (mount != volume && mount->volume == volume && path_within(host, mount->host, mount->host_length)) {
            return mount;
        }
    }
    return nullptr;
}

// XNU leaves the data volume where a firmlink leads into it.
static bool cross_firmlink(const darwin_mounts *mounts, darwin_node *node) {
    const darwin_mount *volume = node->mount;
    if (strcmp(volume->guest, DARWIN_DATA_VOLUME) != 0) {
        return false;
    }
    char host[PATH_MAX];
    if (snprintf(host, sizeof(host), "%s%s", volume->host, node->guest + volume->guest_length) >= (int)sizeof(host)) {
        return false;
    }
    const darwin_mount *mount = firmlink(mounts, volume, host);
    if (mount == nullptr) {
        return false;
    }
    strcpy(node->guest, mount->guest);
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

static bool enter_directory(const darwin_cred *cred, const darwin_node *node, const lookup_walk *walk,
                            darwin_attr *attr) {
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

bool darwin_node_locate(int fd, darwin_node *node) {
    int saved = errno;
    char host[PATH_MAX];
    if (fcntl(fd, F_GETPATH, host) != 0) {
        errno = saved;
        return false;
    }
    node->mount = darwin_mount_of_host(node->mounts, host, node->guest);
    if (node->mount == nullptr) {
        errno = saved;
        return false;
    }
    strcpy(node->rel, mount_relative(node->mount, node->guest));
    errno = saved;
    return true;
}

void darwin_cwd_invalidate(darwin_mounts *mounts) {
    if (mounts == nullptr) {
        return;
    }
    while (atomic_exchange_explicit(&mounts->cwd.busy, true, memory_order_acquire)) {
        sched_yield();
    }
    mounts->cwd.valid = false;
    atomic_store_explicit(&mounts->cwd.busy, false, memory_order_release);
}

static bool resolve_cwd(darwin_mounts *mounts, uint64_t generation, darwin_node *node) {
    if (fstatat(AT_FDCWD, ".", &node->host, 0) != 0) {
        return false;
    }
    if (node->host.st_nlink != 0 && !atomic_exchange_explicit(&mounts->cwd.busy, true, memory_order_acquire)) {
        bool hit = mounts->cwd.valid && mounts->cwd.generation == generation &&
                   mounts->cwd.device == node->host.st_dev && mounts->cwd.inode == node->host.st_ino &&
                   mounts->cwd.file_gen == node->host.st_gen &&
                   mounts->cwd.birth.tv_sec == node->host.st_birthtimespec.tv_sec &&
                   mounts->cwd.birth.tv_nsec == node->host.st_birthtimespec.tv_nsec;
        if (hit) {
            node->mount = mounts->cwd.mount;
            strcpy(node->guest, mounts->cwd.guest);
            strcpy(node->rel, mounts->cwd.rel);
            atomic_store_explicit(&mounts->cwd.busy, false, memory_order_release);
            return true;
        }
        atomic_store_explicit(&mounts->cwd.busy, false, memory_order_release);
    }
    char host[PATH_MAX];
    if (getcwd(host, sizeof(host)) == nullptr) {
        return false;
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
    if (fstatat(AT_FDCWD, ".", &verify, 0) == 0 && verify.st_nlink != 0 && same_directory_entry(&verify, &node->host) &&
        !atomic_exchange_explicit(&mounts->cwd.busy, true, memory_order_acquire)) {
        mounts->cwd.valid = true;
        mounts->cwd.generation = generation;
        mounts->cwd.device = verify.st_dev;
        mounts->cwd.inode = verify.st_ino;
        mounts->cwd.file_gen = verify.st_gen;
        mounts->cwd.birth = verify.st_birthtimespec;
        mounts->cwd.mount = node->mount;
        strcpy(mounts->cwd.guest, node->guest);
        strcpy(mounts->cwd.rel, node->rel);
        atomic_store_explicit(&mounts->cwd.busy, false, memory_order_release);
    }
    return true;
}

static bool resolve_with(darwin_mounts *mounts, uint64_t mount_generation, const darwin_cred *cred, const char *root,
                         int dirfd, const char *path, darwin_node *node, lookup_walk *walk) {
    char pending[DARWIN_PATH_MAX];
    const char *cursor = path;
    node->has_parent = false;
    node->has_base_fd = false;
    strcpy(node->guest, root);
    bool classified = false;
    if (path[0] != '/') {
        if (dirfd == AT_FDCWD) {
            if (!resolve_cwd(mounts, mount_generation, node)) {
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
            if (!darwin_node_locate(dirfd, node)) {
                errno = ENOENT;
                return false;
            }
            if (strcmp(node->guest, "/") == 0) {
                node->guest[0] = '\0';
            }
        }
        if (node->mount->directory && S_ISDIR(node->host.st_mode)) {
            node->exists = true;
            walk->base_fd = dirfd;
            walk->base_offset = strcmp(node->rel, node->mount->leaf) == 0 ? 0 : strlen(node->rel) + 1;
            walk->has_base_fd = true;
            classified = true;
        }
    }
    if (!classified && !classify(mounts, node, nullptr, path[0] == '/', walk)) {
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
            if (strcmp(node->guest, root) != 0) {
                pop_component(node->guest);
            }
            node->has_parent = false;
            if (!classify(mounts, node, nullptr, !last, walk)) {
                return false;
            }
            continue;
        }
        if (!append_component(node->guest, cursor - component_length, component_length) ||
            !classify(mounts, node, cross_firmlink(mounts, node) ? nullptr : node->mount, !last, walk)) {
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
        bool has_target = walk->target[0] != '\0';
        bool kept_parent = walk->kept_parent;
        if (!has_target) {
            darwin_at at = darwin_node_location(node);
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
            strcpy(node->guest, root);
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

void darwin_node_release(darwin_node *node) {
    if (node->directory != nullptr) {
        atomic_fetch_sub_explicit(&node->directory->readers, 1, memory_order_release);
        node->directory = nullptr;
    }
    node->has_base_fd = false;
    darwin_mounts_release(node->mounts);
    node->mounts = nullptr;
}

bool darwin_node_resolve(darwin_container *container, const darwin_cred *cred, const char *root, int dirfd,
                         const char *path, darwin_lookup mode, darwin_node *node) {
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
    uint64_t mount_generation = container->registry != nullptr
                                    ? atomic_load_explicit(&container->registry->mount_generation, memory_order_acquire)
                                    : 0;
    node->mounts = mounts;
    lookup_walk walk;
    walk.directory = nullptr;
    walk.manifest.mode = 0;
    walk.has_base_fd = false;
    walk.link = false;
    walk.target[0] = '\0';
    walk.mode = mode == LOOKUP_EXCLUSIVE && path[length - 1] == '/' ? LOOKUP_NOFOLLOW : mode;
    bool resolved = resolve_with(mounts, mount_generation, cred, root, dirfd, path, node, &walk);
    walk_set_directory(&walk, nullptr);
    return resolved;
}

bool darwin_namespace_resolve(darwin_container *container, const char *path, bool follow, darwin_node *node) {
    return darwin_node_resolve(container, nullptr, "", AT_FDCWD, path, follow ? LOOKUP_FOLLOW : LOOKUP_NOFOLLOW, node);
}

bool darwin_node_sibling(const darwin_node *source, const char *name, darwin_node *target) {
    darwin_node_release(target);
    strcpy(target->guest, source->guest);
    pop_component(target->guest);
    if (!append_component(target->guest, name, strlen(name))) {
        return false;
    }
    target->mounts = source->mounts;
    atomic_fetch_add_explicit(&target->mounts->refs, 1, memory_order_relaxed);
    target->parent = source->parent;
    target->has_parent = true;
    lookup_walk walk = {
        .directory = source->directory,
        .base_fd = source->base_fd,
        .base_offset = source->base_offset,
        .has_base_fd = source->has_base_fd,
    };
    if (walk.directory != nullptr) {
        atomic_fetch_add_explicit(&walk.directory->readers, 1, memory_order_relaxed);
    }
    bool resolved = classify(target->mounts, target, source->mount, false, &walk);
    walk_set_directory(&walk, nullptr);
    return resolved;
}

// MARK: - Guest paths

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

static darwin_mount *mount_of_host(const darwin_mounts *mounts, const char *host, bool covered,
                                   char guest[DARWIN_PATH_MAX]) {
    if (terminal_slave(host)) {
        return strlcpy(guest, host, DARWIN_PATH_MAX) < DARWIN_PATH_MAX ? darwin_mount_covering(mounts, "/dev/tty")
                                                                       : nullptr;
    }
    darwin_mount *best = nullptr;
    char candidate[DARWIN_PATH_MAX];
    for (size_t index = 0; index < mounts->count; ++index) {
        darwin_mount *mount = mounts->entries[index];
        if ((best != nullptr && mount->host_length <= best->host_length) ||
            !darwin_guest_in_mount(mount, host, candidate) ||
            (!covered && darwin_mount_covering(mounts, candidate) != mount) ||
            (strcmp(mount->guest, DARWIN_DATA_VOLUME) == 0 && firmlink(mounts, mount, host) != nullptr)) {
            continue;
        }
        best = mount;
        strcpy(guest, candidate);
    }
    return best;
}

darwin_mount *darwin_mount_of_host(const darwin_mounts *mounts, const char *host, char guest[DARWIN_PATH_MAX]) {
    return mount_of_host(mounts, host, false, guest);
}

bool darwin_guest_path_from_host(darwin_container *container, const char *host, char guest[DARWIN_PATH_MAX]) {
    // File URLs and the dynamic loader can return /var while the mount's canonical path starts with /private/var.
    char canonical[PATH_MAX] = "";
    if (strncmp(host, "/var/", 5) == 0 &&
        snprintf(canonical, sizeof(canonical), "/private%s", host) >= (int)sizeof(canonical)) {
        *canonical = '\0';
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

// MARK: - Node operations

int darwin_node_host_path(const darwin_node *node, char host[PATH_MAX]) {
    const darwin_mount *mount = node->mount;
    int length;
    if (strcmp(node->rel, mount->leaf) == 0) {
        length = snprintf(host, PATH_MAX, "%s", mount->host);
    } else if (mount->directory) {
        length = snprintf(host, PATH_MAX, "%s/%s", mount->host, node->rel);
    } else {
        length = snprintf(host, PATH_MAX, "%s", node->rel);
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
