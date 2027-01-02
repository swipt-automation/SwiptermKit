#pragma once

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>

enum {
    APFS_BLOCK_SIZE = 4096,
    APFS_ROOT_INO = 2,
    APFS_PRIV_DIR_INO = 3,
    APFS_NAME_MAX = 255,
    APFS_XATTR_NAME_MAX = 127,
};

typedef struct apfs_volume apfs_volume;
typedef uint64_t apfs_ino_t;
typedef uint64_t apfs_xid_t;

enum {
    APFS_SETATTR_MODE = 1u << 0,
    APFS_SETATTR_UID = 1u << 1,
    APFS_SETATTR_GID = 1u << 2,
    APFS_SETATTR_SIZE = 1u << 3,
    APFS_SETATTR_ATIME = 1u << 4,
    APFS_SETATTR_MTIME = 1u << 5,
    APFS_SETATTR_CTIME = 1u << 6,
    APFS_SETATTR_BIRTHTIME = 1u << 7,
    APFS_SETATTR_BSD_FLAGS = 1u << 8,
    APFS_SETATTR_RDEV = 1u << 9,
};

enum {
    APFS_RENAME_EXCL = 1u << 0,
    APFS_RENAME_SWAP = 1u << 1,
};

enum {
    APFS_XATTR_CREATE = 1u << 0,
    APFS_XATTR_REPLACE = 1u << 1,
    APFS_XATTR_PARTIAL = 1u << 2,
};

enum {
    APFS_STAT_ORPHAN = 1u << 0,
    APFS_STAT_NO_XATTR = 1u << 1,
};

typedef struct {
    apfs_ino_t ino;
    apfs_ino_t parent_ino;
    uint64_t private_id;
    uint64_t size;
    uint64_t alloced_size;
    uint64_t create_ns;
    uint64_t mod_ns;
    uint64_t change_ns;
    uint64_t access_ns;
    uint32_t uid;
    uint32_t gid;
    uint32_t nlink;
    uint32_t nchildren;
    uint32_t bsd_flags;
    uint32_t rdev;
    uint16_t mode;
    uint16_t flags;
} apfs_stat;

typedef struct {
    uint64_t logical_offset;
    uint64_t phys_block;
    uint64_t length;
} apfs_extent;

typedef enum {
    APFS_MAP_PRIVATE,
    APFS_MAP_SHARED,
    APFS_MAP_FAULT,
} apfs_map_kind;

// In pages of the host, like `next` of the batch. A fault fails with EFAULT unless the request and the file have it.
typedef struct {
    uint64_t start;
    uint64_t end;
    uint64_t fault;
    apfs_map_kind kind;
} apfs_map_request;

typedef struct {
    uint64_t next;
    size_t count;
    bool done;
} apfs_map_batch;

typedef struct {
    apfs_ino_t ino;
    uint64_t next_cookie;
    uint8_t dtype;
    uint16_t name_len;
    char name[APFS_NAME_MAX + 1];
} apfs_dirent;

typedef struct {
    uint32_t block_size;
    uint64_t total_blocks;
    uint64_t free_blocks;
    uint64_t used_blocks;
    uint64_t num_files;
    uint64_t num_dirs;
    uint64_t num_symlinks;
    uint64_t num_other;
    uint8_t uuid[16];
} apfs_statfs_info;

typedef struct {
    bool (*is_inode_open)(void *ctx, apfs_ino_t ino);
    // Until the last shared mapping of a file is gone, which apfs_trim has to follow, the file keeps its blocks.
    bool (*is_mapped_shared)(void *ctx, apfs_ino_t ino);
    void (*on_extents_changed)(void *ctx, apfs_ino_t ino);
    int (*request_commit)(void *ctx, bool wait);
    void (*request_trim)(void *ctx, uint64_t blocks);
    // When apfs_error changes outside of any call, on a thread of the engine.
    void (*on_failed)(void *ctx);
} apfs_hooks;

typedef struct {
    uint64_t volume_size_bytes;
    const char *volume_name;
    bool case_sensitive;
    uint8_t container_uuid[16];
    uint8_t volume_uuid[16];
    uint64_t timestamp_ns;
} apfs_format_options;

typedef struct {
    bool read_only;
    uint64_t max_size_bytes;
    uint32_t cache_slots;
    apfs_hooks hooks;
    void *hooks_ctx;
} apfs_open_options;

typedef struct {
    // Of the clone, unless it keeps those of the original.
    uint32_t uid;
    uint32_t gid;
    uint16_t mode;
    bool keep_owner;
    // Whether the clone gets the access control list as well.
    bool security;
} apfs_clone_options;

typedef struct {
    int error;
    bool superblock_written;
} apfs_commit_result;

int apfs_format(int fd, const apfs_format_options *opts);
int apfs_open(int fd, const apfs_open_options *opts, apfs_volume **out);
int apfs_close(apfs_volume *vol);
void apfs_abandon(apfs_volume *vol);
void apfs_set_writeback_paused(apfs_volume *vol, bool paused);
int apfs_commit(apfs_volume *vol, bool full_sync);
apfs_xid_t apfs_last_change(const apfs_volume *vol);
bool apfs_is_committed(const apfs_volume *vol, apfs_xid_t xid);
int apfs_commit_begin(apfs_volume *vol, bool exclusive);
apfs_commit_result apfs_commit_write(apfs_volume *vol, bool full_sync);
int apfs_commit_end(apfs_volume *vol, apfs_commit_result result);
bool apfs_needs_trim(const apfs_volume *vol);
int apfs_trim_step(apfs_volume *vol, pthread_mutex_t *lock);
void apfs_trim_for_space(apfs_volume *vol, pthread_mutex_t *lock, uint64_t blocks);
int apfs_error(const apfs_volume *vol);
int apfs_check_unchanged(const apfs_volume *vol);
size_t apfs_shrink_cache(apfs_volume *vol, uint32_t target_clean_slots);
bool apfs_has_changes(const apfs_volume *vol);
bool apfs_is_case_sensitive(const apfs_volume *vol);
void apfs_get_volume_uuid(const apfs_volume *vol, uint8_t uuid_out[16]);
int apfs_statfs(apfs_volume *vol, apfs_statfs_info *out);

// While an extent is pinned, its blocks get no other use. Those that are `shared`, for which apfs_align has to come
// first, do not move either.
int apfs_pin_extent(apfs_volume *vol, const apfs_extent *extent, bool shared);
int apfs_unpin_extent(apfs_volume *vol, const apfs_extent *extent, bool shared);

int apfs_lookup(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, apfs_ino_t *out_ino,
                uint8_t *out_dtype);
int apfs_readdir(apfs_volume *vol, apfs_ino_t dir_ino, uint64_t *io_cookie, apfs_dirent *out, size_t max_entries,
                 size_t *out_count);
int apfs_create(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, uint16_t mode, uint32_t uid,
                uint32_t gid, apfs_stat *out);
int apfs_mkdir(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, uint16_t mode, uint32_t uid,
               uint32_t gid, apfs_stat *out);
int apfs_mknod(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, uint16_t mode, uint32_t uid,
               uint32_t gid, uint32_t rdev, apfs_stat *out);
int apfs_symlink(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, const char *target,
                 size_t target_len, uint16_t mode, uint32_t uid, uint32_t gid, apfs_stat *out);
ssize_t apfs_readlink(apfs_volume *vol, apfs_ino_t ino, char *buf, size_t buf_size);
int apfs_link(apfs_volume *vol, apfs_ino_t ino, apfs_ino_t new_dir, const char *new_name, size_t new_len);
int apfs_unlink(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, apfs_ino_t *out_ino);
int apfs_reap_orphan(apfs_volume *vol, apfs_ino_t ino);
bool apfs_reap_pending(const apfs_volume *vol);
int apfs_reap_step(apfs_volume *vol);
int apfs_rmdir(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len);
int apfs_rename(apfs_volume *vol, apfs_ino_t old_dir, const char *old_name, size_t old_len, apfs_ino_t new_dir,
                const char *new_name, size_t new_len, uint32_t flags);

int apfs_getattr(apfs_volume *vol, apfs_ino_t ino, apfs_stat *out);
int apfs_setattr(apfs_volume *vol, apfs_ino_t ino, uint32_t mask, const apfs_stat *attr);
int apfs_get_name(apfs_volume *vol, apfs_ino_t ino, char *buf, size_t buf_size, apfs_ino_t *out_parent);
ssize_t apfs_pread(apfs_volume *vol, apfs_ino_t ino, void *buf, size_t count, uint64_t offset);
ssize_t apfs_pwrite(apfs_volume *vol, apfs_ino_t ino, const void *buf, size_t count, uint64_t offset, apfs_stat *out);
// Both ends have to be multiples of the block size. The size of the file stays.
int apfs_punch_hole(apfs_volume *vol, apfs_ino_t ino, uint64_t start, uint64_t end);
int apfs_align(apfs_volume *vol, apfs_ino_t ino, apfs_map_request request, apfs_extent *out, size_t capacity,
               apfs_map_batch *batch);
// Frees the blocks behind the last page of the file.
int apfs_trim(apfs_volume *vol, apfs_ino_t ino);
// Clones a directory without what it contains.
int apfs_clone(apfs_volume *vol, apfs_ino_t src_ino, apfs_ino_t dst_dir, const char *dst_name, size_t dst_len,
               const apfs_clone_options *opts, apfs_stat *out);
int apfs_get_extents(apfs_volume *vol, apfs_ino_t ino, uint64_t start_offset, apfs_extent *out, size_t max_extents,
                     size_t *out_count);
int apfs_seek_data_hole(apfs_volume *vol, apfs_ino_t ino, uint64_t offset, bool find_hole, uint64_t *out_offset);

ssize_t apfs_getxattr(apfs_volume *vol, apfs_ino_t ino, const char *name, void *buf, size_t size, uint64_t position);
int apfs_setxattr(apfs_volume *vol, apfs_ino_t ino, const char *name, const void *value, size_t size, uint64_t position,
                  uint32_t flags);
int apfs_removexattr(apfs_volume *vol, apfs_ino_t ino, const char *name);
ssize_t apfs_listxattr(apfs_volume *vol, apfs_ino_t ino, char *buf, size_t size);

uint32_t apfs_name_hash(const char *name, size_t len, bool case_insensitive);
int apfs_name_cmp(const char *a, size_t a_len, const char *b, size_t b_len, bool case_insensitive);
