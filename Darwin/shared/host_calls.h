#pragma once

#include "shared/common.h"

// The functions that host libraries reach files with.
#define DARWIN_HOST_CALL_LIST(X)                                                                                       \
    X(open)                                                                                                            \
    X(openat)                                                                                                          \
    X(open_dprotected_np)                                                                                              \
    X(openat_dprotected_np)                                                                                            \
    X(__open_extended)                                                                                                 \
    X(guarded_open_np)                                                                                                 \
    X(guarded_open_dprotected_np)                                                                                      \
    X(close)                                                                                                           \
    X(guarded_close_np)                                                                                                \
    X(change_fdguard_np)                                                                                               \
    X(dup) X(dup2) X(dup3) X(fcntl) X(ioctl) X(flock) X(read) X(readv) X(pread) X(preadv) X(write) X(writev) X(pwrite) \
        X(pwritev) X(guarded_write_np) X(guarded_pwrite_np) X(guarded_writev_np) X(lseek) X(ftruncate) X(truncate) X(  \
            fsync) X(fdatasync) X(mmap) X(munmap) X(msync) X(sendfile) X(fileport_makeport) X(fileport_makefd) X(stat) \
            X(lstat) X(fstat) X(fstatat) X(__stat64_extended) X(__lstat64_extended) X(__fstat64_extended) X(statfs)    \
                X(fstatfs) X(statfs_ext) X(fstatfs_ext) X(getfsstat) X(pathconf) X(fpathconf) X(getattrlist) X(        \
                    getattrlistat) X(fgetattrlist) X(getattrlistbulk) X(setattrlist) X(setattrlistat) X(fsetattrlist)  \
                    X(fsgetpath) X(access) X(faccessat) X(accessx_np) X(__access_extended) X(chmod) X(fchmod)          \
                        X(fchmodat) X(__chmod_extended) X(__fchmod_extended) X(chown) X(lchown) X(fchown) X(fchownat)  \
                            X(chflags) X(fchflags) X(fchflagsat) X(utimes) X(futimes) X(futimens) X(utimensat)         \
                                X(getxattr) X(fgetxattr) X(setxattr) X(fsetxattr) X(listxattr) X(flistxattr)           \
                                    X(removexattr) X(fremovexattr) X(fsctl) X(ffsctl) X(mkdir)                         \
                                        X(mkdirat) X(__mkdir_extended) X(mkfifo) X(mkfifoat) X(mknod)                  \
                                            X(mknodat) X(symlink) X(symlinkat) X(readlink) X(readlinkat) X(freadlink)  \
                                                X(unlink) X(unlinkat) X(rmdir) X(rename)                               \
                                                    X(renamex_np) X(renameat) X(renameatx_np) X(link) X(linkat) X(     \
                                                        clonefile) X(clonefileat) X(fclonefileat) X(chdir) X(fchdir)   \
                                                        X(__pthread_chdir) X(__pthread_fchdir) X(__getdirentries64)    \
                                                            X(sandbox_extension_issue_file)                            \
                                                                X(sandbox_extension_issue_file_to_process)             \
                                                                    X(sandbox_extension_issue_file_to_process_by_pid)

enum : uint16_t {

#define DARWIN_HOST_CALL_INDEX(name) DARWIN_HOST_CALL_##name,
    DARWIN_HOST_CALL_LIST(DARWIN_HOST_CALL_INDEX)
#undef DARWIN_HOST_CALL_INDEX
        DARWIN_HOST_CALL_COUNT,
    // libsystem_kernel has several functions for some calls.
    DARWIN_HOST_CALL_VARIANTS = 6,
};

extern const char *const darwin_host_call_names[DARWIN_HOST_CALL_COUNT];
// Formats for the names of the functions.
extern const char *const darwin_host_call_variants[DARWIN_HOST_CALL_VARIANTS];
