#include "shared/allocation.h"

#include "shared/descriptors.h"
#include "shared/files.h"
#include "shared/gate.h"
#include "shared/host_call.h"
#include "shared/lock.h"
#include "shared/log.h"
#include "shared/metadata.h"
#include "shared/volume.h"
#include "shared/wait.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/clonefile.h>
#include <sys/fsgetpath.h>
#include <sys/xattr.h>
#include <unistd.h>

// MARK: - Mounts

static int host_attach(darwin_mount *mount, char **error_message) {
    if (mount->options.metadata == DARWIN_METADATA_XATTR) {
        mount->metadata_cache = darwin_meta_cache_create();
    }
    struct statfs info = {};
    if (!mount->directory) {
        mount->fd = AT_FDCWD;
        mount->leaf = mount->host;
        struct stat file;
        // The sandbox of an app extension denies this for devices that it can open.
        int result = HOST_CALL(statfs(mount->host, &info));
        if (result == -EPERM || result == -EACCES) {
            result = HOST_CALL(lstat(mount->host, &file));
        }
        if (result < 0) {
            return darwin_error(error_message, "statfs", mount->host, -result);
        }
    } else {
        mount->leaf = ".";
        mount->fd = darwin_fd_private(HOST_CALL(open(mount->host, O_RDONLY | O_DIRECTORY | O_CLOEXEC)));
        if (mount->fd < 0) {
            return darwin_error(error_message, "open", mount->host, -mount->fd);
        }
        int result = HOST_CALL(fstatfs(mount->fd, &info));
        if (result < 0) {
            return darwin_error(error_message, "statfs", mount->host, -result);
        }
    }
    mount->host_fsid = info.f_fsid;
    return 0;
}

static int host_statfs(const darwin_mount *mount, struct statfs *info) {
    return mount->fd >= 0 ? fstatfs(mount->fd, info) : statfs(mount->host, info);
}

static int host_path_of_inode(const darwin_mounts *mounts, const darwin_mount *mount, uint64_t inode,
                              char guest[DARWIN_PATH_MAX]) {
    char host[PATH_MAX];
    fsid_t fsid = mount->host_fsid;
    if (fsgetpath(host, sizeof(host), &fsid, inode) < 0) {
        return -1;
    }
    if (!darwin_guest_in_mount(mount, host, guest) && darwin_mount_of_host(mounts, host, guest) == nullptr) {
        errno = ENOENT;
        return -1;
    }
    return 0;
}

// MARK: - Lookup

static void enter(darwin_walk *walk, directory_entry *directory) {
    if (walk->directory != nullptr) {
        atomic_fetch_sub_explicit(&walk->directory->readers, 1, memory_order_release);
    }
    walk->directory = directory;
}

static int directory_stat_cached(darwin_node *node, darwin_at at, const char *name, darwin_walk *walk,
                                 directory_entry **opened) {
    directory_id parent = {
        .device = node->host.st_dev,
        .generation = node->host.st_gen,
        .inode = node->host.st_ino,
        .birth = node->host.st_birthtimespec,
        .change = node->host.st_ctimespec,
    };
    directory_bucket *bucket = &node->mounts->directories[(parent.inode ^ (path_inode(name) >> 1)) % DIRECTORY_BUCKETS];
    if (strlen(name) > NAME_MAX || !darwin_flag_trylock(&bucket->busy)) {
        return HOST_CALL(fstatat(at.fd, at.name, &node->host, AT_SYMLINK_NOFOLLOW));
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
                    darwin_flag_unlock(&bucket->busy);
                    return 0;
                }
                if (entry->fd < 0) {
                    entry->fd = darwin_fd_private(
                        HOST_CALL(openat(at.fd, at.name, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW_ANY)));
                    if (entry->fd < 0) {
                        darwin_flag_unlock(&bucket->busy);
                        return HOST_CALL(fstatat(at.fd, at.name, &node->host, AT_SYMLINK_NOFOLLOW));
                    }
                }
                atomic_fetch_add_explicit(&entry->readers, 1, memory_order_relaxed);
                darwin_flag_unlock(&bucket->busy);
                if (HOST_CALL(fstat(entry->fd, &node->host)) == 0 && node->host.st_nlink != 0) {
                    *opened = entry;
                    return 0;
                }
                atomic_fetch_sub_explicit(&entry->readers, 1, memory_order_release);
                return HOST_CALL(fstatat(at.fd, at.name, &node->host, AT_SYMLINK_NOFOLLOW));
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
    int status = HOST_CALL(fstatat(at.fd, at.name, &info, AT_SYMLINK_NOFOLLOW));
    if (matched != nullptr) {
        if (status == 0 && S_ISDIR(info.st_mode) && matched->fd >= 0) {
            struct stat current;
            if (HOST_CALL(fstat(matched->fd, &current)) == 0 && darwin_same_directory(&current, &info)) {
                matched->parent = parent;
                matched->used = ++bucket->clock;
                atomic_fetch_add_explicit(&matched->readers, 1, memory_order_relaxed);
                darwin_flag_unlock(&bucket->busy);
                node->host = current;
                *opened = matched;
                return 0;
            }
        }
        oldest = atomic_load_explicit(&matched->readers, memory_order_acquire) == 0 ? matched : nullptr;
        if (oldest != nullptr && (status != 0 || (!S_ISDIR(info.st_mode) && !S_ISLNK(info.st_mode)))) {
            if (oldest->fd >= 0) {
                HOST_CALL((close)(oldest->fd));
                oldest->fd = -1;
            }
            oldest->mount = nullptr;
            oldest->used = 0;
            oldest->target[0] = '\0';
        }
    }
    if (status == 0 && oldest != nullptr && (S_ISDIR(info.st_mode) || S_ISLNK(info.st_mode))) {
        if (oldest->fd >= 0) {
            HOST_CALL((close)(oldest->fd));
            oldest->fd = -1;
        }
        oldest->mount = node->mount;
        oldest->parent = parent;
        oldest->used = ++bucket->clock;
        strcpy(oldest->name, name);
        oldest->target[0] = '\0';
        if (S_ISLNK(info.st_mode)) {
            ssize_t length = HOST_CALL(readlinkat(at.fd, at.name, walk->target, sizeof(walk->target) - 1));
            if (length > 0) {
                walk->target[length] = '\0';
                strcpy(oldest->target, walk->target);
            } else {
                walk->target[0] = '\0';
                oldest->mount = nullptr;
            }
        }
    }
    darwin_flag_unlock(&bucket->busy);
    if (status == 0 && walk->target[0] == '\0') {
        node->host = info;
    }
    return status;
}

static int host_find(darwin_node *node, darwin_walk *walk) {
    const darwin_mount *mount = node->mount;
    int status = -1;
    directory_entry *opened = nullptr;
    darwin_at at = {.fd = mount->fd, .name = node->rel};
    if (walk->from_parent && mount->directory) {
        const char *slash = strrchr(node->rel, '/');
        const char *name = slash == nullptr ? node->rel : slash + 1;
        if (walk->directory != nullptr) {
            at = (darwin_at){.fd = walk->directory->fd, .name = name};
        } else if (walk->has_base_fd) {
            at = (darwin_at){.fd = walk->base_fd, .name = node->rel + walk->base_offset};
        }
        if (!walk->last && mount->options.metadata == DARWIN_METADATA_XATTR) {
            status = directory_stat_cached(node, at, name, walk, &opened);
        } else if (!walk->creating || (mount->options.flags & MNT_RDONLY) != 0) {
            status = HOST_CALL(fstatat(at.fd, at.name, &node->host, AT_SYMLINK_NOFOLLOW));
        }
        if (walk->last && walk->has_base_fd) {
            node->base_fd = walk->base_fd;
            node->base_offset = walk->base_offset;
            node->has_base_fd = true;
        }
    } else {
        status = node->guest[mount->guest_length] == '\0' && mount->directory
                     ? HOST_CALL(fstat(mount->fd, &node->host))
                     : HOST_CALL(fstatat(at.fd, at.name, &node->host, AT_SYMLINK_NOFOLLOW));
    }
    node->exists = status == 0;
    walk->link = node->exists && (walk->target[0] != '\0' || S_ISLNK(node->host.st_mode));
    // What a link names starts from the same directory.
    if (walk->link) {
        return 0;
    }
    if (walk->last) {
        node->directory = walk->directory;
        walk->directory = nullptr;
    }
    enter(walk, opened);
    return 0;
}

// MARK: - Paths

static int host_host_path(const darwin_node *node, char host[PATH_MAX]) {
    const darwin_mount *mount = node->mount;
    bool whole = strcmp(node->rel, mount->leaf) == 0;
    size_t length = strlcpy(host, whole || mount->directory ? mount->host : node->rel, PATH_MAX);
    if (!whole && mount->directory) {
        strlcat(host, "/", PATH_MAX);
        length = strlcat(host, node->rel, PATH_MAX);
    }
    if (length >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

static int host_materialize(const darwin_node *node, bool, char host[PATH_MAX]) {
    return host_host_path(node, host);
}

static void host_release(const darwin_node *, bool) {}

// MARK: - Attributes

static int host_stat(const darwin_node *node, int fd, struct stat *info) {
    if (fd < 0) {
        *info = node->host;
    } else if (fstat(fd, info) != 0) {
        return -1;
    }
    if (node->mount != nullptr) {
        darwin_meta_stat(node->mount, fd, node->rel, info);
    }
    return 0;
}

static int host_set_attr(const darwin_node *node, int fd, const darwin_attr *attr) {
    return darwin_meta_set(node->mount, fd, node->rel, &node->host, attr);
}

static int host_set_times(const darwin_node *node, int fd, const struct timespec times[2]) {
    if (fd >= 0) {
        return futimens(fd, times);
    }
    darwin_at at = darwin_node_location(node);
    return utimensat(at.fd, at.name, times, AT_SYMLINK_NOFOLLOW);
}

static int host_set_flags(const darwin_node *node, int fd, uint32_t flags) {
    if (node->mount == nullptr) {
        return fchflags(fd, flags);
    }
    // A change of the owner or mode in between can have set the hidden ones.
    struct stat info;
    darwin_at at = darwin_node_location(node);
    if ((fd >= 0 ? fstat(fd, &info) : fstatat(at.fd, at.name, &info, AT_SYMLINK_NOFOLLOW)) != 0) {
        return -1;
    }
    uint32_t hidden = darwin_meta_hidden_flags();
    flags = (flags & ~hidden) | (info.st_flags & hidden);
    char host[PATH_MAX];
    return fd >= 0 ? fchflags(fd, flags) : host_host_path(node, host) == 0 ? darwin_host_lchflags(host, flags) : -1;
}

static int host_get_attributes(const darwin_node *node, int fd, struct attrlist *list, void *buffer, size_t size,
                               uint32_t options) {
    char host[PATH_MAX];
    return fd >= 0                           ? fgetattrlist(fd, list, buffer, size, options)
           : host_host_path(node, host) == 0 ? getattrlist(host, list, buffer, size, options | FSOPT_NOFOLLOW)
                                             : -1;
}

static int host_set_attributes(const darwin_node *node, int fd, struct attrlist *list, void *buffer, size_t size,
                               uint32_t options) {
    char host[PATH_MAX];
    return fd >= 0                           ? fsetattrlist(fd, list, buffer, size, options)
           : host_host_path(node, host) == 0 ? setattrlist(host, list, buffer, size, options | FSOPT_NOFOLLOW)
                                             : -1;
}

static long host_pathconf(const darwin_node *node, int fd, int name) {
    char host[PATH_MAX];
    return fd >= 0 ? fpathconf(fd, name) : host_host_path(node, host) == 0 ? pathconf(host, name) : -1;
}

// MARK: - Extended attributes

static ssize_t host_getxattr(const darwin_node *node, int fd, const char *name, void *value, size_t size,
                             uint32_t position, int options) {
    if (darwin_meta_hidden(name)) {
        errno = ENOATTR;
        return -1;
    }
    char host[PATH_MAX];
    return fd >= 0                           ? fgetxattr(fd, name, value, size, position, options)
           : host_host_path(node, host) == 0 ? getxattr(host, name, value, size, position, options | XATTR_NOFOLLOW)
                                             : -1;
}

static int host_setxattr(const darwin_node *node, int fd, const char *name, const void *value, size_t size,
                         uint32_t position, int options) {
    if (darwin_meta_hidden(name)) {
        errno = EPERM;
        return -1;
    }
    char host[PATH_MAX];
    return fd >= 0                           ? fsetxattr(fd, name, value, size, position, options)
           : host_host_path(node, host) == 0 ? setxattr(host, name, value, size, position, options | XATTR_NOFOLLOW)
                                             : -1;
}

static int host_removexattr(const darwin_node *node, int fd, const char *name, int options) {
    if (darwin_meta_hidden(name)) {
        errno = EPERM;
        return -1;
    }
    char host[PATH_MAX];
    return fd >= 0                           ? fremovexattr(fd, name, options)
           : host_host_path(node, host) == 0 ? removexattr(host, name, options | XATTR_NOFOLLOW)
                                             : -1;
}

static ssize_t host_listxattr(const darwin_node *node, int fd, char *names, size_t size, int options) {
    char host[PATH_MAX];
    if (fd < 0) {
        if (host_host_path(node, host) != 0) {
            return -1;
        }
        options |= XATTR_NOFOLLOW;
    }
    ssize_t length = fd < 0 ? listxattr(host, nullptr, 0, options) : flistxattr(fd, nullptr, 0, options);
    if (length <= 0) {
        return length;
    }
    char *all = runtime_malloc((size_t)length);
    if (all == nullptr) {
        return -1;
    }
    length = fd < 0 ? listxattr(host, all, (size_t)length, options) : flistxattr(fd, all, (size_t)length, options);
    ssize_t kept = length < 0 ? -1 : 0;
    for (ssize_t offset = 0; offset < length;) {
        size_t entry = strlen(all + offset) + 1;
        if (!darwin_meta_hidden(all + offset)) {
            memmove(all + kept, all + offset, entry);
            kept += (ssize_t)entry;
        }
        offset += (ssize_t)entry;
    }
    if (names != nullptr && size > 0 && kept > 0) {
        if ((size_t)kept > size) {
            errno = ERANGE;
            kept = -1;
        } else {
            memcpy(names, all, (size_t)kept);
        }
    }
    runtime_free(all);
    return kept;
}

// MARK: - Content

static int open_node(const darwin_node *node, int flags) {
    darwin_at at = darwin_node_location(node);
    return wait_openat(at.fd, at.name, flags | O_CLOEXEC | O_NOFOLLOW_ANY, 0);
}

static ssize_t host_read(const darwin_node *node, void *buffer, size_t size, off_t offset) {
    int fd = open_node(node, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    ssize_t length = wait_pread(fd, buffer, size, offset);
    HOST_CALL((close)(fd));
    return length;
}

static ssize_t host_write(const darwin_node *node, const void *buffer, size_t size, off_t offset) {
    int fd = open_node(node, O_WRONLY);
    if (fd < 0) {
        return -1;
    }
    ssize_t length = wait_pwrite(fd, buffer, size, offset);
    HOST_CALL((close)(fd));
    return length;
}

static ssize_t host_append(const darwin_node *node, const void *buffer, size_t size) {
    int fd = open_node(node, O_WRONLY | O_APPEND);
    if (fd < 0) {
        return -1;
    }
    ssize_t length = wait_write(fd, buffer, size);
    HOST_CALL((close)(fd));
    return length;
}

static int host_lock(const darwin_node *node, off_t start, void (^locked)(void)) {
    int fd = open_node(node, O_WRONLY);
    if (fd < 0) {
        return -1;
    }
    // The threads of the process exclude each other, unlike with F_SETLKW.
    struct flock range = {.l_start = start, .l_type = F_WRLCK, .l_whence = SEEK_SET};
    int result;
    do {
        result = HOST_CALL(fcntl(fd, F_OFD_SETLKW, &range));
    } while (result == -EINTR);
    if (result == 0) {
        locked();
    }
    HOST_CALL((close)(fd));
    if (result < 0) {
        errno = -result;
        return -1;
    }
    return 0;
}

static int host_truncate(const darwin_node *node, off_t size) {
    int fd = open_node(node, O_WRONLY);
    if (fd < 0) {
        return -1;
    }
    int result = ftruncate(fd, size);
    HOST_CALL((close)(fd));
    return result;
}

// Since iOS 16. __builtin_available is no option in the kernel layer, because it calls dispatch_once(3) and dlsym(3).
extern ssize_t weak_freadlink(int fd, char *buffer, size_t size) __asm__("_freadlink") __attribute__((weak_import));
extern int weak_mkfifoat(int fd, const char *path, mode_t mode) __asm__("_mkfifoat") __attribute__((weak_import));

static ssize_t host_readlink(const darwin_node *node, int fd, char *target, size_t size) {
    if (fd >= 0) {
        if (weak_freadlink) {
            return weak_freadlink(fd, target, size);
        }
        if (node->mount == nullptr) {
            errno = EINVAL;
            return -1;
        }
    }
    darwin_at at = darwin_node_location(node);
    return readlinkat(at.fd, at.name, target, size);
}

extern ssize_t __getdirentries64(int fd, void *buffer, size_t size, off_t *base);

static int host_list(const darwin_node *node, bool (^entry)(const char *name, uint8_t type)) {
    int fd = darwin_fd_private(HOST_CALL(open_node(node, O_RDONLY | O_DIRECTORY)));
    if (fd < 0) {
        errno = -fd;
        return -1;
    }

    enum : size_t { BUFFER_SIZE = 32 << 10 };

    char *buffer = process_malloc(BUFFER_SIZE);
    ssize_t length = buffer ? 0 : -1;
    bool more = true;
    for (off_t base; buffer && more && (length = __getdirentries64(fd, buffer, BUFFER_SIZE, &base)) > 0;) {
        const struct dirent *item;
        for (ssize_t offset = 0; more && offset < length; offset += item->d_reclen) {
            item = (const struct dirent *)(buffer + offset);
            more = item->d_ino == 0 || strcmp(item->d_name, ".") == 0 || strcmp(item->d_name, "..") == 0 ||
                   entry(item->d_name, item->d_type);
        }
    }
    HOST_CALL((close)(fd));
    process_free(buffer);
    return length < 0 ? -1 : 0;
}

// MARK: - Creation

// Gives the file that host code just made to the owner that it should have.
static int complete(darwin_node *node, int fd, const darwin_attr *attr) {
    if (fd >= 0) {
        node->exists = fstat(fd, &node->host) == 0;
    } else {
        darwin_at at = darwin_node_location(node);
        node->exists = fstatat(at.fd, at.name, &node->host, AT_SYMLINK_NOFOLLOW) == 0;
    }
    if (!node->exists) {
        return -1;
    }
    return darwin_meta_set(node->mount, fd, node->rel, &node->host, attr);
}

static int make_pipe(const darwin_node *node, mode_t mode) {
    if (weak_mkfifoat) {
        darwin_at at = darwin_node_location(node);
        return weak_mkfifoat(at.fd, at.name, mode);
    }
    char host[PATH_MAX];
    return host_host_path(node, host) == 0 ? mkfifo(host, mode) : -1;
}

static int host_make(darwin_node *node, const darwin_attr *attr) {
    mode_t mode = darwin_meta_host_mode(attr->mode);
    darwin_at at = darwin_node_location(node);
    int result;
    switch (attr->mode & S_IFMT) {
    case S_IFDIR:
        result = mkdirat(at.fd, at.name, mode);
        break;
    case S_IFIFO:
        result = make_pipe(node, mode);
        break;
    default:
        result = openat(at.fd, at.name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW_ANY, mode);
        if (result >= 0) {
            HOST_CALL((close)(result));
            result = 0;
        }
    }
    return result == 0 ? complete(node, -1, attr) : -1;
}

static int host_make_socket(darwin_node *node, const darwin_attr *attr, int (^bind)(const char *host)) {
    char host[PATH_MAX];
    return host_host_path(node, host) == 0 && bind(host) == 0 ? complete(node, -1, attr) : -1;
}

static int host_symlink(darwin_node *node, const char *target, const darwin_attr *attr) {
    darwin_at at = darwin_node_location(node);
    return symlinkat(target, at.fd, at.name) == 0 ? complete(node, -1, attr) : -1;
}

static int host_link(const darwin_node *from, const darwin_node *to) {
    darwin_at source = darwin_node_location(from);
    darwin_at target = darwin_node_location(to);
    return linkat(source.fd, source.name, target.fd, target.name, 0);
}

static int host_clone(const darwin_node *from, int fd, darwin_node *to, const darwin_attr *attr, uint32_t flags) {
    darwin_at target = darwin_node_location(to);
    int result;
    if (fd >= 0) {
        result = fclonefileat(fd, target.fd, target.name, flags);
    } else {
        darwin_at source = darwin_node_location(from);
        result = clonefileat(source.fd, source.name, target.fd, target.name, flags | CLONE_NOFOLLOW);
    }
    return result == 0 ? complete(to, -1, attr) : -1;
}

static int host_rename(const darwin_node *from, const darwin_node *to, unsigned flags) {
    darwin_at source = darwin_node_location(from);
    darwin_at target = darwin_node_location(to);
    if (renameatx_np(source.fd, source.name, target.fd, target.name, flags) != 0) {
        return -1;
    }
    if (S_ISDIR(from->host.st_mode) || (to->exists && S_ISDIR(to->host.st_mode))) {
        darwin_cwd_invalidate(from->mounts);
    }
    return 0;
}

static int host_remove(const darwin_node *node, bool directory) {
    darwin_at at = darwin_node_location(node);
    return unlinkat(at.fd, at.name, directory ? AT_REMOVEDIR : 0);
}

// MARK: - Descriptors

static int open_location(darwin_at at, int flags, mode_t mode, const darwin_protection *protection) {
    // The caller did what these ask for, except for O_EXEC, which the host does not permit.
    flags &= ~(O_RESOLVE_BENEATH | O_NOFOLLOW | O_EXEC);
    return protection == nullptr ? wait_openat(at.fd, at.name, flags, mode)
                                 : wait_openat_dprotected_np(at.fd, at.name, flags, protection->protection_class,
                                                             protection->flags, mode);
}

static int host_open(const darwin_node *node, int flags, const darwin_protection *protection) {
    flags &= ~(O_CREAT | O_EXCL | O_NOFOLLOW_ANY);
    flags |= (flags & O_SYMLINK) != 0 ? 0 : O_NOFOLLOW_ANY;
    return darwin_fd_created(open_location(darwin_node_location(node), flags, 0, protection));
}

static int host_create(darwin_node *node, int flags, const darwin_attr *attr, const darwin_protection *protection) {
    int fd = open_location(darwin_node_location(node), flags | O_CREAT | O_EXCL | O_NOFOLLOW_ANY,
                           darwin_meta_host_mode(attr->mode), protection);
    if (fd >= 0) {
        complete(node, fd, attr);
    }
    return darwin_fd_created(fd);
}

const darwin_volume_ops darwin_host_volume = {
    .host_files = true,
    .attach = host_attach,
    .find = host_find,
    .stat = host_stat,
    .set_attr = host_set_attr,
    .set_times = host_set_times,
    .set_flags = host_set_flags,
    .get_attributes = host_get_attributes,
    .set_attributes = host_set_attributes,
    .pathconf = host_pathconf,
    .statfs = host_statfs,
    .getxattr = host_getxattr,
    .setxattr = host_setxattr,
    .removexattr = host_removexattr,
    .listxattr = host_listxattr,
    .read_at = host_read,
    .write_at = host_write,
    .append = host_append,
    .truncate = host_truncate,
    .lock = host_lock,
    .readlink = host_readlink,
    .list = host_list,
    .make = host_make,
    .make_socket = host_make_socket,
    .symlink = host_symlink,
    .link = host_link,
    .clone = host_clone,
    .rename = host_rename,
    .remove = host_remove,
    .open = host_open,
    .create = host_create,
    .host_path = host_host_path,
    .materialize = host_materialize,
    .release = host_release,
    .endpoint = host_host_path,
    .path_of_inode = host_path_of_inode,
};
DARWIN_UNGATED(darwin_host_volume)
