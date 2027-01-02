#include "shared/metadata.h"

#include "shared/allocation.h"
#include "shared/files.h"
#include "shared/gate.h"
#include "shared/host_call.h"
#include "shared/lock.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/xattr.h>
#include <unistd.h>

// Guest owner and permissions that the host file cannot carry. Files that carry the attribute also carry the marker
// flag, an st_flags bit that APFS keeps but gives no meaning, so that stat tells which files need the lookup.
static const char metadata_name[] = "com.swipterm.metadata";

enum : uint32_t {
    METADATA_MARKER = 0x00000200,
};

typedef struct {
    uint32_t uid;
    uint32_t gid;
    uint32_t mode;
} metadata_record;

// MARK: - Host files

static uid_t host_uid;
static gid_t host_gid;
static darwin_once host_once;

static void host_ids_load(void) {
    host_uid = getuid();
    host_gid = getgid();
}

static bool host_path(const darwin_mount *mount, const char *rel, char path[PATH_MAX]) {
    size_t length = strlcpy(path, mount->host, PATH_MAX);
    if (mount->directory && strcmp(rel, ".") != 0) {
        strlcat(path, "/", PATH_MAX);
        length = strlcat(path, rel, PATH_MAX);
    }
    if (length >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return false;
    }
    return true;
}

static void default_attr(const darwin_mount *mount, const struct stat *info, darwin_attr *attr) {
    darwin_run_once(&host_once, host_ids_load);
    *attr = (darwin_attr){
        .uid = info->st_uid == host_uid ? mount->options.owner : info->st_uid,
        .gid = info->st_gid == host_gid ? mount->options.group : info->st_gid,
        .mode = info->st_mode,
    };
}

enum { METADATA_BUCKETS = 128 };

typedef struct {
    dev_t device;
    uint32_t generation;
    ino_t inode;
    struct timespec birth;
    struct timespec change;
    uint32_t flags;
    uint32_t mode;
} metadata_key;

typedef struct {
    uint32_t revision;
    metadata_key key;
    metadata_record record;
    bool present;
    bool valid;
} metadata_entry;

struct darwin_meta_cache {
    os_unfair_lock lock;
    metadata_entry directories[METADATA_BUCKETS];
    metadata_entry files[METADATA_BUCKETS];
};

struct darwin_meta_cache *darwin_meta_cache_create(void) {
    struct darwin_meta_cache *cache = process_calloc(1, sizeof(*cache));
    if (cache) {
        cache->lock = OS_UNFAIR_LOCK_INIT;
    }
    return cache;
}

void darwin_meta_cache_free(struct darwin_meta_cache *cache) {
    if (cache) {
        process_free(cache);
    }
}

static metadata_entry *cache_entry(const darwin_mount *mount, const struct stat *info) {
    struct darwin_meta_cache *cache = mount->metadata_cache;
    if (cache == nullptr) {
        return nullptr;
    }
    metadata_entry *entries = S_ISDIR(info->st_mode) ? cache->directories : cache->files;
    return &entries[info->st_ino % METADATA_BUCKETS];
}

static metadata_key record_key(const struct stat *info) {
    return (metadata_key){
        .device = info->st_dev,
        .generation = info->st_gen,
        .inode = info->st_ino,
        .birth = info->st_birthtimespec,
        .change = info->st_ctimespec,
        .flags = info->st_flags,
        .mode = info->st_mode,
    };
}

static void record_invalidate(const darwin_mount *mount, const struct stat *info) {
    metadata_entry *entry = cache_entry(mount, info);
    if (entry != nullptr) {
        os_unfair_lock_lock(&mount->metadata_cache->lock);
        entry->valid = false;
        entry->revision++;
        os_unfair_lock_unlock(&mount->metadata_cache->lock);
    }
}

static bool read_record(const darwin_mount *mount, int fd, const char *rel, const struct stat *info,
                        metadata_record *record) {
    metadata_entry *entry = cache_entry(mount, info);
    metadata_key key = record_key(info);
    uint32_t revision = 0;
    if (entry != nullptr) {
        os_unfair_lock_lock(&mount->metadata_cache->lock);
        if (entry->valid && memcmp(&key, &entry->key, sizeof(key)) == 0) {
            *record = entry->record;
            bool present = entry->present;
            os_unfair_lock_unlock(&mount->metadata_cache->lock);
            return present;
        }
        revision = entry->revision;
        os_unfair_lock_unlock(&mount->metadata_cache->lock);
    }
    if (fd < 0 && mount->directory && strcmp(rel, ".") == 0) {
        fd = mount->fd;
    }
    char path[PATH_MAX];
    ssize_t length = -1;
    if (fd >= 0) {
        length = HOST_CALL(fgetxattr(fd, metadata_name, record, sizeof(*record), 0, 0));
    } else if (HOST_CALL((int)host_path(mount, rel, path))) {
        length = HOST_CALL(getxattr(path, metadata_name, record, sizeof(*record), 0, XATTR_NOFOLLOW));
    }
    bool present = length == (ssize_t)sizeof(*record);
    if (entry != nullptr) {
        os_unfair_lock_lock(&mount->metadata_cache->lock);
        if (entry->revision == revision) {
            entry->key = key;
            entry->record = *record;
            entry->present = present;
            entry->valid = true;
        }
        os_unfair_lock_unlock(&mount->metadata_cache->lock);
    }
    return present;
}

void darwin_meta_get(const darwin_mount *mount, int fd, const char *rel, const struct stat *info, darwin_attr *attr) {
    switch (mount->options.metadata) {
    case DARWIN_METADATA_NATIVE:
        *attr = darwin_attr_from(info);
        return;
    case DARWIN_METADATA_NONE:
        *attr = (darwin_attr){.uid = mount->options.owner, .gid = mount->options.group, .mode = info->st_mode};
        const darwin_cred *cred = darwin_cred_current();
        if (cred && (mount->options.flags & MNT_IGNORE_OWNERSHIP)) {
            attr->uid = cred->uid;
            attr->gid = cred->groups[0];
        }
        return;
    case DARWIN_METADATA_XATTR: {
        default_attr(mount, info, attr);
        metadata_record record;
        if ((info->st_flags & METADATA_MARKER) != 0 && read_record(mount, fd, rel, info, &record)) {
            *attr = (darwin_attr){
                .uid = record.uid,
                .gid = record.gid,
                .mode = (info->st_mode & S_IFMT) | (record.mode & ~S_IFMT),
            };
        }
        return;
    }
    }
}

void darwin_meta_read(int fd, const char *path, uid_t owner, gid_t group, const struct stat *info, darwin_attr *attr) {
    darwin_run_once(&host_once, host_ids_load);
    *attr = (darwin_attr){
        .uid = info->st_uid == host_uid ? owner : info->st_uid,
        .gid = info->st_gid == host_gid ? group : info->st_gid,
        .mode = info->st_mode,
    };
    if ((info->st_flags & METADATA_MARKER) == 0) {
        return;
    }
    metadata_record record;
    ssize_t length = HOST_CALL(fd >= 0 ? fgetxattr(fd, metadata_name, &record, sizeof(record), 0, 0)
                                       : getxattr(path, metadata_name, &record, sizeof(record), 0, XATTR_NOFOLLOW));
    if (length == (ssize_t)sizeof(record)) {
        *attr = (darwin_attr){
            .uid = record.uid,
            .gid = record.gid,
            .mode = (info->st_mode & S_IFMT) | (record.mode & ~S_IFMT),
        };
    }
}

mode_t darwin_meta_host_mode(mode_t mode) {
    return (mode & ACCESSPERMS) | (S_ISDIR(mode) ? S_IRWXU : S_IRUSR | S_IWUSR);
}

static int host_chmod(const darwin_mount *mount, int fd, const char *rel, mode_t mode) {
    return fd >= 0 ? fchmod(fd, mode) : fchmodat(mount->fd, rel, mode, AT_SYMLINK_NOFOLLOW);
}

static int host_chflags(const darwin_mount *mount, int fd, const char *rel, uint32_t flags) {
    if (fd >= 0) {
        return fchflags(fd, flags);
    }
    char path[PATH_MAX];
    return host_path(mount, rel, path) ? darwin_host_lchflags(path, flags) : -1;
}

static int record_write(const darwin_mount *mount, int fd, const char *rel, const metadata_record *record) {
    if (fd >= 0) {
        return fsetxattr(fd, metadata_name, record, sizeof(*record), 0, 0);
    }
    char path[PATH_MAX];
    return host_path(mount, rel, path) ? setxattr(path, metadata_name, record, sizeof(*record), 0, XATTR_NOFOLLOW) : -1;
}

static int record_remove(const darwin_mount *mount, int fd, const char *rel) {
    int result;
    if (fd >= 0) {
        result = HOST_CALL(fremovexattr(fd, metadata_name, 0));
    } else {
        char path[PATH_MAX];
        result = HOST_CALL(host_path(mount, rel, path) ? removexattr(path, metadata_name, XATTR_NOFOLLOW) : -1);
    }
    if (result < 0 && result != -ENOATTR) {
        errno = -result;
        return -1;
    }
    return 0;
}

int darwin_meta_set(const darwin_mount *mount, int fd, const char *rel, const struct stat *info,
                    const darwin_attr *attr) {
    switch (mount->options.metadata) {
    case DARWIN_METADATA_NONE:
        if ((info->st_mode & ALLPERMS) == (attr->mode & ACCESSPERMS)) {
            return 0;
        }
        return host_chmod(mount, fd, rel, attr->mode & ACCESSPERMS);
    case DARWIN_METADATA_NATIVE:
    case DARWIN_METADATA_XATTR:
        break;
    }
    mode_t mode = darwin_meta_host_mode(attr->mode);
    if ((info->st_mode & ALLPERMS) != mode && host_chmod(mount, fd, rel, mode) != 0) {
        return -1;
    }
    darwin_attr implied;
    default_attr(mount, info, &implied);
    bool marked = (info->st_flags & METADATA_MARKER) != 0;
    if (implied.uid == attr->uid && implied.gid == attr->gid && (attr->mode & ALLPERMS) == mode) {
        if (!marked) {
            return 0;
        }
        if (record_remove(mount, fd, rel) != 0) {
            return -1;
        }
        record_invalidate(mount, info);
        return host_chflags(mount, fd, rel, info->st_flags & ~METADATA_MARKER);
    }
    metadata_record record = {
        .uid = attr->uid,
        .gid = attr->gid,
        .mode = attr->mode & ALLPERMS,
    };
    if (record_write(mount, fd, rel, &record) != 0) {
        return -1;
    }
    record_invalidate(mount, info);
    if (!marked) {
        HOST_CALL(host_chflags(mount, fd, rel, info->st_flags | METADATA_MARKER));
    }
    return 0;
}

void darwin_meta_stat(const darwin_mount *mount, int fd, const char *rel, struct stat *info) {
    darwin_attr attr;
    darwin_meta_get(mount, fd, rel, info, &attr);
    info->st_uid = attr.uid;
    info->st_gid = attr.gid;
    info->st_mode = attr.mode;
    info->st_flags &= ~METADATA_MARKER;
    info->st_dev = mount->device;
}

bool darwin_meta_hidden(const char *name) {
    return name != nullptr && strcmp(name, metadata_name) == 0;
}

uint32_t darwin_meta_hidden_flags(void) {
    return METADATA_MARKER;
}
DARWIN_ENTRY(darwin_meta_hidden_flags)
