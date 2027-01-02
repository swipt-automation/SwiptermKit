#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/vfd.h"
#include "runner/kernel.h"
#include "runner/runtime.h"
#include "runner/sandbox/sandbox.h"
#include "runner/shim.h"
#include "runner/system/usb.h"
#include "shared/allocation.h"
#include "shared/copy.h"
#include "shared/lock.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <os/lock.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

enum : uint32_t { UMASK_VALID_BIT = 0x80000000u };

static _Atomic uint32_t cached_umask;

mode_t darwin_current_umask(void) {
    uint32_t val = atomic_load_explicit(&cached_umask, memory_order_acquire);
    if ((val & UMASK_VALID_BIT) != 0) {
        return (mode_t)(val & ACCESSPERMS);
    }
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    val = atomic_load_explicit(&cached_umask, memory_order_relaxed);
    if ((val & UMASK_VALID_BIT) == 0) {
        mode_t mask = (umask)(0);
        (umask)(mask);
        val = (uint32_t)(mask & ACCESSPERMS) | UMASK_VALID_BIT;
        atomic_store_explicit(&cached_umask, val, memory_order_release);
    }
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    return (mode_t)(val & ACCESSPERMS);
}

mode_t shim_umask(mode_t mask) {
    os_unfair_lock_lock(&darwin_kernel_locks.fd);
    mode_t prev = (umask)(mask);
    atomic_store_explicit(&cached_umask, (uint32_t)(mask & ACCESSPERMS) | UMASK_VALID_BIT, memory_order_release);
    os_unfair_lock_unlock(&darwin_kernel_locks.fd);
    return prev;
}
DARWIN_CALL(umask)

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
            char first;
            if (!copyin(path, &first, sizeof(first))) {
                return -1;
            }
            if (first == '/' || !darwin_node_resolve_at(dirfd, ".", true, &base) ||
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
DARWIN_ENTRY(darwin_open_at)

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
DARWIN_CALL(open_dprotected_np)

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
DARWIN_CALL_CANCELABLE(openat)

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
DARWIN_CALL_CANCELABLE(open)

int shim_creat(const char *path, mode_t mode) {
    return darwin_open_at(AT_FDCWD, path, O_WRONLY | O_CREAT | O_TRUNC, mode);
}
DARWIN_CALL_CANCELABLE(creat)

// MARK: - Shared memory

static bool shm_name(const char *given, char path[32]) {
    char name[DARWIN_PATH_MAX];
    if (!copyin_string(given, name, sizeof(name))) {
        return false;
    }
    struct timespec boot = darwin_runtime.registry->boot_time;
    uint64_t container = (uint64_t)boot.tv_sec << 32 | (uint64_t)boot.tv_nsec;
    snprintf(path, 32, "/swipterm.%016llx", (unsigned long long)(path_inode(name) ^ container));
    return true;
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
    return shm_name(name, path) ? darwin_fd_created(shm_open(path, flags, mode)) : -1;
}
DARWIN_CALL(shm_open)

int shim_shm_unlink(const char *name) {
    char path[32];
    return shm_name(name, path) ? shm_unlink(path) : -1;
}
DARWIN_CALL(shm_unlink)
