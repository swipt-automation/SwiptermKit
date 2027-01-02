#pragma once

#include "apfs/apfs.h"
#include "shared/common.h"

#include <os/lock.h>
#include <stdatomic.h>
#include <sys/mount.h>
#include <sys/stat.h>

typedef struct darwin_mounts darwin_mounts;
typedef struct darwin_mount darwin_mount;
typedef struct darwin_volume_ops darwin_volume_ops;
typedef struct darwin_node darwin_node;

#define DARWIN_DATA_VOLUME "/System/Volumes/Data"

typedef enum {
    DARWIN_METADATA_XATTR,
    DARWIN_METADATA_NONE,
    DARWIN_METADATA_NATIVE,
} darwin_metadata;

typedef enum {
    DARWIN_FD_DIR_NONE,
    DARWIN_FD_DIR_PROCESS,
} darwin_fd_directory;

typedef struct {
    uint32_t flags;
    darwin_metadata metadata;
    darwin_fd_directory fd_directory;
    // NULL for files of the host.
    const darwin_volume_ops *ops;
    // The volume without host files that `ops` works on, which `image_device` identifies in all processes. It is a
    // darwin_fs_volume in the app and a fs_client in the programs.
    void *image;
    // The device of the files on the volume, whichever mount shows them.
    dev_t image_device;
    uid_t owner;
    gid_t group;
    bool system;
    bool mount_points;
    const char *volume;
    bool removable;
    dev_t device;
} darwin_mount_options;

struct darwin_mount {
    _Atomic uint32_t refs;
    const char *guest;
    size_t guest_length;
    const char *host;
    size_t host_length;
    const darwin_volume_ops *ops;
    apfs_ino_t root_ino;
    int fd;
    const char *leaf;
    bool directory;
    dev_t device;
    fsid_t host_fsid;
    darwin_mount_options options;
    darwin_mount *volume;
    char **made;
    size_t made_count;
    struct darwin_meta_cache *metadata_cache;
};

typedef struct {
    char guest[DARWIN_PATH_MAX];
    char host[PATH_MAX];
    dev_t device;
    dev_t image_device;
    uint32_t flags;
    darwin_metadata metadata;
    darwin_fd_directory fd_directory;
    bool host_files;
    bool system;
    apfs_ino_t root_ino;
    uid_t owner;
    gid_t group;
    bool directory;
    bool mount_points;
    uint32_t volume;
} darwin_mount_record;

typedef struct {
    os_unfair_lock lock;
    _Atomic uint32_t readers;
    _Atomic(darwin_mounts *) mounts;
    void (*refresh)(darwin_container *container);
    _Atomic uint64_t generation;
    uint32_t next_device;
} darwin_vfs;

static inline void darwin_image_stat(const apfs_stat *src, dev_t dev, struct stat *dst) {
    uint32_t links = S_ISDIR(src->mode) ? src->nchildren + 2u : src->nlink;
    *dst = (struct stat){
        .st_dev = dev,
        .st_mode = src->mode,
        .st_nlink = (nlink_t)(links > UINT16_MAX ? UINT16_MAX : links),
        .st_ino = src->ino,
        .st_uid = src->uid,
        .st_gid = src->gid,
        .st_rdev = (dev_t)src->rdev,
        .st_atimespec = {.tv_sec = (time_t)(src->access_ns / 1000000000ULL),
                         .tv_nsec = (long)(src->access_ns % 1000000000ULL)},
        .st_mtimespec = {.tv_sec = (time_t)(src->mod_ns / 1000000000ULL),
                         .tv_nsec = (long)(src->mod_ns % 1000000000ULL)},
        .st_ctimespec = {.tv_sec = (time_t)(src->change_ns / 1000000000ULL),
                         .tv_nsec = (long)(src->change_ns % 1000000000ULL)},
        .st_birthtimespec = {.tv_sec = (time_t)(src->create_ns / 1000000000ULL),
                             .tv_nsec = (long)(src->create_ns % 1000000000ULL)},
        .st_size = (off_t)src->size,
        .st_blocks = (blkcnt_t)((src->alloced_size + 511ULL) / 512ULL),
        .st_blksize = APFS_BLOCK_SIZE,
        .st_flags = src->bsd_flags,
    };
}

enum { DIRECTORY_BUCKETS = 32, DIRECTORY_WAYS = 4 };

typedef struct {
    dev_t device;
    uint32_t generation;
    ino_t inode;
    struct timespec birth;
    struct timespec change;
} directory_id;

typedef struct directory_entry {
    darwin_mount *mount;
    directory_id parent;
    uint64_t used;
    _Atomic unsigned readers;
    int fd;
    char name[NAME_MAX + 1];
    char target[DARWIN_PATH_MAX];
} directory_entry;

typedef struct {
    _Atomic bool busy;
    uint64_t clock;
    directory_entry entries[DIRECTORY_WAYS];
} directory_bucket;

// Whether `cached` is still the directory that `current` is.
static inline bool darwin_same_directory(const struct stat *cached, const struct stat *current) {
    return cached->st_dev == current->st_dev && cached->st_ino == current->st_ino &&
           cached->st_gen == current->st_gen && cached->st_birthtimespec.tv_sec == current->st_birthtimespec.tv_sec &&
           cached->st_birthtimespec.tv_nsec == current->st_birthtimespec.tv_nsec && cached->st_nlink != 0;
}

typedef struct {
    _Atomic bool busy;
    bool valid;
    dev_t device;
    ino_t inode;
    uint32_t file_gen;
    struct timespec birth;
    darwin_mount *mount;
    char guest[DARWIN_PATH_MAX];
    char rel[DARWIN_PATH_MAX];
} cwd_cache;

struct darwin_mounts {
    _Atomic uint32_t refs;
    size_t count;
    uint64_t path_lengths;
    // Fills in where `fd`, or the working directory for AT_FDCWD, is when only this process knows, unlike the kernel.
    // Returns 0 when the kernel knows and a negative error code on failure, otherwise 1.
    int (*locate)(const darwin_mounts *mounts, int fd, darwin_node *node);
    directory_bucket directories[DIRECTORY_BUCKETS];
    cwd_cache cwd;
    darwin_mount *entries[];
};

int darwin_mounts_init(darwin_container *container, char **error_message);
void darwin_mounts_free(darwin_container *container);
darwin_mounts *darwin_mounts_acquire(darwin_container *container);
void darwin_mounts_release(darwin_mounts *mounts);

darwin_mounts *darwin_mounts_create(size_t capacity);
void darwin_mounts_insert(darwin_mounts *mounts, darwin_mount *mount);
void darwin_mounts_swap(darwin_vfs *vfs, darwin_mounts *mounts);

void darwin_mount_release(darwin_mount *mount);
// The mount that shows the most of an image, or NULL.
darwin_mount *darwin_mount_of_image(const darwin_mounts *mounts, const void *image);
darwin_mount *darwin_mount_covering(const darwin_mounts *mounts, const char *guest);
darwin_mount *darwin_mount_of_host(const darwin_mounts *mounts, const char *host, char guest[DARWIN_PATH_MAX]);
bool darwin_guest_in_mount(const darwin_mount *mount, const char *host, char guest[DARWIN_PATH_MAX]);
// Turns the path of a file in an image, which is empty for its root and otherwise starts with a slash, into its path in
// the container.
bool darwin_guest_path_in_image(const darwin_mounts *mounts, const void *image, const char *path,
                                char guest[DARWIN_PATH_MAX]);
bool darwin_guest_path_from_host(darwin_container *container, const char *host, char guest[DARWIN_PATH_MAX]);
