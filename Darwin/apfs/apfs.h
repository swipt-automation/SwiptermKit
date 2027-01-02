#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>

enum {
    APFS_BLOCK_SIZE = 4096,
    APFS_CACHE_WAYS = 8,
    APFS_ROOT_INO = 2,
    APFS_PRIV_DIR_INO = 3,
    APFS_NAME_MAX = 255,
    APFS_XATTR_NAME_MAX = 127,
    APFS_CACHE_SHM_MAGIC = 0x41504643u,
    APFS_CACHE_SHM_VER = 1u,
};

typedef struct apfs_volume apfs_volume;
typedef uint64_t apfs_ino_t;
typedef uint64_t apfs_xid_t;

typedef struct {
    _Atomic uint64_t seq;
    _Atomic uint64_t paddr;
} apfs_cache_slot_pub;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t bucket_count;
    uint32_t ways;
    _Atomic uint64_t committed_xid;
    _Atomic uint64_t tx_xid;
    uint64_t meta_offset;
    uint64_t pages_offset;
    uint64_t total_size;
} apfs_cache_shm_header;

static inline size_t apfs_cache_shm_size(uint32_t slot_count) {
    size_t pages_off = (128u + (size_t)slot_count * sizeof(apfs_cache_slot_pub) + 16383u) & ~(size_t)16383u;
    return pages_off + (size_t)slot_count * APFS_BLOCK_SIZE;
}

static inline uint64_t apfs_cache_bucket_index(uint64_t paddr, uint32_t bucket_count) {
    uint64_t h = (paddr ^ (paddr >> 30)) * 0xbf58476d1ce4e5b9ULL;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebULL;
    return (h ^ (h >> 31)) & (uint64_t)(bucket_count - 1u);
}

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
    apfs_xid_t xid;
} apfs_extent;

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
    void (*on_extents_changed)(void *ctx, apfs_ino_t ino);
    void (*on_commit)(void *ctx, apfs_xid_t committed_xid);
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
    void *cache_shm;
    size_t cache_shm_size;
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

int apfs_format(int fd, const apfs_format_options *opts);
int apfs_open(int fd, const apfs_open_options *opts, apfs_volume **out);
int apfs_close(apfs_volume *vol);
void apfs_abandon(apfs_volume *vol);
int apfs_commit(apfs_volume *vol, bool full_sync);
int apfs_error(const apfs_volume *vol);
int apfs_check_unchanged(const apfs_volume *vol);
size_t apfs_shrink_cache(apfs_volume *vol, uint32_t target_clean_slots);
bool apfs_has_changes(const apfs_volume *vol);
bool apfs_is_case_sensitive(const apfs_volume *vol);
void apfs_get_volume_uuid(const apfs_volume *vol, uint8_t uuid_out[16]);
int apfs_statfs(apfs_volume *vol, apfs_statfs_info *out);

int apfs_extent_pin(apfs_volume *vol, uint64_t phys_block, uint64_t block_count);
int apfs_extent_unpin(apfs_volume *vol, uint64_t phys_block, uint64_t block_count);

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
// Moves the pages of the file that the kernel cannot map from the image to where it can once they are committed.
int apfs_align(apfs_volume *vol, apfs_ino_t ino, uint64_t *io_start, uint64_t end);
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
