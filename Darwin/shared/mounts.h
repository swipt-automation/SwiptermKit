#pragma once

#include "shared/common.h"

#include <pthread.h>
#include <stdatomic.h>
#include <sys/mount.h>
#include <sys/stat.h>

typedef struct darwin_mounts darwin_mounts;
typedef struct darwin_mount darwin_mount;
typedef struct darwin_manifest darwin_manifest;

#define DARWIN_DATA_VOLUME "/System/Volumes/Data"

typedef enum {
    DARWIN_METADATA_XATTR,
    DARWIN_METADATA_NONE,
    DARWIN_METADATA_MANIFEST,
} darwin_metadata;

typedef enum {
    DARWIN_FD_DIR_NONE,
    DARWIN_FD_DIR_PROCESS,
} darwin_fd_directory;

typedef struct {
    uint32_t flags;
    darwin_metadata metadata;
    darwin_fd_directory fd_directory;
    uid_t owner;
    gid_t group;
    const char *manifest_prefix;
    bool mount_points;
    // The mount point of the volume the mount shows a part of, or nullptr for a volume of its own.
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
    // AT_FDCWD for a mount of a single file, whose directory may be out of reach. `leaf` is then its whole path.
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
    const darwin_manifest *manifest;
};

typedef struct {
    char guest[DARWIN_PATH_MAX];
    char host[PATH_MAX];
    char manifest_prefix[PATH_MAX];
    dev_t device;
    uint32_t flags;
    darwin_metadata metadata;
    darwin_fd_directory fd_directory;
    uid_t owner;
    gid_t group;
    bool directory;
    bool mount_points;
    uint32_t volume;
} darwin_mount_record;

typedef struct {
    pthread_mutex_t lock;
    _Atomic uint32_t readers;
    _Atomic(darwin_mounts *) mounts;
    void (*refresh)(darwin_container *container);
    _Atomic uint64_t generation;
    uint32_t next_device;
    const darwin_manifest *manifest;
    size_t manifest_size;
} darwin_vfs;

enum { DIRECTORY_BUCKETS = 32, DIRECTORY_WAYS = 4, MANIFEST_SYMLINK_SLOTS = 32 };

typedef struct {
    const darwin_mount *mount;
    uint64_t used;
    char rel[256];
    char target[256];
    bool valid;
} manifest_symlink_entry;

typedef struct {
    _Atomic bool busy;
    _Atomic size_t count;
    uint64_t clock;
    manifest_symlink_entry entries[MANIFEST_SYMLINK_SLOTS];
} manifest_symlink_cache;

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

typedef struct {
    _Atomic bool busy;
    bool valid;
    uint64_t generation;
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
    darwin_mount *root_mount;
    bool has_root_attr;
    uid_t root_uid;
    gid_t root_gid;
    mode_t root_mode;
    directory_bucket directories[DIRECTORY_BUCKETS];
    manifest_symlink_cache manifest_symlinks;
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

int darwin_mount_open(darwin_mount *mount, char **error_message);
void darwin_mount_release(darwin_mount *mount);
darwin_mount *darwin_mount_covering(const darwin_mounts *mounts, const char *guest);
darwin_mount *darwin_mount_of_host(const darwin_mounts *mounts, const char *host, char guest[DARWIN_PATH_MAX]);
bool darwin_guest_in_mount(const darwin_mount *mount, const char *host, char guest[DARWIN_PATH_MAX]);
bool darwin_guest_path_from_host(darwin_container *container, const char *host, char guest[DARWIN_PATH_MAX]);
