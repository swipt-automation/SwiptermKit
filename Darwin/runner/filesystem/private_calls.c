// Calls that no public header has, or that only few programs make, in terms of the usual ones.
#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/shim.h"
#include "shared/fs_client.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define OPEN_MODE(flags, last)                                                                                         \
    ({                                                                                                                 \
        mode_t mode_ = 0;                                                                                              \
        if (((flags) & O_CREAT) != 0) {                                                                                \
            va_list arguments_;                                                                                        \
            va_start(arguments_, last);                                                                                \
            mode_ = (mode_t)va_arg(arguments_, int);                                                                   \
            va_end(arguments_);                                                                                        \
        }                                                                                                              \
        mode_;                                                                                                         \
    })

// MARK: - Protected files

int darwin_fd_protect(int fd, int protection_class, int protection_flags) {
    // The other flags open the encrypted content, which takes an entitlement.
    if (protection_flags != 0) {
        errno = EPERM;
        return -1;
    }
    return protection_class <= 0 ? 0 : shim_fcntl(fd, F_SETPROTECTIONCLASS, protection_class) < 0 ? -1 : 0;
}

static int open_protected(int dirfd, const char *path, int flags, mode_t mode, int protection_class,
                          int protection_flags) {
    int fd = darwin_open_at(dirfd, path, flags, mode);
    // The class is for a file that the call makes.
    if (fd >= 0 && darwin_fd_protect(fd, (flags & O_CREAT) != 0 ? protection_class : 0, protection_flags) != 0) {
        darwin_close_keep_errno(fd);
        return -1;
    }
    return fd;
}

static int shim_openat_dprotected_np(int dirfd, const char *path, int flags, int protection_class, int protection_flags,
                                     ...) {
    return open_protected(dirfd, path, flags, OPEN_MODE(flags, protection_flags), protection_class, protection_flags);
}
DARWIN_SHIM(openat_dprotected_np)

static int shim_openat_authenticated_np(int dirfd, const char *path, int flags, int authority) {
    if ((flags & O_CREAT) != 0) {
        errno = EINVAL;
        return -1;
    }
    return authority != AUTH_OPEN_NOAUTHFD && shim_fcntl(authority, F_GETFD) < 0
               ? -1
               : darwin_open_at(dirfd, path, flags, 0);
}
DARWIN_SHIM(openat_authenticated_np)

static int shim_openbyid_np(fsid_t *fsid, fsobj_id_t *object, int flags) {
    char path[DARWIN_PATH_MAX];
    if (darwin_cred_current()->uid != 0) {
        errno = EPERM;
        return -1;
    }
    return shim_fsgetpath(path, sizeof(path), fsid, (uint64_t)object->fid_generation << 32 | object->fid_objno) < 0
               ? -1
               : darwin_open_at(AT_FDCWD, path, flags & ~O_CREAT, 0);
}
DARWIN_SHIM(openbyid_np)

// MARK: - Guarded descriptors, whose guard is only a check

static int guarded_flags(int flags) {
    if ((flags & O_CLOEXEC) == 0) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

static int shim_guarded_open_np(const char *path, const void *, unsigned, int flags, ...) {
    return guarded_flags(flags) != 0 ? -1 : darwin_open_at(AT_FDCWD, path, flags, OPEN_MODE(flags, flags));
}
DARWIN_SHIM(guarded_open_np)

static int shim_guarded_open_dprotected_np(const char *path, const void *, unsigned, int flags, int protection_class,
                                           int protection_flags, ...) {
    return guarded_flags(flags) != 0 ? -1
                                     : open_protected(AT_FDCWD, path, flags, OPEN_MODE(flags, protection_flags),
                                                      protection_class, protection_flags);
}
DARWIN_SHIM(guarded_open_dprotected_np)

static int shim_guarded_kqueue_np(const void *, unsigned) {
    int fd = shim_kqueue();
    if (fd >= 0) {
        shim_fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    return fd;
}
DARWIN_SHIM(guarded_kqueue_np)

static int shim_guarded_close_np(int fd, const void *) {
    return shim_close(fd);
}
DARWIN_SHIM(guarded_close_np)

// A descriptor with a guard closes on exec, and one that loses it gets the flags that the caller asks for.
static int shim_change_fdguard_np(int fd, const void *, unsigned, const void *guard, unsigned, int *fd_flags) {
    int before = shim_fcntl(fd, F_GETFD);
    if (before < 0 || shim_fcntl(fd, F_SETFD,
                                 guard != nullptr      ? FD_CLOEXEC
                                 : fd_flags != nullptr ? *fd_flags
                                                       : before) < 0) {
        return -1;
    }
    if (fd_flags != nullptr) {
        *fd_flags = before;
    }
    return 0;
}
DARWIN_SHIM(change_fdguard_np)

// MARK: - Writing volumes to disk

static void shim_sync(void) {
    int saved = errno;
    fs_client *client = nullptr;
    while ((client = fs_client_next(client)) != nullptr) {
        if (fs_client_ready(client)) {
            fs_client_sync(client, false);
        }
    }
    sync();
    errno = saved;
}
DARWIN_SHIM(sync)

static int shim_sync_volume_np(const char *path, int flags) {
    DARWIN_NODE(node);
    if (!darwin_node_lookup(AT_FDCWD, path, true, DARWIN_ACCESS_READ, &node)) {
        return -1;
    }
    if (!node.exists) {
        errno = ENOENT;
        return -1;
    }
    char host[PATH_MAX];
    if (darwin_node_ops(&node)->host_files) {
        return darwin_node_ops(&node)->host_path(&node, host) == 0 ? sync_volume_np(host, flags) : -1;
    }
    int error = -fs_client_sync(node.mount->options.image, (flags & SYNC_VOLUME_FULLSYNC) != 0);
    return error == 0 ? 0 : shim_fail(error);
}
DARWIN_SHIM(sync_volume_np)

static int shim_fsync_volume_np(int fd, int flags) {
    return darwin_vfd_is_virtual(fd) ? darwin_vfd_sync_volume(fd, (flags & SYNC_VOLUME_FULLSYNC) != 0)
           : darwin_fd_visible(fd)   ? fsync_volume_np(fd, flags)
                                     : -1;
}
DARWIN_SHIM(fsync_volume_np)

// MARK: - Variants with more arguments

static int shim_statfs_ext(const char *path, struct statfs *info, int) {
    return shim_statfs(path, info);
}
DARWIN_SHIM(statfs_ext)

static int shim_fstatfs_ext(int fd, struct statfs *info, int) {
    return darwin_fd_statfs(fd, info);
}
DARWIN_SHIM(fstatfs_ext)

static ssize_t shim_fsgetpath_ext(char *buffer, size_t size, fsid_t *fsid, uint64_t object, uint32_t) {
    return shim_fsgetpath(buffer, size, fsid, object);
}
DARWIN_SHIM(fsgetpath_ext)

static int shim_rename_ext(const char *from, const char *to, unsigned flags) {
    return shim_renamex_np(from, to, flags);
}
DARWIN_SHIM(rename_ext)

static DIR *shim___opendir2(const char *path, int) {
    return shim_opendir(path);
}
DARWIN_SHIM(__opendir2)

// Their other arguments name a second root for files, which containers do not have.
static int shim_open_with_subsystem(const char *path, int flags) {
    return darwin_open_at(AT_FDCWD, path, flags & ~O_CREAT, 0);
}
DARWIN_SHIM(open_with_subsystem)

static int shim_stat_with_subsystem(const char *path, struct stat *info) {
    return shim_stat(path, info);
}
DARWIN_SHIM(stat_with_subsystem)

// Also returns the first directory that it made, for the caller to free.
static int shim__mkpath_np(const char *path, mode_t mode, const char **first) {
    char *made = nullptr;
    if (first != nullptr) {
        *first = nullptr;
        made = strdup(path);
        if (made == nullptr) {
            return ENOMEM;
        }
        for (char *end = made; *end != '\0';) {
            end += strspn(end, "/");
            end += strcspn(end, "/");
            char separator = *end;
            struct stat info;
            *end = '\0';
            if (shim_stat(made, &info) != 0) {
                break;
            }
            *end = separator;
            if (separator == '\0') {
                free(made);
                made = nullptr;
                break;
            }
        }
    }
    int error = shim_mkpath_np(path, mode);
    if (error != 0) {
        free(made);
    } else if (first != nullptr) {
        *first = made;
    }
    return error;
}
DARWIN_SHIM(_mkpath_np)

// MARK: - Calls that macOS refuses

// Without the entitlement for them, which only its own services have.
static int not_permitted(void) {
    return shim_fail(EPERM);
}
DARWIN_SHIM_AS(fs_snapshot_create, not_permitted)
DARWIN_SHIM_AS(fs_snapshot_delete, not_permitted)
DARWIN_SHIM_AS(fs_snapshot_list, not_permitted)
DARWIN_SHIM_AS(fs_snapshot_mount, not_permitted)
DARWIN_SHIM_AS(fs_snapshot_rename, not_permitted)
DARWIN_SHIM_AS(fs_snapshot_revert, not_permitted)
DARWIN_SHIM_AS(fs_snapshot_root, not_permitted)

// APFS has no exchangedata and getdirentriesattr, and the volumes do not claim VOL_CAP_INT_SEARCHFS.
static int not_supported(void) {
    return shim_fail(ENOTSUP);
}
DARWIN_SHIM_AS(exchangedata, not_supported)
DARWIN_SHIM_AS(searchfs, not_supported)
DARWIN_SHIM_AS(getdirentriesattr, not_supported)
