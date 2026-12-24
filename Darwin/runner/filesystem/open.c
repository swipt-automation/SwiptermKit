#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/descriptors.h"
#include "runner/runtime.h"
#include "runner/sandbox/sandbox.h"
#include "runner/shim.h"
#include "runner/state.h"
#include "runner/system/usb.h"
#include "shared/files.h"
#include "shared/metadata.h"

#include <ctype.h>
#include <db.h>
#include <errno.h>
#include <fcntl.h>
#include <ndbm.h>
#include <nl_types.h>
#include <paths.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include <util.h>

static const int guest_only_flags = O_RESOLVE_BENEATH | O_NOFOLLOW | O_NOFOLLOW_ANY | O_CREAT | O_EXCL;

typedef struct {
    int protection_class;
    int flags;
} protection_options;

static int open_location(darwin_at at, int flags, mode_t mode, const protection_options *protection) {
    if (protection) {
        return openat_dprotected_np(at.fd, at.name, flags, protection->protection_class, protection->flags, mode);
    }
    return openat(at.fd, at.name, flags, mode);
}

static int create_file(const darwin_node *node, int flags, mode_t mode, const protection_options *protection) {
    darwin_at at = darwin_node_location(node);
    int fd = -1;
    if (darwin_node_permits_create(node, S_IFREG)) {
        fd = open_location(at, (flags & ~guest_only_flags) | O_CREAT | O_EXCL | O_NOFOLLOW_ANY,
                           darwin_meta_host_mode(mode), protection);
    }
    struct stat info;
    if (fd < 0) {
        if ((flags & O_EXCL) != 0 && errno != EEXIST) {
            int saved = errno;
            errno = fstatat(at.fd, at.name, &info, AT_SYMLINK_NOFOLLOW) == 0 ? EEXIST : saved;
        }
        return -1;
    }
    if (fstat(fd, &info) == 0) {
        darwin_attr attr = {
            .uid = darwin_cred_current()->uid,
            .gid = node->parent.gid,
            .mode = S_IFREG | (mode & ALLPERMS & (info.st_mode | S_ISUID | S_ISGID | S_ISVTX)),
        };
        darwin_meta_set(node->mount, fd, node->rel, &info, &attr);
    }
    darwin_quarantine_created(fd);
    return fd;
}

static int open_existing(const darwin_node *node, int flags, const protection_options *protection, bool *created) {
    if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
        errno = EEXIST;
        return -1;
    }
    const struct stat *info = &node->host;
    if (S_ISLNK(info->st_mode) && (flags & O_SYMLINK) == 0) {
        errno = ELOOP;
        return -1;
    }
    if ((flags & O_DIRECTORY) != 0 && !S_ISDIR(info->st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    int access_mode = flags & O_ACCMODE;
    bool writing = access_mode != O_RDONLY || (flags & O_TRUNC) != 0;
    if (writing && S_ISDIR(info->st_mode)) {
        errno = EISDIR;
        return -1;
    }
    if (writing && (node->mount->options.flags & MNT_RDONLY) != 0) {
        errno = EROFS;
        return -1;
    }
    // O_EXEC and O_SEARCH (O_EXEC | O_DIRECTORY) need only execute or search permission.
    int wanted = (flags & O_EXEC) != 0
                     ? X_OK
                     : (access_mode == O_RDONLY || access_mode == O_RDWR ? R_OK : 0) | (writing ? W_OK : 0);
    const darwin_cred *cred = darwin_cred_current();
    if (cred->uid != 0 || (wanted & X_OK) != 0) {
        darwin_attr attr;
        darwin_node_attr(node, &attr);
        if (!darwin_cred_permits(cred, &attr, wanted, true)) {
            errno = EACCES;
            return -1;
        }
    }
    if (writing && !darwin_sandbox_permits("file-write-data", node, info->st_mode)) {
        return -1;
    }
    if (node->mount->options.fd_directory == DARWIN_FD_DIR_PROCESS && strcmp(node->rel, node->mount->leaf) != 0) {
        int fd = atoi(node->rel);
        int status = fcntl(fd, F_GETFL);
        if (status < 0) {
            return -1;
        }
        if ((status & O_ACCMODE) != O_RDWR && (status & O_ACCMODE) != access_mode) {
            errno = EACCES;
            return -1;
        }
        *created = true;
        return darwin_fd_created_from(fcntl(fd, flags & O_CLOEXEC ? F_DUPFD_CLOEXEC : F_DUPFD, 0), fd, true);
    }
    int serial;
    if (!darwin_serial_open(info, &serial)) {
        return -1;
    }
#ifdef DARWIN_WORKER
    int terminal;
    if (terminal_open(node->guest, flags, &terminal)) {
        darwin_serial_opened(serial);
        *created = true;
        return terminal;
    }
#endif
    int host_flags = flags & ~(guest_only_flags | O_EXEC);
    if ((flags & O_SYMLINK) == 0) {
        host_flags |= O_NOFOLLOW_ANY;
    }
    darwin_at at = darwin_node_location(node);
    int fd = open_location(at, host_flags, 0, protection);
    darwin_serial_opened(serial);
    return fd;
}

static int open_guest(int dirfd, const char *path, int flags, mode_t mode, const protection_options *protection) {
    bool create_or_open = (flags & (O_CREAT | O_EXCL)) == O_CREAT;
    for (;;) {
        DARWIN_NODE(node);
        if (!darwin_node_resolve_open_at(dirfd, path, flags, &node)) {
            return -1;
        }
        if ((flags & O_RESOLVE_BENEATH) != 0) {
            DARWIN_NODE(base);
            if (path[0] == '/' || !darwin_node_resolve_at(dirfd, ".", true, &base) ||
                !path_within(node.guest, base.guest, strlen(base.guest))) {
                errno = ENOTCAPABLE;
                return -1;
            }
        }
        if (!node.exists && (flags & O_CREAT) == 0) {
            errno = ENOENT;
            return -1;
        }
        bool created = false;
        int fd = node.exists ? open_existing(&node, flags, protection, &created)
                             : create_file(&node, flags, mode, protection);
        if (fd >= 0 || !create_or_open || errno != (node.exists ? ENOENT : EEXIST)) {
            return created ? fd : darwin_fd_created(fd);
        }
    }
}

int darwin_open_at(int dirfd, const char *path, int flags, mode_t mode) {
    return open_guest(dirfd, path, flags, mode, nullptr);
}

static int shim_open_dprotected_np(const char *path, int flags, int protection_class, int dpflags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, dpflags);
        mode = (mode_t)va_arg(args, int);
        va_end(args);
    }
    return open_guest(AT_FDCWD, path, flags, mode, &(protection_options){protection_class, dpflags});
}
DARWIN_SHIM(open_dprotected_np)

// MARK: - Open and close

int shim_openat(int dirfd, const char *path, int flags, ...) {
    mode_t mode = 0;
    if ((flags & O_CREAT) != 0) {
        va_list arguments;
        va_start(arguments, flags);
        mode = (mode_t)va_arg(arguments, int);
        va_end(arguments);
    }
    return darwin_open_at(dirfd, path, flags, mode);
}
DARWIN_SHIM(openat)

int shim_open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if ((flags & O_CREAT) != 0) {
        va_list arguments;
        va_start(arguments, flags);
        mode = (mode_t)va_arg(arguments, int);
        va_end(arguments);
    }
    return darwin_open_at(AT_FDCWD, path, flags, mode);
}
DARWIN_SHIM(open)

int shim_creat(const char *path, mode_t mode) {
    return darwin_open_at(AT_FDCWD, path, O_WRONLY | O_CREAT | O_TRUNC, mode);
}
DARWIN_SHIM(creat)

int shim_opendev(char *path, int flags, int device_flags, char **real_path) {
    DARWIN_STATIC_BUFFER(opendev_path, PATH_MAX, path);
    if (real_path != nullptr) {
        *real_path = path;
    }
    if (strchr(path, '/') != nullptr) {
        return darwin_open_at(AT_FDCWD, path, flags, 0);
    }
    const char *prefix = (device_flags & OPENDEV_BLCK) != 0 ? "" : "r";
    int fd = -1;
    errno = ENOENT;
    if ((device_flags & OPENDEV_PART) != 0) {
        if (snprintf(opendev_path, PATH_MAX, "%s%s%s", _PATH_DEV, prefix, path) >= PATH_MAX) {
            errno = ENAMETOOLONG;
        } else {
            char *slice;
            while ((slice = strrchr(opendev_path, 's')) != nullptr && slice > opendev_path &&
                   isdigit((unsigned char)slice[-1])) {
                *slice = '\0';
            }
            fd = darwin_open_at(AT_FDCWD, opendev_path, flags, 0);
            if (real_path != nullptr) {
                *real_path = opendev_path;
            }
        }
    }
    if (fd == -1 && errno == ENOENT) {
        if (snprintf(opendev_path, PATH_MAX, "%s%s%s", _PATH_DEV, prefix, path) >= PATH_MAX) {
            errno = ENAMETOOLONG;
        } else {
            fd = darwin_open_at(AT_FDCWD, opendev_path, flags, 0);
            if (real_path != nullptr) {
                *real_path = opendev_path;
            }
        }
    }
    return fd;
}
DARWIN_SHIM(opendev)

// MARK: - Streams

static int stream_open(const char *path, const char *mode) {
    int flags;
    switch (*mode) {
    case 'r':
        flags = O_RDONLY;
        break;
    case 'w':
        flags = O_WRONLY | O_CREAT | O_TRUNC;
        break;
    case 'a':
        flags = O_WRONLY | O_CREAT | O_APPEND;
        break;
    default:
        errno = EINVAL;
        return -1;
    }
    if (strchr(mode, '+') != nullptr) {
        flags = (flags & ~O_ACCMODE) | O_RDWR;
    }
    if (strchr(mode, 'x') != nullptr) {
        flags |= O_EXCL;
    }
    if (strchr(mode, 'e') != nullptr) {
        flags |= O_CLOEXEC;
    }
    return darwin_open_at(AT_FDCWD, path, flags, 0666);
}

static FILE *stream_from_fd(int fd, const char *mode) {
    if (fd < 0) {
        return nullptr;
    }
    FILE *stream = fdopen(fd, mode);
    if (stream == nullptr) {
        darwin_close(fd);
    }
    return stream;
}

FILE *shim_fopen(const char *path, const char *mode) {
    return stream_from_fd(stream_open(path, mode), mode);
}
DARWIN_SHIM(fopen)

FILE *shim_freopen(const char *path, const char *mode, FILE *stream) {
    if (path == nullptr) {
        return freopen(nullptr, mode, stream);
    }
    fflush(stream);
    int target = fileno(stream);
    int fd = stream_open(path, mode);
    if (fd < 0 || dup2(fd, target) < 0 || (strchr(mode, 'e') && fcntl(target, F_SETFD, FD_CLOEXEC) < 0)) {
        int saved = errno;
        if (fd >= 0) {
            close(fd);
        }
        fclose(stream);
        errno = saved;
        return nullptr;
    }
    if (fd != target) {
        close(fd);
    }
    char access[3] = {*mode, strchr(mode, '+') ? '+' : '\0'};
    return freopen(nullptr, access, stream);
}
DARWIN_SHIM(freopen)

// MARK: - Databases and catalogs

DB *shim_dbopen(const char *path, int flags, int mode, DBTYPE type, const void *information) {
    if (path == nullptr) {
        return dbopen(nullptr, flags, mode, type, information);
    }
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at(AT_FDCWD, path, true, &node)) {
        return nullptr;
    }
    bool creating = (flags & O_CREAT) != 0 && !node.exists;
    bool writing = (flags & O_ACCMODE) != O_RDONLY;
    char host[PATH_MAX];
    if (!(creating ? darwin_node_permits_create(&node, S_IFREG)
                   : darwin_node_permits(&node, writing ? DARWIN_ACCESS_WRITE : DARWIN_ACCESS_READ)) ||
        (!creating && darwin_node_access(&node, writing ? R_OK | W_OK : R_OK, true) != 0) ||
        darwin_node_host_path(&node, host) != 0) {
        return nullptr;
    }
    mode_t guest_mode = S_IFREG | ((mode_t)mode & ACCESSPERMS);
    DB *db = dbopen(host, flags, darwin_meta_host_mode(guest_mode), type, information);
    if (db != nullptr && creating) {
        darwin_node_created(&node, guest_mode);
    }
    return db;
}
DARWIN_SHIM(dbopen)

static DBM *shim_dbm_open(const char *name, int flags, mode_t mode) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s" DBM_SUFFIX, name) >= (int)sizeof(path)) {
        errno = ENAMETOOLONG;
        return nullptr;
    }
    HASHINFO info = {.bsize = 4096, .ffactor = 40, .nelem = 1};
    return (DBM *)shim_dbopen(path, flags, mode, DB_HASH, &info);
}
DARWIN_SHIM(dbm_open)

nl_catd shim_catopen(const char *name, int flags) {
    if (strchr(name, '/') == nullptr) {
        return catopen(name, flags);
    }
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!darwin_node_lookup_host(AT_FDCWD, name, true, DARWIN_ACCESS_READ, &node, host) ||
        darwin_node_access(&node, R_OK, true) != 0) {
        return (nl_catd)-1;
    }
    return catopen(host, flags);
}
DARWIN_SHIM(catopen)

// MARK: - Shared memory

static void shm_name(const char *name, char path[32]) {
    struct timespec boot = darwin_runtime.registry->boot_time;
    uint64_t container = (uint64_t)boot.tv_sec << 32 | (uint64_t)boot.tv_nsec;
    snprintf(path, 32, "/swipterm.%016llx", (unsigned long long)(path_inode(name) ^ container));
}

int shim_shm_open(const char *name, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = (mode_t)va_arg(args, int);
        va_end(args);
    }
    char path[32];
    shm_name(name, path);
    return darwin_fd_created(shm_open(path, flags, mode));
}
DARWIN_SHIM(shm_open)

int shim_shm_unlink(const char *name) {
    char path[32];
    shm_name(name, path);
    return shm_unlink(path);
}
DARWIN_SHIM(shm_unlink)
