#include "darwin_namespace.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/xattr.h>
#include <unistd.h>

// Guest owner and permissions that the host file cannot carry. Files that carry the attribute also carry the marker
// flag, an st_flags bit that APFS keeps but gives no meaning, so that stat tells which files need the lookup.
static const char metadata_name[] = "com.swipterm.metadata";

enum : uint32_t {
    METADATA_MARKER = 0x00000200,
    MANIFEST_VERSION = 1,
};

typedef struct {
    uint32_t uid;
    uint32_t gid;
    uint32_t mode;
} metadata_record;

typedef union {
    metadata_record current;
    struct {
        uint32_t version;
        metadata_record record;
    } v1;
} metadata_storage;

// MARK: - Manifest

const darwin_manifest *darwin_manifest_load(const void *data, size_t size) {
    const darwin_manifest *header = data;
    if (size < sizeof(*header) || memcmp(header->magic, "SWDM", 4) != 0 || header->version != MANIFEST_VERSION ||
        size - sizeof(*header) != header->count * sizeof(darwin_manifest_entry) + header->strings_size ||
        header->strings_size == 0 || ((const char *)data)[size - 1] != '\0') {
        return nullptr;
    }
    return header;
}

bool darwin_manifest_attr(const darwin_mount *mount, const char *rel, darwin_attr *attr) {
    const darwin_manifest *manifest = mount->manifest;
    const char *strings = (const char *)&manifest->entries[manifest->count];
    const char *prefix = mount->options.manifest_prefix;
    char path[PATH_MAX];
    if (prefix != nullptr && prefix[0] != '\0') {
        snprintf(path, sizeof(path), strcmp(rel, ".") == 0 ? "%s" : "%s/%s", prefix, rel);
        rel = path;
    }
    const char *key = strcmp(rel, ".") == 0 ? "" : rel;
    uint32_t low = 0;
    uint32_t high = manifest->count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        const darwin_manifest_entry *entry = &manifest->entries[middle];
        int order = strcmp(strings + entry->path, key);
        if (order == 0) {
            *attr = (darwin_attr){.uid = entry->uid, .gid = entry->gid, .mode = entry->mode};
            return true;
        }
        if (order < 0) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return false;
}

// MARK: - Host files

static uid_t host_uid;
static gid_t host_gid;
static pthread_once_t host_once = PTHREAD_ONCE_INIT;

static void host_ids_load(void) {
    host_uid = getuid();
    host_gid = getgid();
}

// The host path of the file at `rel` in `mount`. Returns false with errno ENAMETOOLONG.
static bool host_path(const darwin_mount *mount, const char *rel, char path[PATH_MAX]) {
    int length = !mount->directory || strcmp(rel, ".") == 0 ? snprintf(path, PATH_MAX, "%s", mount->host)
                                                              : snprintf(path, PATH_MAX, "%s/%s", mount->host, rel);
    if (length >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return false;
    }
    return true;
}

static void default_attr(const darwin_mount *mount, const struct stat *info, darwin_attr *attr) {
    pthread_once(&host_once, host_ids_load);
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
    pthread_mutex_t lock;
    metadata_entry directories[METADATA_BUCKETS];
    metadata_entry files[METADATA_BUCKETS];
};

struct darwin_meta_cache *darwin_meta_cache_create(void) {
    struct darwin_meta_cache *cache = calloc(1, sizeof(*cache));
    if (cache) {
        pthread_mutex_init(&cache->lock, nullptr);
    }
    return cache;
}

void darwin_meta_cache_free(struct darwin_meta_cache *cache) {
    if (cache) {
        pthread_mutex_destroy(&cache->lock);
        free(cache);
    }
}

#if DARWIN_RUNNER
void darwin_meta_cache_locks(const darwin_mounts *mounts, bool lock) {
    for (size_t i = 0; i < mounts->count; ++i) {
        struct darwin_meta_cache *cache = mounts->entries[lock ? i : mounts->count - i - 1]->metadata_cache;
        if (cache) {
            if (lock) {
                pthread_mutex_lock(&cache->lock);
            } else {
                pthread_mutex_unlock(&cache->lock);
            }
        }
    }
}
#endif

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
        pthread_mutex_lock(&mount->metadata_cache->lock);
        entry->valid = false;
        entry->revision++;
        pthread_mutex_unlock(&mount->metadata_cache->lock);
    }
}

static bool record_decode(const metadata_storage *value, ssize_t length, const char *rel, ino_t inode,
                          metadata_record *record) {
    if (length == (ssize_t)sizeof(value->current)) {
        *record = value->current;
        return true;
    }
    if (length == (ssize_t)sizeof(value->v1) && value->v1.version == 1) {
        *record = value->v1.record;
        return true;
    }
    if (length >= 0 || errno == ERANGE) {
        static _Atomic(ino_t) reported[METADATA_BUCKETS];
        size_t slot = (inode + (size_t)length) % METADATA_BUCKETS;
        if (atomic_exchange_explicit(&reported[slot], inode, memory_order_relaxed) != inode) {
            if (length == (ssize_t)sizeof(value->v1)) {
                darwin_log("%s: unsupported %s version %u, using default permissions\n", rel, metadata_name,
                           value->v1.version);
            } else {
                darwin_log("%s: unsupported %s length %s%zu, using default permissions\n", rel, metadata_name,
                           length < 0 ? ">" : "", length < 0 ? sizeof(*value) : (size_t)length);
            }
        }
    }
    *record = (metadata_record){};
    return false;
}

static bool read_record(const darwin_mount *mount, int fd, const char *rel, const struct stat *info,
                        metadata_record *record) {
    metadata_entry *entry = cache_entry(mount, info);
    metadata_key key = record_key(info);
    uint32_t revision = 0;
    if (entry != nullptr) {
        pthread_mutex_lock(&mount->metadata_cache->lock);
        if (entry->valid && memcmp(&key, &entry->key, sizeof(key)) == 0) {
            *record = entry->record;
            bool present = entry->present;
            pthread_mutex_unlock(&mount->metadata_cache->lock);
            return present;
        }
        revision = entry->revision;
        pthread_mutex_unlock(&mount->metadata_cache->lock);
    }
    if (fd < 0 && mount->directory && strcmp(rel, ".") == 0) {
        fd = mount->fd;
    }
    char path[PATH_MAX];
    metadata_storage value;
    ssize_t length = -1;
    if (fd >= 0) {
        length = fgetxattr(fd, metadata_name, &value, sizeof(value), 0, 0);
    } else if (host_path(mount, rel, path)) {
        length = getxattr(path, metadata_name, &value, sizeof(value), 0, XATTR_NOFOLLOW);
    }
    bool present = record_decode(&value, length, rel, info->st_ino, record);
    if (entry != nullptr) {
        pthread_mutex_lock(&mount->metadata_cache->lock);
        if (entry->revision == revision) {
            entry->key = key;
            entry->record = *record;
            entry->present = present;
            entry->valid = true;
        }
        pthread_mutex_unlock(&mount->metadata_cache->lock);
    }
    return present;
}

void darwin_meta_get(const darwin_mount *mount, int fd, const char *rel, const struct stat *info, darwin_attr *attr) {
    switch (mount->options.metadata) {
    case DARWIN_METADATA_NONE:
        *attr = (darwin_attr){.uid = mount->options.owner, .gid = mount->options.group, .mode = info->st_mode};
#if DARWIN_RUNNER
        if (mount->options.flags & MNT_IGNORE_OWNERSHIP) {
            const darwin_cred *cred = darwin_cred_current();
            attr->uid = cred->uid;
            attr->gid = cred->groups[0];
        }
#endif
        return;
    case DARWIN_METADATA_MANIFEST: {
        if (darwin_manifest_attr(mount, rel, attr)) {
            attr->mode = (info->st_mode & S_IFMT) | (attr->mode & ~S_IFMT);
        } else {
            *attr = (darwin_attr){.mode = info->st_mode};
        }
        return;
    }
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
    return host_path(mount, rel, path) ? lchflags(path, flags) : -1;
}

static int record_write(const darwin_mount *mount, int fd, const char *rel, const metadata_record *record) {
    if (fd >= 0) {
        return fsetxattr(fd, metadata_name, record, sizeof(*record), 0, 0);
    }
    char path[PATH_MAX];
    return host_path(mount, rel, path) ? setxattr(path, metadata_name, record, sizeof(*record), 0, XATTR_NOFOLLOW)
                                       : -1;
}

static int record_remove(const darwin_mount *mount, int fd, const char *rel) {
    int result;
    if (fd >= 0) {
        result = fremovexattr(fd, metadata_name, 0);
    } else {
        char path[PATH_MAX];
        result = host_path(mount, rel, path) ? removexattr(path, metadata_name, XATTR_NOFOLLOW) : -1;
    }
    return result != 0 && errno == ENOATTR ? 0 : result;
}

int darwin_meta_set(const darwin_mount *mount, int fd, const char *rel, const struct stat *info,
                    const darwin_attr *attr) {
    switch (mount->options.metadata) {
    case DARWIN_METADATA_MANIFEST:
        errno = EROFS;
        return -1;
    case DARWIN_METADATA_NONE:
        if ((info->st_mode & ALLPERMS) == (attr->mode & ACCESSPERMS)) {
            return 0;
        }
        return host_chmod(mount, fd, rel, attr->mode & ACCESSPERMS);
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
        host_chflags(mount, fd, rel, info->st_flags | METADATA_MARKER);
    }
    return 0;
}

void darwin_meta_stat(const darwin_mount *mount, int fd, const char *rel, struct stat *info) {
    darwin_attr attr;
    darwin_meta_get(mount, fd, rel, info, &attr);
    info->st_uid = attr.uid;
    info->st_gid = attr.gid;
    info->st_mode = attr.mode;
    info->st_flags = (info->st_flags & ~METADATA_MARKER) | mount->options.file_flags;
    info->st_dev = mount->device;
}

bool darwin_meta_hidden(const char *name) {
    return name != nullptr && strcmp(name, metadata_name) == 0;
}

uint32_t darwin_meta_hidden_flags(void) {
    return METADATA_MARKER;
}

