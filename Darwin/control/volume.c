#include "LibSwiptermDarwin.h"
#include "control/data.h"
#include "control/files.h"
#include "shared/log.h"
#include "shared/metadata.h"

#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

// The iOS and macOS SDKs ship libarchive without headers.

struct archive;
struct archive_entry;
struct archive_entry_linkresolver;

enum {
    ARCHIVE_EOF = 1,
    ARCHIVE_OK = 0,
    ARCHIVE_WARN = -20,
};

enum {
    ARCHIVE_EXTRACT_PERM = 0x0002,
    ARCHIVE_EXTRACT_TIME = 0x0004,
    ARCHIVE_EXTRACT_SECURE_SYMLINKS = 0x0100,
    ARCHIVE_EXTRACT_SECURE_NODOTDOT = 0x0200,
};

extern struct archive *archive_read_new(void);
extern int archive_read_support_filter_all(struct archive *);
extern int archive_read_support_format_tar(struct archive *);
extern int archive_read_open_fd(struct archive *, int fd, size_t block_size);
extern int archive_read_next_header(struct archive *, struct archive_entry **);
extern int archive_read_data_block(struct archive *, const void **buffer, size_t *size, int64_t *offset);
extern int64_t archive_filter_bytes(struct archive *, int);
extern int archive_read_free(struct archive *);

extern struct archive *archive_write_new(void);
extern int archive_write_add_filter_gzip(struct archive *);
extern int archive_write_set_format_pax_restricted(struct archive *);
extern int archive_write_set_format_option(struct archive *, const char *module, const char *option, const char *value);
extern int archive_write_open_fd(struct archive *, int fd);
extern struct archive *archive_write_disk_new(void);
extern int archive_write_disk_set_options(struct archive *, int flags);
extern int archive_write_header(struct archive *, struct archive_entry *);
extern ssize_t archive_write_data(struct archive *, const void *, size_t);
extern ssize_t archive_write_data_block(struct archive *, const void *, size_t, int64_t offset);
extern int archive_write_finish_entry(struct archive *);
extern int archive_write_close(struct archive *);
extern int archive_write_free(struct archive *);

extern int archive_format(struct archive *);
extern const char *archive_error_string(struct archive *);

extern struct archive_entry *archive_entry_new(void);
extern void archive_entry_free(struct archive_entry *);
extern const char *archive_entry_pathname(struct archive_entry *);
extern const char *archive_entry_hardlink(struct archive_entry *);
extern mode_t archive_entry_mode(struct archive_entry *);
extern int64_t archive_entry_uid(struct archive_entry *);
extern int64_t archive_entry_gid(struct archive_entry *);
extern void archive_entry_copy_stat(struct archive_entry *, const struct stat *);
extern void archive_entry_copy_pathname(struct archive_entry *, const char *);
extern void archive_entry_copy_symlink(struct archive_entry *, const char *);
extern void archive_entry_copy_hardlink(struct archive_entry *, const char *);
extern void archive_entry_set_mode(struct archive_entry *, mode_t);
extern void archive_entry_set_size(struct archive_entry *, int64_t);
extern void archive_entry_set_mtime(struct archive_entry *, time_t, long);

extern struct archive_entry_linkresolver *archive_entry_linkresolver_new(void);
extern void archive_entry_linkresolver_set_strategy(struct archive_entry_linkresolver *, int format);
extern void archive_entry_linkresolver_free(struct archive_entry_linkresolver *);
extern void archive_entry_linkify(struct archive_entry_linkresolver *, struct archive_entry **,
                                  struct archive_entry **);

typedef struct {
    struct archive *archive;
    darwin_mount mount;
    void *buffer;
    int64_t total;
    int64_t done;
    swipterm_darwin_progress_handler progress;
    void *context;
    char **error_message;
} transfer;

enum { TRANSFER_BUFFER = 1 << 20 };

static int transfer_failed(const transfer *state, const char *path, int code) {
    darwin_set_error(state->error_message, "%s: %s", path, strerror(code));
    return code;
}

static int archive_failed(const transfer *state, struct archive *archive) {
    darwin_set_error(state->error_message, "%s", archive_error_string(archive));
    return EIO;
}

static int transfer_report(const transfer *state) {
    double fraction = state->total > 0 ? (double)state->done / (double)state->total : 0;
    return state->progress(state->context, fraction < 0.99 ? fraction : 0.99) ? 0 : ECANCELED;
}

// MARK: - Size

// APFS keeps the size of a directory's contents once asked to.
enum : unsigned long {
    APFSIOC_MAINTAIN_DIR_STATS = 0x80084A02,
    APFSIOC_GET_DIR_STATS_EXT = 0xC0284A20,
};

enum : uint64_t { APFS_DIR_STATS_FAST_PATH = 1 };

typedef struct {
    uint64_t flags;
    uint64_t reserved;
    uint64_t children;
    int64_t size;
    uint64_t generation;
} apfs_dir_stats;

static int size_maintain(const char *data_path) {
    uint64_t flags = 0;
    return fsctl(data_path, APFSIOC_MAINTAIN_DIR_STATS, &flags, 0) == 0 ? 0 : errno;
}

static bool fsctl_unavailable(int error) {
    return error == EPERM || error == EACCES || error == ENOTSUP;
}

enum : fsobj_type_t { ENTRY_REGULAR = 1, ENTRY_DIRECTORY = 2, ENTRY_SYMLINK = 5 };

enum {
    SIZE_BUFFER = 32 * 1024,
    SIZE_IDENTITY = ATTR_CMN_DEVID | ATTR_CMN_FILEID,
    SIZE_FILE_ATTRS = ATTR_FILE_LINKCOUNT | ATTR_FILE_DATALENGTH,
};

typedef struct {
    uint32_t length;
    attribute_set_t returned;
    uint32_t error;
    attrreference_t name;
    dev_t device;
    fsobj_type_t type;
    ino_t inode;

    union {
        uint32_t children;
        uint32_t links;
    };

    off_t size;
} __attribute__((packed)) size_entry;

typedef struct {
    CFMutableSetRef links;
    int64_t total;
    char **error_message;
} size_scan;

static int size_file(size_scan *scan, dev_t device, ino_t inode, uint32_t links, off_t size) {
    if (links > 1) {
        uint64_t id[] = {(uint64_t)device, inode};
        CFDataRef key = CFDataCreate(nullptr, (const UInt8 *)id, sizeof(id));
        if (key == nullptr) {
            return ENOMEM;
        }
        if (CFSetContainsValue(scan->links, key)) {
            CFRelease(key);
            return 0;
        }
        CFSetAddValue(scan->links, key);
        CFRelease(key);
    }
    scan->total += size;
    return 0;
}

static int size_directory(size_scan *scan, int parent, const char *name) {
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return darwin_error(scan->error_message, "open", name, errno);
    }
    struct attrlist attrs = {
        .bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_ERROR | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE | SIZE_IDENTITY,
        .dirattr = ATTR_DIR_ENTRYCOUNT,
        .fileattr = SIZE_FILE_ATTRS,
    };
    char *buffer = malloc(SIZE_BUFFER);
    int error = buffer == nullptr ? ENOMEM : 0;
    while (error == 0) {
        int count = getattrlistbulk(fd, &attrs, buffer, SIZE_BUFFER, FSOPT_PACK_INVAL_ATTRS);
        if (count <= 0) {
            error = count < 0 ? errno : 0;
            break;
        }
        const char *cursor = buffer;
        for (int i = 0; i < count && error == 0; ++i) {
            const size_entry *entry = (const size_entry *)cursor;
            cursor += entry->length;
            if (entry->error || !(entry->returned.commonattr & ATTR_CMN_NAME)) {
                error = entry->error ? entry->error : EIO;
                break;
            }
            const char *child = (const char *)entry + offsetof(size_entry, name) + entry->name.attr_dataoffset;
            if (entry->type == ENTRY_DIRECTORY) {
                if (!(entry->returned.dirattr & ATTR_DIR_ENTRYCOUNT) || entry->children) {
                    error = size_directory(scan, fd, child);
                }
                continue;
            }
            if (entry->returned.commonattr & ATTR_CMN_OBJTYPE) {
                if (entry->type != ENTRY_REGULAR && entry->type != ENTRY_SYMLINK) {
                    continue;
                }
                if ((entry->returned.commonattr & SIZE_IDENTITY) == SIZE_IDENTITY &&
                    entry->returned.fileattr == SIZE_FILE_ATTRS) {
                    error = size_file(scan, entry->device, entry->inode, entry->links, entry->size);
                    continue;
                }
            }
            struct stat st;
            if (fstatat(fd, child, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                error = darwin_error(scan->error_message, "read", child, errno);
            } else if (S_ISDIR(st.st_mode)) {
                error = size_directory(scan, fd, child);
            } else if (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)) {
                error = size_file(scan, st.st_dev, st.st_ino, st.st_nlink, st.st_size);
            }
        }
    }
    free(buffer);
    close(fd);
    return darwin_error(scan->error_message, "read", name, error);
}

static int tree_size(const char *data_path, int64_t *size_out, char **error_message) {
    size_scan scan = {
        .links = CFSetCreateMutable(nullptr, 0, &kCFTypeSetCallBacks),
        .error_message = error_message,
    };
    if (scan.links == nullptr) {
        return darwin_error(error_message, "read", data_path, ENOMEM);
    }
    int error = size_directory(&scan, AT_FDCWD, data_path);
    CFRelease(scan.links);
    if (error == 0) {
        *size_out = scan.total;
    }
    return error;
}

// iOS sandboxes deny system-fsctl for APFS directory stats (observed on iPadOS 27.2.1 24B156).
int swipterm_darwin_data_create(const char *data_path, char **error_message) {
    if (mkdir(data_path, 0755) != 0) {
        return darwin_error(error_message, "create", data_path, errno);
    }
    int error = size_maintain(data_path);
    if (error != 0 && !fsctl_unavailable(error)) {
        rmdir(data_path);
        return darwin_error(error_message, "maintain the size of", data_path, error);
    }
    return 0;
}

int swipterm_darwin_data_size(const char *data_path, int64_t *size_out, char **error_message) {
    apfs_dir_stats stats = {.flags = APFS_DIR_STATS_FAST_PATH};
    int error = fsctl(data_path, APFSIOC_GET_DIR_STATS_EXT, &stats, 0) == 0 ? 0 : errno;
    if (error == ENOTSUP) {
        error = size_maintain(data_path);
        if (error == 0) {
            stats = (apfs_dir_stats){.flags = APFS_DIR_STATS_FAST_PATH};
            error = fsctl(data_path, APFSIOC_GET_DIR_STATS_EXT, &stats, 0) == 0 ? 0 : errno;
        }
    }
    if (error != 0) {
        return fsctl_unavailable(error) ? tree_size(data_path, size_out, error_message)
                                        : darwin_error(error_message, "read the size of", data_path, error);
    }
    *size_out = stats.size;
    return 0;
}

// MARK: - Export

static int export_content(transfer *state, const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return transfer_failed(state, path, errno);
    }
    int error = 0;
    ssize_t length;
    while (error == 0 && (length = read(fd, state->buffer, TRANSFER_BUFFER)) != 0) {
        if (length < 0) {
            error = transfer_failed(state, path, errno);
        } else if (archive_write_data(state->archive, state->buffer, (size_t)length) < 0) {
            error = archive_failed(state, state->archive);
        } else {
            state->done += length;
            error = transfer_report(state);
        }
    }
    close(fd);
    return error;
}

static int export_file(transfer *state, struct archive_entry_linkresolver *links, const char *path, const char *rel,
                       const struct stat *file) {
    struct stat info = *file;
    darwin_attr attr;
    darwin_meta_get(&state->mount, -1, rel, &info, &attr);
    info.st_uid = attr.uid;
    info.st_gid = attr.gid;
    info.st_mode = attr.mode;
    info.st_flags = 0;
    char target[PATH_MAX];
    if (S_ISLNK(info.st_mode)) {
        ssize_t length = readlink(path, target, sizeof(target) - 1);
        if (length < 0) {
            return transfer_failed(state, path, errno);
        }
        target[length] = '\0';
    }
    struct archive_entry *entry = archive_entry_new();
    archive_entry_copy_stat(entry, &info);
    archive_entry_copy_pathname(entry, rel);
    if (S_ISLNK(info.st_mode)) {
        archive_entry_copy_symlink(entry, target);
    }
    struct archive_entry *deferred = nullptr;
    archive_entry_linkify(links, &entry, &deferred);
    int error = 0;
    if (archive_write_header(state->archive, entry) < ARCHIVE_WARN) {
        error = archive_failed(state, state->archive);
    } else if (S_ISREG(info.st_mode) && archive_entry_hardlink(entry) == nullptr) {
        error = export_content(state, path);
    }
    archive_entry_free(entry);
    return error != 0 ? error : transfer_report(state);
}

static int name_order(const FTSENT **left, const FTSENT **right) {
    return strcmp((*left)->fts_name, (*right)->fts_name);
}

static int export_tree(transfer *state) {
    char *const roots[] = {(char *)state->mount.host, nullptr};
    FTS *tree = fts_open(roots, FTS_PHYSICAL | FTS_NOCHDIR, name_order);
    if (tree == nullptr) {
        return transfer_failed(state, state->mount.host, errno);
    }
    struct archive_entry_linkresolver *links = archive_entry_linkresolver_new();
    archive_entry_linkresolver_set_strategy(links, archive_format(state->archive));
    int error = 0;
    while (error == 0) {
        errno = 0;
        FTSENT *file = fts_read(tree);
        if (file == nullptr) {
            error = errno == 0 ? 0 : transfer_failed(state, state->mount.host, errno);
            break;
        }
        if (file->fts_info == FTS_DNR || file->fts_info == FTS_ERR || file->fts_info == FTS_NS) {
            error = transfer_failed(state, file->fts_path, file->fts_errno);
        } else if (file->fts_level > 0 && file->fts_info != FTS_DP && !S_ISSOCK(file->fts_statp->st_mode)) {
            error = export_file(state, links, file->fts_path, file->fts_path + state->mount.host_length + 1,
                                file->fts_statp);
        }
    }
    archive_entry_linkresolver_free(links);
    fts_close(tree);
    return error;
}

static int export_added(transfer *state, const swipterm_darwin_export_file *file) {
    struct archive_entry *entry = archive_entry_new();
    archive_entry_copy_pathname(entry, file->path);
    archive_entry_set_mode(entry, S_IFREG | 0644);
    archive_entry_set_size(entry, (int64_t)file->size);
    archive_entry_set_mtime(entry, time(nullptr), 0);
    int status = archive_write_header(state->archive, entry);
    archive_entry_free(entry);
    return status < ARCHIVE_WARN || archive_write_data(state->archive, file->content, file->size) < 0
               ? archive_failed(state, state->archive)
               : 0;
}

static int export_archive(transfer *state, int fd, const swipterm_darwin_export_file *files, size_t count) {
    state->archive = archive_write_new();
    if (archive_write_add_filter_gzip(state->archive) != ARCHIVE_OK ||
        archive_write_set_format_pax_restricted(state->archive) != ARCHIVE_OK ||
        archive_write_set_format_option(state->archive, "pax", "hdrcharset", "BINARY") != ARCHIVE_OK ||
        archive_write_open_fd(state->archive, fd) != ARCHIVE_OK) {
        return archive_failed(state, state->archive);
    }
    int error = 0;
    for (size_t i = 0; error == 0 && i < count; ++i) {
        error = export_added(state, &files[i]);
    }
    if (error == 0) {
        error = export_tree(state);
    }
    if (error == 0 && archive_write_close(state->archive) != ARCHIVE_OK) {
        error = archive_failed(state, state->archive);
    }
    return error;
}

int swipterm_darwin_data_export(const char *data_path, const char *archive_path,
                                const swipterm_darwin_export_file *files, size_t count,
                                swipterm_darwin_progress_handler progress, void *context, char **error_message) {
    transfer state = {.progress = progress, .context = context, .error_message = error_message};
    int error = darwin_data_mount_open(data_path, &state.mount, error_message);
    if (error == 0 && flock(state.mount.fd, LOCK_SH | LOCK_NB) != 0) {
        error = darwin_error(error_message, "lock", data_path, errno);
    }
    if (error == 0) {
        error = swipterm_darwin_data_size(data_path, &state.total, error_message);
    }
    if (error == 0) {
        int fd = open(archive_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0) {
            error = transfer_failed(&state, archive_path, errno);
        } else {
            state.buffer = malloc(TRANSFER_BUFFER);
            error = export_archive(&state, fd, files, count);
            archive_write_free(state.archive);
            free(state.buffer);
            if (close(fd) != 0 && error == 0) {
                error = transfer_failed(&state, archive_path, errno);
            }
            if (error != 0) {
                unlink(archive_path);
            }
        }
    }
    darwin_data_mount_close(&state.mount);
    return error;
}

// MARK: - Import

static int import_content(transfer *state, struct archive *disk) {
    const void *bytes;
    size_t size;
    int64_t offset;
    int status;
    while ((status = archive_read_data_block(state->archive, &bytes, &size, &offset)) == ARCHIVE_OK) {
        if (archive_write_data_block(disk, bytes, size, offset) < ARCHIVE_WARN) {
            return archive_failed(state, disk);
        }
        state->done = archive_filter_bytes(state->archive, -1);
        int error = transfer_report(state);
        if (error != 0) {
            return error;
        }
    }
    return status == ARCHIVE_EOF ? 0 : archive_failed(state, state->archive);
}

static int import_entry(transfer *state, struct archive *disk, struct archive_entry *entry) {
    const char *name = archive_entry_pathname(entry);
    const char *link = archive_entry_hardlink(entry);
    char path[PATH_MAX];
    char target[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/%s", state->mount.host, name) >= PATH_MAX ||
        (link != nullptr && snprintf(target, sizeof(target), "%s/%s", state->mount.host, link) >= PATH_MAX)) {
        return transfer_failed(state, name, ENAMETOOLONG);
    }
    darwin_attr attr = {
        .uid = (uid_t)archive_entry_uid(entry),
        .gid = (gid_t)archive_entry_gid(entry),
        .mode = archive_entry_mode(entry),
    };
    archive_entry_copy_pathname(entry, path);
    archive_entry_set_mode(entry, (attr.mode & S_IFMT) | darwin_meta_host_mode(attr.mode));
    if (link != nullptr) {
        archive_entry_copy_hardlink(entry, target);
    }
    if (archive_write_header(disk, entry) < ARCHIVE_WARN) {
        return archive_failed(state, disk);
    }
    int error = import_content(state, disk);
    if (error != 0) {
        return error;
    }
    if (archive_write_finish_entry(disk) < ARCHIVE_WARN) {
        return archive_failed(state, disk);
    }
    if (link != nullptr) {
        return 0;
    }
    const char *rel = path + state->mount.host_length + 1;
    struct stat info;
    return fstatat(state->mount.fd, rel, &info, AT_SYMLINK_NOFOLLOW) == 0 &&
                   darwin_meta_set(&state->mount, -1, rel, &info, &attr) == 0
               ? 0
               : transfer_failed(state, path, errno);
}

static int import_archive(transfer *state, int fd) {
    state->archive = archive_read_new();
    archive_read_support_filter_all(state->archive);
    archive_read_support_format_tar(state->archive);
    if (archive_read_open_fd(state->archive, fd, TRANSFER_BUFFER) != ARCHIVE_OK) {
        return archive_failed(state, state->archive);
    }
    struct archive *disk = archive_write_disk_new();
    archive_write_disk_set_options(disk, ARCHIVE_EXTRACT_PERM | ARCHIVE_EXTRACT_TIME | ARCHIVE_EXTRACT_SECURE_SYMLINKS |
                                             ARCHIVE_EXTRACT_SECURE_NODOTDOT);
    struct archive_entry *entry;
    int status = ARCHIVE_OK;
    int error = 0;
    while (error == 0 && (status = archive_read_next_header(state->archive, &entry)) != ARCHIVE_EOF) {
        error = status < ARCHIVE_WARN ? archive_failed(state, state->archive) : import_entry(state, disk, entry);
    }
    // Closing restores the times of the directories.
    if (error == 0 && archive_write_close(disk) != ARCHIVE_OK) {
        error = archive_failed(state, disk);
    }
    archive_write_free(disk);
    return error;
}

int swipterm_darwin_data_import(const char *archive_path, const char *data_path,
                                swipterm_darwin_progress_handler progress, void *context, char **error_message) {
    transfer state = {.progress = progress, .context = context, .error_message = error_message};
    int fd = open(archive_path, O_RDONLY | O_CLOEXEC);
    struct stat info;
    if (fd < 0 || fstat(fd, &info) != 0) {
        int error = transfer_failed(&state, archive_path, errno);
        if (fd >= 0) {
            close(fd);
        }
        return error;
    }
    state.total = info.st_size;
    int error = swipterm_darwin_data_create(data_path, error_message);
    if (error == 0) {
        error = darwin_data_mount_open(data_path, &state.mount, error_message);
        if (error == 0) {
            error = import_archive(&state, fd);
            archive_read_free(state.archive);
        }
        darwin_data_mount_close(&state.mount);
        if (error != 0) {
            darwin_remove_tree(data_path);
        }
    }
    close(fd);
    return error;
}
