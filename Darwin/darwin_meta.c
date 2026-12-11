#include "darwin_internal.h"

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
    METADATA_VERSION = 1,
    METADATA_MARKER = 0x00000200,
    MANIFEST_VERSION = 1,
};

typedef struct {
    uint32_t version;
    uint32_t uid;
    uint32_t gid;
    uint32_t mode;
} metadata_record;

// MARK: - Manifest

typedef struct {
    char magic[4];
    uint32_t version;
    uint32_t count;
    uint32_t strings_size;
} manifest_header;

typedef struct {
    uint32_t path;
    uint32_t uid;
    uint32_t gid;
    uint32_t mode;
    uint32_t flags;
} manifest_entry;

struct darwin_manifest {
    const manifest_entry *entries;
    uint32_t count;
    const char *strings;
};

const darwin_manifest *darwin_manifest_load(const void *data, size_t size) {
    const manifest_header *header = data;
    if (size < sizeof(*header) || memcmp(header->magic, "SWDM", 4) != 0 || header->version != MANIFEST_VERSION ||
        (size - sizeof(*header)) / sizeof(manifest_entry) < header->count ||
        size - sizeof(*header) - header->count * sizeof(manifest_entry) != header->strings_size ||
        header->strings_size == 0) {
        return nullptr;
    }
    const manifest_entry *entries = (const manifest_entry *)(header + 1);
    const char *strings = (const char *)(entries + header->count);
    if (strings[header->strings_size - 1] != '\0') {
        return nullptr;
    }
    for (uint32_t index = 0; index < header->count; ++index) {
        if (entries[index].path >= header->strings_size) {
            return nullptr;
        }
    }
    darwin_manifest *manifest = malloc(sizeof(*manifest));
    *manifest = (darwin_manifest){.entries = entries, .count = header->count, .strings = strings};
    return manifest;
}

// The entry of the file at `rel` of `mount`, which shows the system directory `options.manifest_prefix`.
static const manifest_entry *manifest_find(const darwin_mount *mount, const char *rel) {
    const darwin_manifest *manifest = mount->options.manifest;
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
        int order = strcmp(manifest->strings + manifest->entries[middle].path, key);
        if (order == 0) {
            return &manifest->entries[middle];
        }
        if (order < 0) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return nullptr;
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

// The path of the file open as `fd` relative to its mount, for lookups in the manifest.
static bool rel_of_fd(const darwin_mount *mount, int fd, char rel[PATH_MAX]) {
    char path[PATH_MAX];
    if (fcntl(fd, F_GETPATH, path) != 0 || strncmp(path, mount->host, mount->host_length) != 0) {
        return false;
    }
    const char *suffix = path + mount->host_length;
    if (*suffix == '\0') {
        strcpy(rel, mount->leaf);
        return true;
    }
    if (*suffix != '/') {
        return false;
    }
    strlcpy(rel, suffix + 1, PATH_MAX);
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

static bool read_record(const darwin_mount *mount, int fd, const char *rel, metadata_record *record) {
    ssize_t length;
    if (fd >= 0) {
        length = fgetxattr(fd, metadata_name, record, sizeof(*record), 0, 0);
    } else {
        char path[PATH_MAX];
        if (!host_path(mount, rel, path)) {
            return false;
        }
        length = getxattr(path, metadata_name, record, sizeof(*record), 0, XATTR_NOFOLLOW);
    }
    return length == (ssize_t)sizeof(*record) && record->version == METADATA_VERSION;
}

void darwin_meta_get(const darwin_mount *mount, int fd, const char *rel, const struct stat *info, darwin_attr *attr) {
    switch (mount->options.metadata) {
    case DARWIN_METADATA_NONE:
        *attr = (darwin_attr){.uid = mount->options.owner, .gid = mount->options.group, .mode = info->st_mode};
        return;
    case DARWIN_METADATA_MANIFEST: {
        char path[PATH_MAX];
        if (rel == nullptr && !rel_of_fd(mount, fd, path)) {
            *attr = (darwin_attr){.mode = info->st_mode};
            return;
        }
        const manifest_entry *entry = manifest_find(mount, rel == nullptr ? path : rel);
        *attr = entry == nullptr ? (darwin_attr){.mode = info->st_mode}
                                 : (darwin_attr){.uid = entry->uid,
                                                 .gid = entry->gid,
                                                 .mode = (info->st_mode & S_IFMT) | (entry->mode & ~S_IFMT)};
        return;
    }
    case DARWIN_METADATA_XATTR: {
        default_attr(mount, info, attr);
        metadata_record record;
        if ((!mount->marker || (info->st_flags & METADATA_MARKER) != 0) && read_record(mount, fd, rel, &record)) {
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
    if (!S_ISLNK(info->st_mode) && (info->st_mode & ALLPERMS) != mode && host_chmod(mount, fd, rel, mode) != 0) {
        return -1;
    }
    darwin_attr implied;
    default_attr(mount, info, &implied);
    bool marked = (info->st_flags & METADATA_MARKER) != 0;
    if (implied.uid == attr->uid && implied.gid == attr->gid &&
        (S_ISLNK(info->st_mode) || (attr->mode & ALLPERMS) == mode)) {
        if (!marked && mount->marker) {
            return 0;
        }
        if (record_remove(mount, fd, rel) != 0) {
            return -1;
        }
        return marked ? host_chflags(mount, fd, rel, info->st_flags & ~METADATA_MARKER) : 0;
    }
    metadata_record record = {
        .version = METADATA_VERSION,
        .uid = attr->uid,
        .gid = attr->gid,
        .mode = attr->mode & ALLPERMS,
    };
    if (record_write(mount, fd, rel, &record) != 0) {
        return -1;
    }
    if (!marked && mount->marker) {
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
    info->st_flags &= ~METADATA_MARKER;
    info->st_dev = mount->device;
}

bool darwin_meta_hidden(const char *name) {
    return name != nullptr && strcmp(name, metadata_name) == 0;
}

uint32_t darwin_meta_hidden_flags(void) {
    return METADATA_MARKER;
}

bool darwin_meta_probe_marker(int fd) {
    char name[64];
    snprintf(name, sizeof(name), ".swipterm-probe-%08x", arc4random());
    int probe = openat(fd, name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (probe < 0) {
        return false;
    }
    struct stat info;
    bool kept = fchflags(probe, METADATA_MARKER) == 0 && fstat(probe, &info) == 0 &&
                (info.st_flags & METADATA_MARKER) != 0;
    close(probe);
    unlinkat(fd, name, 0);
    return kept;
}

