#pragma once

#include "shared/common.h"

#include <TargetConditionals.h>

// The functions that host libraries reach files with, and the one that loads more of these libraries.
#if TARGET_OS_IOS
#define DARWIN_HOST_CALLS_IOS(X) X(fopen) X(fdopen) X(opendir) X(getcwd)
#else
#define DARWIN_HOST_CALLS_IOS(X)
#endif
#define DARWIN_HOST_CALL_LIST(X)                                                                                       \
    DARWIN_HOST_CALLS_IOS(X)                                                                                           \
    X(open)                                                                                                            \
    X(openat)                                                                                                          \
    X(open_dprotected_np)                                                                                              \
    X(__open_extended) X(guarded_open_np) X(guarded_open_dprotected_np) X(close) X(guarded_close_np) X(                \
        change_fdguard_np) X(dup) X(dup2) X(dup3) X(fcntl) X(ioctl) X(flock) X(read) X(readv) X(pread) X(preadv)       \
        X(write) X(writev) X(pwrite) X(pwritev) X(guarded_write_np) X(guarded_pwrite_np) X(guarded_writev_np) X(lseek) \
            X(ftruncate) X(truncate) X(fsync) X(fdatasync) X(mmap) X(munmap) X(msync) X(sendfile) X(fileport_makeport) \
                X(stat) X(lstat) X(fstat) X(fstatat) X(__stat64_extended) X(__lstat64_extended) X(__fstat64_extended)  \
                    X(statfs) X(fstatfs) X(statfs_ext) X(fstatfs_ext) X(getfsstat) X(pathconf) X(fpathconf) X(         \
                        getattrlist) X(getattrlistat) X(fgetattrlist) X(getattrlistbulk) X(setattrlist)                \
                        X(setattrlistat) X(fsetattrlist) X(fsgetpath) X(access) X(faccessat) X(accessx_np) X(          \
                            __access_extended) X(chmod) X(fchmod) X(fchmodat) X(__chmod_extended) X(__fchmod_extended) \
                            X(chown) X(lchown) X(fchown) X(fchownat) X(chflags) X(fchflags) X(fchflagsat)              \
                                X(utimes) X(futimes) X(futimens) X(utimensat) X(getxattr) X(fgetxattr) X(setxattr)     \
                                    X(fsetxattr) X(listxattr) X(flistxattr) X(removexattr) X(fremovexattr) X(fsctl) X( \
                                        ffsctl) X(mkdir) X(mkdirat) X(__mkdir_extended) X(mkfifo) X(mkfifoat) X(mknod) \
                                        X(mknodat) X(symlink) X(symlinkat) X(readlink) X(readlinkat) X(freadlink)      \
                                            X(unlink) X(unlinkat) X(rmdir) X(rename)                                   \
                                                X(renamex_np) X(renameat) X(renameatx_np) X(link)                      \
                                                    X(linkat) X(clonefile) X(clonefileat) X(fclonefileat) X(chdir)     \
                                                        X(fchdir) X(__pthread_chdir) X(__pthread_fchdir)               \
                                                            X(__getdirentries64) X(sandbox_extension_issue_file)       \
                                                                X(sandbox_extension_issue_file_to_process)             \
                                                                    X(sandbox_extension_issue_file_to_process_by_pid)  \
                                                                        X(dlopen) X(dlerror)

enum : uint16_t {

#define DARWIN_HOST_CALL_INDEX(name) DARWIN_HOST_CALL_##name,
    DARWIN_HOST_CALL_LIST(DARWIN_HOST_CALL_INDEX)
#undef DARWIN_HOST_CALL_INDEX
        DARWIN_HOST_CALL_COUNT,
    // libsystem_kernel has several functions for some calls.
    DARWIN_HOST_CALL_VARIANTS = 6,
    DARWIN_HOST_FUNCTIONS = DARWIN_HOST_CALL_COUNT * DARWIN_HOST_CALL_VARIANTS,
};

extern const char *const darwin_host_call_names[DARWIN_HOST_CALL_COUNT];
// Formats for the names of the functions.
extern const char *const darwin_host_call_variants[DARWIN_HOST_CALL_VARIANTS];

// Where the libraries of the dyld shared cache keep the addresses of these functions. The server of a container leaves
// it in the run directory. A function is `call * DARWIN_HOST_CALL_VARIANTS + variant`, and everything is relative to
// the start of the cache.
#define DARWIN_HOST_TABLE_NAME "host-calls"

typedef struct {
    // In units of a pointer, from the start of the page.
    uint16_t offset;
    uint16_t function;
    bool authenticated;
    bool address_diversity;
    uint16_t discriminator;
} darwin_host_slot;

typedef struct {
    uint32_t number;
    uint32_t first_slot;
} darwin_host_page;

typedef struct {
    uint32_t path;
    uint32_t first_page;
    uint32_t first_dependency;
} darwin_host_image;

// Followed by the images in the order of their paths, the pages, the slots and the dependencies, which are indices of
// images. Images and pages end with one that only has the ends of the last.
typedef struct {
    uint32_t image_count;
    uint32_t page_count;
    uint32_t slot_count;
    uint32_t dependency_count;
    // 0 for what the cache does not have.
    uint64_t functions[DARWIN_HOST_FUNCTIONS];
} darwin_host_table;

// The pages before those of the first image belong to all of them.
static inline const darwin_host_image *darwin_host_table_images(const darwin_host_table *table) {
    return (const darwin_host_image *)(table + 1);
}

static inline const darwin_host_page *darwin_host_table_pages(const darwin_host_table *table) {
    return (const darwin_host_page *)(darwin_host_table_images(table) + table->image_count + 1);
}

static inline const darwin_host_slot *darwin_host_table_slots(const darwin_host_table *table) {
    return (const darwin_host_slot *)(darwin_host_table_pages(table) + table->page_count + 1);
}

static inline const uint16_t *darwin_host_table_dependencies(const darwin_host_table *table) {
    return (const uint16_t *)(darwin_host_table_slots(table) + table->slot_count);
}

// Returns -1 for a path that the cache does not have.
int darwin_host_table_find(const darwin_host_table *table, const char *path);
