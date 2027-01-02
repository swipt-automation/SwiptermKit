#pragma once

#include "apfs/apfs.h"
#include "shared/common.h"
#include "shared/host_call.h"

#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

enum : uint32_t {
    FS_SHM_MAGIC = 0x53574653u,
    FS_SHM_VERSION = 1u,
    FS_RING_MAGIC = 0x53574652u,
    FS_RING_VERSION = 4u,
    FS_RING_FAULT_SLOT = 4u,
    FS_RING_SLOTS = FS_RING_FAULT_SLOT + 1u,
    FS_RING_NORMAL_MASK = (1u << FS_RING_FAULT_SLOT) - 1u,
    FS_RING_SLOT_DATA = 131072u,
    FS_RING_DATA_OFFSET = DARWIN_PAGE_SIZE,
    FS_RING_TOTAL_SIZE = FS_RING_DATA_OFFSET + FS_RING_SLOTS * FS_RING_SLOT_DATA,
    FS_INODE_BUCKETS_MIN = 64u,
    FS_INODE_BUCKETS_MAX = 8192u,
    FS_INODE_WAYS = 4u,
    FS_INODE_EXTENTS_MAX = 8u,
    FS_DENTRY_WAYS = 4u,
    FS_DENTRY_NAME_MAX = 111u,
    FS_OFD_SLOTS = 8192u,
    FS_SERVER_SPIN_US = 150u,
    FS_CLIENT_SPIN_US = 30u,
};

enum : uint32_t {
    FS_INO_EXTENTS_COMPLETE = 1u << 0,
    FS_INO_NO_XATTR = 1u << 1,
};

enum : uint64_t {
    FS_SCM_MAGIC_0 = 0x5357505453434d31ULL,
    FS_SCM_MAGIC_1 = 0x9e3779b97f4a7c15ULL,
};

typedef struct {
    _Atomic uint64_t seq;
    apfs_ino_t ino;
    uint32_t flags;
    uint32_t extent_count;
    apfs_stat st;
    apfs_extent extents[FS_INODE_EXTENTS_MAX];
} fs_shm_inode;

typedef struct {
    _Atomic uint64_t seq;
    apfs_ino_t dir_ino;
    apfs_ino_t target_ino;
    uint32_t name_hash22;
    uint16_t name_len;
    uint8_t dtype;
    uint8_t valid;
    char name[FS_DENTRY_NAME_MAX + 1];
} fs_shm_dentry;

// Only for programs that have the open file.
typedef struct {
    apfs_ino_t ino;
    _Atomic uint32_t status_flags;
    // Whether it had locks of its own.
    _Atomic uint32_t locked;
} fs_shm_ofd;

// The offsets of all open files, in memory that programs can write to. That of a directory is the d_seekoff of the
// entry before it.
enum : size_t { FS_OFFSETS_SIZE = DARWIN_PAGE_ROUND(FS_OFD_SLOTS * sizeof(_Atomic int64_t)) };

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t case_insensitive;
    uint32_t read_only;
    // Powers of two.
    uint32_t inode_buckets;
    uint32_t dentry_buckets;
    _Atomic uint32_t server_sleeping;
    uint32_t reserved;
    _Atomic uint64_t path_gen;
    _Atomic uint64_t dir_path_gen;
    uint64_t inode_offset;
    uint64_t dentry_offset;
    uint64_t ofd_offset;
    uint64_t total_size;
} fs_shm_header;

typedef enum : uint32_t {
    FS_SLOT_FREE = 0,
    FS_SLOT_SUBMITTED = 1,
    FS_SLOT_DONE = 2,
} fs_slot_state;

typedef enum : uint32_t {
    FS_OP_SESSION_BEGIN = 1,
    FS_OP_SESSION_END,
    FS_OP_TRANSFER_PREPARE,
    FS_OP_TRANSFER_ABORT,
    FS_OP_LOOKUP,
    FS_OP_GETATTR,
    FS_OP_SETATTR,
    FS_OP_GET_PATH,
    FS_OP_OPEN,
    FS_OP_CREATE,
    FS_OP_CLOSE,
    FS_OP_DUP_OFD,
    FS_OP_SETFL,
    FS_OP_PREAD,
    FS_OP_PWRITE,
    // At the end of the file.
    FS_OP_WRITE,
    FS_OP_TRUNCATE,
    FS_OP_FSYNC,
    FS_OP_READDIR,
    FS_OP_SEEK_DATA_HOLE,
    FS_OP_MKDIR,
    FS_OP_MKNOD,
    FS_OP_SYMLINK,
    FS_OP_READLINK,
    FS_OP_LINK,
    FS_OP_UNLINK,
    FS_OP_RMDIR,
    FS_OP_RENAME,
    FS_OP_CLONEFILE,
    FS_OP_STATFS,
    FS_OP_MAP,
    // Has an apfs_map_request, which is in pages.
    FS_OP_MAP_EXTENTS,
    // The program can write through the mapping from now on. Nobody knows whether it does, so the next two and the end
    // of the program give the file a new time regardless.
    FS_OP_MAP_WRITABLE,
    FS_OP_MAP_RECORD,
    FS_OP_UNMAP,
    // The slot keeps a value that is larger than itself until an operation without a use for it.
    FS_OP_VALUE_PUT,
    FS_OP_VALUE_GET,
    FS_OP_GETXATTR,
    FS_OP_SETXATTR,
    FS_OP_REMOVEXATTR,
    FS_OP_LISTXATTR,
    FS_OP_LOCK,
    FS_OP_LOCK_END_WAIT,
    FS_OP_UNLOCK,
    FS_OP_LOCK_QUERY,
    FS_OP_MATERIALIZE,
    FS_OP_STAND_IN,
    FS_OP_LEASE_RELEASE,
    // The descriptor of these comes through the doorbell, along with a byte for the slot.
    // One of the image that can be written to.
    FS_OP_OPEN_IMAGE,
    FS_OP_SCM_EXPORT,
    FS_OP_SCM_REDEEM,
    FS_OP_VNODE_WATCH,
    FS_OP_VNODE_UNWATCH,
    FS_OP_VNODE_EVENTS,
    FS_OP_PUNCH_HOLE,
    // Stores everything on the volume.
    FS_OP_SYNC,
} fs_op;

// A flag of FS_OP_PWRITE and FS_OP_WRITE. The next operation of the slot has more of what one call writes, and until
// then nobody else can change the file.
enum : uint32_t { FS_WRITE_MORE = 1u << 0 };

// The flags of FS_OP_CLONEFILE.
enum : uint32_t {
    FS_CLONE_KEEP_OWNER = 1u << 0,
    FS_CLONE_SECURITY = 1u << 1,
};

typedef struct {
    _Atomic uint32_t state;
    _Atomic uint32_t client_sleeping;
    fs_op op;
    int32_t error;
    uint32_t flags;
    uint32_t uid;
    uint32_t gid;
    uint32_t mode;
    uint64_t arg0;
    uint64_t arg1;
    uint64_t arg2;
    uint64_t arg3;
    uint64_t res0;
    uint64_t res1;
    uint32_t in_len;
    uint32_t out_len;
    apfs_stat stat_buf;
} fs_ring_slot_hdr;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t client_id;
    uint32_t slot_count;
    _Atomic uint32_t active_mask;
    uint32_t reserved;
    fs_ring_slot_hdr slots[FS_RING_SLOTS];
} fs_ring_header;

static_assert(sizeof(fs_ring_header) <= FS_RING_DATA_OFFSET);

typedef struct {
    int32_t fd;
    uint32_t ofd_id;
    uint8_t fd_flags;
    uint8_t reserved[3];
} fs_inherited_fd;

typedef enum : uint32_t {
    FS_HELLO_NEW = 1,
    FS_HELLO_FORK = 2,
} fs_hello_kind;

typedef struct {
    uint32_t magic;
    uint32_t version;
    fs_hello_kind kind;
} fs_hello_req;

// Comes with the descriptors of the ring and for the events of watches, and for FS_HELLO_NEW also with those of the
// shared memory, of the offsets and of the image, which can only be read.
typedef struct {
    int32_t error;
    uint32_t reserved;
    uint64_t shm_size;
    uint64_t ring_size;
} fs_hello_rsp;

// What a program hands to another one on the volume `device`: open files and a working directory. A `token` of 0 stands
// for nothing.
typedef struct {
    uint64_t token;
    dev_t device;
    uint32_t reserved;
} fs_transfer_ref;

// Before the files, of FS_OP_TRANSFER_PREPARE as well as in the answer to FS_OP_SESSION_BEGIN.
typedef struct {
    // What the program hands over on another volume.
    fs_transfer_ref next;
    uint32_t cwd_ofd;
    uint32_t fd_count;
    // Whether the program can have locks of its process from before it was replaced.
    uint32_t locks;
    uint32_t reserved;
} fs_session_header;

// Values for the flags of FS_OP_TRANSFER_PREPARE.
typedef enum : uint32_t {
    FS_TRANSFER_SPAWN,
    // Hands over leases and mappings as well.
    FS_TRANSFER_FORK,
    // The program is about to be replaced.
    FS_TRANSFER_REPLACE,
} fs_transfer_kind;

typedef struct {
    uint64_t magic0;
    uint64_t magic1;
    uint64_t token;
    dev_t device;
    uint32_t reserved;
} fs_scm_wire_token;

typedef struct {
    uint64_t watch_id;
    uint32_t events;
    uint32_t reserved;
} fs_vnode_event;

typedef struct {
    apfs_ino_t ino;
    uint64_t next_cookie;
    uint16_t name_len;
    uint8_t dtype;
    uint8_t reserved;
    char name[];
} fs_wire_dirent;

static inline size_t fs_wire_dirent_size(size_t name_len) {
    return (offsetof(fs_wire_dirent, name) + name_len + 1u + 7u) & ~(size_t)7u;
}

// As in XNU, the locks of flock and of fcntl conflict with each other.
typedef enum : uint32_t {
    // Belongs to the process `id`.
    FS_LOCK_PROCESS,
    // These belong to the open file `id`.
    FS_LOCK_FLOCK,
    FS_LOCK_OPEN_FILE,
    // Belongs to the app.
    FS_LOCK_APP,
} fs_lock_kind;

// The flags of FS_OP_MAP. Without FS_MAP_WRITABLE, FS_OP_MAP_WRITABLE has to come before the program can write.
enum : uint32_t {
    FS_MAP_SHARED = 1u << 0,
    FS_MAP_WRITABLE = 1u << 1,
};

// A flag of FS_OP_MAP_EXTENTS, which then gets a fault.
enum : uint32_t { FS_MAP_RESOLVE = 1u << 0 };

// The flags of the operations on locks, besides the kind.
enum : uint32_t {
    FS_LOCK_KIND_MASK = 0xffu,
    FS_LOCK_EXCLUSIVE = 1u << 8,
};

enum : uint64_t {
    FS_LOCK_NO_WAIT = 0,
    FS_LOCK_WAIT_FOREVER = UINT64_MAX,
};

typedef struct {
    fs_lock_kind kind;
    uint32_t reserved;
    uint64_t id;
} fs_lock_owner;

typedef struct {
    fs_lock_owner owner;
    apfs_ino_t ino;
    // Both are part of the range.
    int64_t start;
    int64_t end;
    bool exclusive;
    uint8_t reserved[7];
} fs_lock;

static inline uint64_t fs_hash_u64(uint64_t x) {
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static inline uint32_t fs_inode_bucket(const fs_shm_header *shm, apfs_ino_t ino) {
    return (uint32_t)(fs_hash_u64(ino) & (shm->inode_buckets - 1u));
}

static inline uint32_t fs_dentry_bucket(const fs_shm_header *shm, apfs_ino_t dir_ino, uint32_t hash22) {
    return (uint32_t)(fs_hash_u64((dir_ino << 22) ^ (uint64_t)hash22) & (shm->dentry_buckets - 1u));
}

static inline uint8_t *fs_ring_slot_data(fs_ring_header *ring, uint32_t slot) {
    return (uint8_t *)ring + FS_RING_DATA_OFFSET + (size_t)slot * FS_RING_SLOT_DATA;
}

// `file_count` is UINT64_MAX for a volume that can get any number of files.
static inline fs_shm_header fs_shm_layout(uint64_t file_count) {
    uint32_t inode_buckets = FS_INODE_BUCKETS_MIN;
    while (inode_buckets < FS_INODE_BUCKETS_MAX && (uint64_t)inode_buckets * FS_INODE_WAYS / 2 < file_count) {
        inode_buckets *= 2;
    }
    fs_shm_header layout = {
        .magic = FS_SHM_MAGIC,
        .version = FS_SHM_VERSION,
        .inode_buckets = inode_buckets,
        .dentry_buckets = inode_buckets * 2,
        .path_gen = 1,
        .dir_path_gen = 1,
        .inode_offset = DARWIN_PAGE_SIZE,
    };
    layout.dentry_offset =
        DARWIN_PAGE_ROUND(layout.inode_offset + (size_t)layout.inode_buckets * FS_INODE_WAYS * sizeof(fs_shm_inode));
    layout.ofd_offset = DARWIN_PAGE_ROUND(layout.dentry_offset +
                                          (size_t)layout.dentry_buckets * FS_DENTRY_WAYS * sizeof(fs_shm_dentry));
    layout.total_size = DARWIN_PAGE_ROUND(layout.ofd_offset + (size_t)FS_OFD_SLOTS * sizeof(fs_shm_ofd));
    return layout;
}

// Where the server of a volume keeps what programs reach by path.
static inline void fs_volume_directory(const char *run_path, dev_t device, char path[PATH_MAX]) {
    HOST_CALL(snprintf(path, PATH_MAX, "%s/volumes/%x", run_path, (unsigned)device));
}

// The host file that stands for a socket or a pipe of the volume. Its name alone tells which file it is, as a socket
// can only know it by that. A pipe gets it when someone opens it for the first time.
static inline int fs_endpoint_path(const char *volume_directory, dev_t device, apfs_ino_t ino, char path[PATH_MAX]) {
    int length = HOST_CALL(
        snprintf(path, PATH_MAX, "%s/endpoints/%x-%llx", volume_directory, (unsigned)device, (unsigned long long)ino));
    return length < 0 ? length : length < PATH_MAX ? 0 : -ENAMETOOLONG;
}

// The only attribute that macOS lets programs access in parts. Writing to it keeps the rest.
static inline bool fs_xattr_partial(const char *name) {
    return strcmp(name, "com.apple.ResourceFork") == 0;
}

// The attributes that only the system can access.
static inline bool fs_xattr_hidden(const char *name) {
    return strncmp(name, "com.apple.system.", strlen("com.apple.system.")) == 0;
}

// The pipe that ends when the wait for a lock does.
static inline void fs_wait_path(const char *volume_directory, uint64_t wait, char path[PATH_MAX]) {
    HOST_CALL(snprintf(path, PATH_MAX, "%s/waits/%llx", volume_directory, (unsigned long long)wait));
}

static inline bool fs_endpoint_parse(const char *path, dev_t *device, apfs_ino_t *ino) {
    static const char directory[] = "/endpoints";
    const char *slash = strrchr(path, '/');
    size_t length = slash == nullptr ? 0 : (size_t)(slash - path);
    if (slash != nullptr &&
        (length < strlen(directory) || memcmp(slash - strlen(directory), directory, strlen(directory)) != 0)) {
        return false;
    }
    unsigned volume;
    unsigned long long file;
    int end = 0;
    const char *name = slash == nullptr ? path : slash + 1;
    if (sscanf(name, "%x-%llx%n", &volume, &file, &end) != 2 || name[end] != '\0') {
        return false;
    }
    *device = (dev_t)volume;
    *ino = file;
    return true;
}
