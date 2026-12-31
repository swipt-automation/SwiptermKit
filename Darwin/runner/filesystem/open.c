#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/vfd.h"
#include "runner/runtime.h"
#include "runner/sandbox/sandbox.h"
#include "runner/shim.h"
#include "runner/state.h"
#include "runner/system/usb.h"
#include "shared/hold.h"
#include "shared/volume.h"

#include <ctype.h>
#include <db.h>
#include <errno.h>
#include <fcntl.h>
#include <ndbm.h>
#include <nl_types.h>
#include <os/lock.h>
#include <paths.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include <util.h>

enum : uint32_t { UMASK_VALID_BIT = 0x80000000u };

static _Atomic uint32_t cached_umask;

mode_t darwin_current_umask(void) {
    uint32_t val = atomic_load_explicit(&cached_umask, memory_order_acquire);
    if ((val & UMASK_VALID_BIT) != 0) {
        return (mode_t)(val & ACCESSPERMS);
    }
    darwin_mutex_lock(&darwin_locks.fd);
    val = atomic_load_explicit(&cached_umask, memory_order_relaxed);
    if ((val & UMASK_VALID_BIT) == 0) {
        mode_t mask = (umask)(0);
        (umask)(mask);
        val = (uint32_t)(mask & ACCESSPERMS) | UMASK_VALID_BIT;
        atomic_store_explicit(&cached_umask, val, memory_order_release);
    }
    darwin_mutex_unlock(&darwin_locks.fd);
    return (mode_t)(val & ACCESSPERMS);
}

mode_t shim_umask(mode_t mask) {
    darwin_mutex_lock(&darwin_locks.fd);
    mode_t prev = (umask)(mask);
    atomic_store_explicit(&cached_umask, (uint32_t)(mask & ACCESSPERMS) | UMASK_VALID_BIT, memory_order_release);
    darwin_mutex_unlock(&darwin_locks.fd);
    return prev;
}
DARWIN_SHIM(umask)

static int create_file(darwin_node *node, int flags, mode_t mode, const darwin_protection *protection) {
    if (!darwin_node_permits_create(node, S_IFREG)) {
        return -1;
    }
    darwin_attr attr = darwin_node_new_attr(node, S_IFREG | (mode & ALLPERMS));
    int fd = darwin_node_ops(node)->create(node, flags, &attr, protection);
    if (fd >= 0) {
        darwin_quarantine_created(fd);
    }
    return fd;
}

static int open_existing(const darwin_node *node, int flags, const darwin_protection *protection) {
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
    if ((darwin_cred_current()->uid != 0 || (wanted & X_OK) != 0) && darwin_node_access(node, wanted, true) != 0) {
        return -1;
    }
    if (writing && !darwin_sandbox_permits("file-write-data", node, info->st_mode)) {
        return -1;
    }
    if (node->mount->options.fd_directory == DARWIN_FD_DIR_PROCESS && strcmp(node->rel, node->mount->leaf) != 0) {
        int fd = atoi(node->rel);
        int status = shim_fcntl(fd, F_GETFL);
        if (status < 0) {
            return -1;
        }
        if ((status & O_ACCMODE) != O_RDWR && (status & O_ACCMODE) != access_mode) {
            errno = EACCES;
            return -1;
        }
        return shim_fcntl(fd, (flags & O_CLOEXEC) != 0 ? F_DUPFD_CLOEXEC : F_DUPFD, 0);
    }
    int serial;
    if (!darwin_serial_open(info, &serial)) {
        return -1;
    }
#ifdef DARWIN_WORKER
    int terminal;
    if (terminal_open(node->guest, flags, &terminal)) {
        darwin_serial_opened(serial);
        return terminal;
    }
#endif
    int fd = darwin_node_ops(node)->open(node, flags, protection);
    darwin_serial_opened(serial);
    return fd;
}

static int open_guest(int dirfd, const char *path, int flags, mode_t mode, const darwin_protection *protection) {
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
        bool existed = node.exists;
        int fd = existed ? open_existing(&node, flags, protection) : create_file(&node, flags, mode, protection);
        if (fd >= 0 || !create_or_open || errno != (existed ? ENOENT : EEXIST)) {
            return fd;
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
    return open_guest(AT_FDCWD, path, flags, mode, &(darwin_protection){protection_class, dpflags});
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

int darwin_stream_open(const char *path, const char *mode) {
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

#ifndef DARWIN_WORKER
typedef struct vfd_stream {
    struct vfd_stream *next;
    FILE *stream;
    int fd;
} vfd_stream;

static os_unfair_lock vfd_stream_lock = OS_UNFAIR_LOCK_INIT;
static vfd_stream *vfd_streams;

static vfd_stream *vfd_stream_find(FILE *stream) {
    darwin_unfair_lock(&vfd_stream_lock);
    vfd_stream *cur = vfd_streams;
    while (cur && cur->stream != stream) {
        cur = cur->next;
    }
    darwin_unfair_unlock(&vfd_stream_lock);
    return cur;
}

static int vfd_sread(void *cookie, char *buf, int len) {
    vfd_stream *vs = cookie;
    return darwin_vfd_is_virtual(vs->fd) ? (int)darwin_vfd_read(vs->fd, buf, (size_t)len)
                                         : (int)(read)(vs->fd, buf, (size_t)len);
}

static int vfd_swrite(void *cookie, const char *buf, int len) {
    vfd_stream *vs = cookie;
    return darwin_vfd_is_virtual(vs->fd) ? (int)darwin_vfd_write(vs->fd, buf, (size_t)len)
                                         : (int)(write)(vs->fd, buf, (size_t)len);
}

static fpos_t vfd_sseek(void *cookie, fpos_t off, int whence) {
    vfd_stream *vs = cookie;
    return darwin_vfd_is_virtual(vs->fd) ? (fpos_t)darwin_vfd_lseek(vs->fd, (off_t)off, whence)
                                         : (fpos_t)(lseek)(vs->fd, (off_t)off, whence);
}

static int vfd_sclose(void *cookie) {
    vfd_stream *vs = cookie;
    int fd = vs->fd;
    darwin_unfair_lock(&vfd_stream_lock);
    vfd_stream **link = &vfd_streams;
    while (*link) {
        if (*link == vs) {
            *link = vs->next;
            break;
        }
        link = &(*link)->next;
    }
    darwin_unfair_unlock(&vfd_stream_lock);
    free(vs);
    return shim_close(fd);
}

static FILE *vfd_fdopen_runner(int fd, const char *mode) {
    int status = darwin_vfd_get_status_flags(fd);
    if (status < 0) {
        errno = EBADF;
        return nullptr;
    }
    bool want_r = *mode == 'r' || strchr(mode, '+') != nullptr;
    bool want_w = *mode == 'w' || *mode == 'a' || strchr(mode, '+') != nullptr;
    int acc = status & O_ACCMODE;
    if ((want_r && acc == O_WRONLY) || (want_w && acc == O_RDONLY)) {
        errno = EINVAL;
        return nullptr;
    }
    if (*mode == 'a' && (status & O_APPEND) == 0) {
        darwin_vfd_fcntl(fd, F_SETFL, status | O_APPEND);
    }
    vfd_stream *vs = calloc(1, sizeof(*vs));
    if (!vs) {
        errno = ENOMEM;
        return nullptr;
    }
    vs->fd = fd;
    FILE *stream = funopen(vs, want_r ? vfd_sread : nullptr, want_w ? vfd_swrite : nullptr, vfd_sseek, vfd_sclose);
    if (!stream) {
        free(vs);
        return nullptr;
    }
    vs->stream = stream;
    darwin_unfair_lock(&vfd_stream_lock);
    vs->next = vfd_streams;
    vfd_streams = vs;
    darwin_unfair_unlock(&vfd_stream_lock);
    return stream;
}

FILE *darwin_fdopen(int fd, const char *mode) {
    if (darwin_vfd_is_virtual(fd)) {
        return vfd_fdopen_runner(fd, mode);
    }
    return fdopen(fd, mode);
}

static FILE *shim_fdopen(int fd, const char *mode) {
    return darwin_fdopen(fd, mode);
}
DARWIN_SHIM(fdopen)

int darwin_fileno(FILE *stream) {
    const vfd_stream *virtual = vfd_stream_find(stream);
    return virtual != nullptr ? virtual->fd : fileno(stream);
}

static int shim_fileno(FILE *stream) {
    return darwin_fileno(stream);
}
DARWIN_SHIM(fileno)

#else
FILE *darwin_fdopen(int fd, const char *mode) {
    return fdopen(fd, mode);
}

int darwin_fileno(FILE *stream) {
    return fileno(stream);
}
#endif

static FILE *stream_from_fd(int fd, const char *mode) {
    if (fd < 0) {
        return nullptr;
    }
    FILE *stream = darwin_fdopen(fd, mode);
    if (stream == nullptr) {
        darwin_close_keep_errno(fd);
    }
    return stream;
}

FILE *shim_fopen(const char *path, const char *mode) {
    return stream_from_fd(darwin_stream_open(path, mode), mode);
}
DARWIN_SHIM(fopen)

FILE *shim_freopen(const char *path, const char *mode, FILE *stream) {
    if (path == nullptr) {
        return freopen(nullptr, mode, stream);
    }
    fflush(stream);
    int target = darwin_fileno(stream);
    int fd = darwin_stream_open(path, mode);
    if (fd < 0 || shim_dup2(fd, target) < 0 || (strchr(mode, 'e') && shim_fcntl(target, F_SETFD, FD_CLOEXEC) < 0)) {
        int saved = errno;
        if (fd >= 0) {
            shim_close(fd);
        }
        fclose(stream);
        errno = saved;
        return nullptr;
    }
    if (fd != target) {
        shim_close(fd);
    }
#ifndef DARWIN_WORKER
    if (vfd_stream_find(stream) != nullptr) {
        bool want_r = *mode == 'r' || strchr(mode, '+') != nullptr;
        bool want_w = *mode == 'w' || *mode == 'a' || strchr(mode, '+') != nullptr;
        stream->_flags &= (short)~(__SRD | __SWR | __SRW | __SEOF | __SERR | __SAPP);
        stream->_flags |= (short)((want_r && want_w) ? __SRW : (want_w ? __SWR : __SRD));
        if (*mode == 'a') {
            stream->_flags |= __SAPP;
        }
        stream->_read = want_r ? vfd_sread : nullptr;
        stream->_write = want_w ? vfd_swrite : nullptr;
        stream->_r = 0;
        stream->_w = 0;
        stream->_p = stream->_bf._base;
        return stream;
    }
    if (darwin_vfd_is_virtual(target)) {
        if (stream == __stdinp || stream == __stdoutp || stream == __stderrp) {
            clearerr(stream);
            return stream;
        }
        stream->_file = -1;
        fclose(stream);
        return vfd_fdopen_runner(target, mode);
    }
#endif
    char access[3] = {*mode, strchr(mode, '+') ? '+' : '\0'};
    return freopen(nullptr, access, stream);
}
DARWIN_SHIM(freopen)

// MARK: - Databases and catalogs

// Host code works on the file as long as the database is open.
typedef struct open_database {
    struct open_database *next;
    DB *database;
    int (*close_database)(DB *database);
    bool writable;
    darwin_node node;
} open_database;

static open_database *databases;

static void database_free(open_database *entry) {
    int saved = errno;
    darwin_node_release(&entry->node);
    free(entry);
    errno = saved;
}

static int database_close(DB *database) {
    darwin_mutex_lock(&darwin_locks.databases);
    open_database **link = &databases;
    while ((*link)->database != database) {
        link = &(*link)->next;
    }
    open_database *entry = *link;
    *link = entry->next;
    darwin_mutex_unlock(&darwin_locks.databases);
    int result = entry->close_database(database);
    darwin_node_ops(&entry->node)->release(&entry->node, entry->writable);
    database_free(entry);
    return result;
}

DB *shim_dbopen(const char *path, int flags, int mode, DBTYPE type, const void *information) {
    if (path == nullptr) {
        return dbopen(nullptr, flags, mode, type, information);
    }
    open_database *entry = calloc(1, sizeof(*entry));
    if (entry == nullptr) {
        return nullptr;
    }
    darwin_node *node = &entry->node;
    if (!darwin_node_resolve_at(AT_FDCWD, path, true, node)) {
        database_free(entry);
        return nullptr;
    }
    bool creating = (flags & O_CREAT) != 0 && !node->exists;
    entry->writable = (flags & O_ACCMODE) != O_RDONLY;
    bool permitted = creating ? darwin_node_permits_create(node, S_IFREG)
                              : darwin_node_permits(node, entry->writable ? DARWIN_ACCESS_WRITE : DARWIN_ACCESS_READ) &&
                                    darwin_node_access(node, entry->writable ? R_OK | W_OK : R_OK, true) == 0;
    const darwin_volume_ops *ops = darwin_node_ops(node);
    if (permitted && creating) {
        darwin_attr attr = darwin_node_new_attr(node, S_IFREG | ((mode_t)mode & ACCESSPERMS));
        permitted = ops->make(node, &attr) == 0;
    }
    char host[PATH_MAX];
    if (!permitted || ops->materialize(node, entry->writable, host) != 0) {
        database_free(entry);
        return nullptr;
    }
    DB *database = dbopen(host, flags & ~(O_CREAT | O_EXCL), 0, type, information);
    if (database == nullptr) {
        ops->release(node, entry->writable);
        database_free(entry);
        return nullptr;
    }
    entry->database = database;
    entry->close_database = database->close;
    database->close = database_close;
    darwin_mutex_lock(&darwin_locks.databases);
    entry->next = databases;
    databases = entry;
    darwin_mutex_unlock(&darwin_locks.databases);
    return database;
}
DARWIN_SHIM(dbopen)

#ifdef DARWIN_WORKER
void darwin_databases_restored(void) {
    databases = nullptr;
}
#endif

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
    if (!darwin_node_resolve_at(AT_FDCWD, name, true, &node) || !node.exists ||
        darwin_node_access(&node, R_OK, true) != 0) {
        return (nl_catd)-1;
    }
    char host[PATH_MAX];
    const darwin_volume_ops *ops = darwin_node_ops(&node);
    if (ops->materialize(&node, false, host) != 0) {
        return (nl_catd)-1;
    }
    nl_catd catalog = catopen(host, flags);
    ops->release(&node, false);
    return catalog;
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
