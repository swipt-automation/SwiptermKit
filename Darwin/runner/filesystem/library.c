#include "runner/filesystem/filesystem.h"

#include "runner/shim.h"

#include <fcntl.h>
#include <limits.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <utime.h>

// Functions of the C library that read or write memory of the program themselves.

// MARK: - Times

int shim_utimensat(int dirfd, const char *path, const struct timespec times[2], int flags) {
    return darwin_set_times_at(dirfd, path, times ? (struct timespec[]){times[0], times[1]} : nullptr, flags);
}
DARWIN_SHIM(utimensat)

static int shim_futimens(int fd, const struct timespec times[2]) {
    return darwin_set_times(fd, times ? (struct timespec[]){times[0], times[1]} : nullptr);
}
DARWIN_SHIM(futimens)

static int shim_lutimes(const char *path, const struct timeval times[2]) {
    struct stat info;
    if (shim_lstat(path, &info) != 0) {
        return -1;
    }
    if (!S_ISLNK(info.st_mode)) {
        return shim_utimes(path, times);
    }
    struct timespec converted[2];
    if (times) {
        TIMEVAL_TO_TIMESPEC(&times[0], &converted[0]);
        TIMEVAL_TO_TIMESPEC(&times[1], &converted[1]);
    }
    return darwin_set_times_at(AT_FDCWD, path, times ? converted : nullptr, AT_SYMLINK_NOFOLLOW);
}
DARWIN_SHIM(lutimes)

static int shim_utime(const char *path, const struct utimbuf *times) {
    return shim_utimes(path,
                       times ? (struct timeval[]){{.tv_sec = times->actime}, {.tv_sec = times->modtime}} : nullptr);
}
DARWIN_SHIM(utime)

// MARK: - Volumes

static void statvfs_from(const struct statfs *source, struct statvfs *info) {
    uint64_t blocks = source->f_blocks;
    uint64_t free_blocks = source->f_bfree;
    uint64_t available = source->f_bavail;
    unsigned long fragment = source->f_bsize;
    while (blocks > UINT_MAX) {
        blocks >>= 1;
        free_blocks >>= 1;
        available >>= 1;
        fragment <<= 1;
    }
    *info = (struct statvfs){
        .f_bsize = source->f_iosize,
        .f_frsize = fragment,
        .f_blocks = (fsblkcnt_t)blocks,
        .f_bfree = (fsblkcnt_t)free_blocks,
        .f_bavail = (fsblkcnt_t)available,
        .f_files = (fsfilcnt_t)(source->f_files > UINT_MAX ? UINT_MAX : source->f_files),
        .f_ffree = (fsfilcnt_t)(source->f_ffree > UINT_MAX ? UINT_MAX : source->f_ffree),
        .f_favail = (fsfilcnt_t)(source->f_ffree > UINT_MAX ? UINT_MAX : source->f_ffree),
        .f_fsid = (unsigned long)source->f_fsid.val[0],
        .f_flag = ((source->f_flags & MNT_RDONLY) != 0 ? ST_RDONLY : 0) |
                  ((source->f_flags & MNT_NOSUID) != 0 ? ST_NOSUID : 0),
        .f_namemax = NAME_MAX,
    };
}

static int shim_statvfs(const char *path, struct statvfs *info) {
    struct statfs source;
    if (shim_statfs(path, &source) != 0) {
        return -1;
    }
    statvfs_from(&source, info);
    return 0;
}
DARWIN_SHIM(statvfs)

static int shim_fstatvfs(int fd, struct statvfs *info) {
    struct statfs source;
    if (darwin_fd_statfs(fd, &source) != 0) {
        return -1;
    }
    statvfs_from(&source, info);
    return 0;
}
DARWIN_SHIM(fstatvfs)

int shim_pipe(int fds[2]) {
    int pair[2];
    if (darwin_pipe(pair) != 0) {
        return -1;
    }
    fds[0] = pair[0];
    fds[1] = pair[1];
    return 0;
}
DARWIN_SHIM(pipe)
