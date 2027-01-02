#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/root.h"
#include "runner/filesystem/vfd.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/volume.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <os/lock.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <unistd.h>

// MARK: - Paths

char *shim_getcwd(char *buffer, size_t size) {
    char guest[DARWIN_PATH_MAX];
    if (darwin_getcwd(guest) != 0) {
        return nullptr;
    }
    size_t length = strlen(guest) + 1;
    if (buffer == nullptr && size == 0) {
        size = length;
    }
    if (size < length) {
        errno = ERANGE;
        return nullptr;
    }
    if (buffer == nullptr) {
        buffer = guest_malloc(size);
        if (buffer == nullptr) {
            return nullptr;
        }
    }
    return memcpy(buffer, guest, length);
}
DARWIN_SHIM(getcwd)

char *shim_getwd(char *buffer) {
    return shim_getcwd(buffer, MAXPATHLEN);
}
DARWIN_SHIM(getwd)

static void realpath_result(darwin_node *node, char resolved[PATH_MAX]) {
    darwin_root_strip(node->guest);
    strlcpy(resolved, guest_display(node->guest), PATH_MAX);
}

// macOS leaves the resolved path of the component that failed in the buffer, and programs use it for files that they
// are about to create.
static void realpath_failure(const char *path, char resolved[PATH_MAX]) {
    char rest[PATH_MAX], target[PATH_MAX];
    if (strlcpy(rest, path, sizeof(rest)) >= sizeof(rest)) {
        return;
    }
    int links = 0;
    for (char *end = rest; *end != '\0';) {
        end += strspn(end, "/");
        end += strcspn(end, "/");
        char next = *end;
        *end = '\0';
        DARWIN_NODE(node);
        bool found = darwin_node_resolve_at(AT_FDCWD, rest, true, &node);
        if (!found && errno == ENOTDIR) {
            return;
        }
        if (found) {
            realpath_result(&node, resolved);
            if (!node.exists) {
                return;
            }
            *end = next;
            continue;
        }
        bool looped = errno == ELOOP;
        if (!darwin_node_resolve_at(AT_FDCWD, rest, false, &node)) {
            return;
        }
        ssize_t length = -1;
        if (node.exists) {
            length = darwin_node_readlink(&node, target, sizeof(target) - 1);
        }
        realpath_result(&node, resolved);
        if (looped || length < 0 || ++links > MAXSYMLINKS) {
            return;
        }
        // The target of this link has the component that failed.
        target[length] = '\0';
        *rest = '\0';
        if (*target != '/') {
            strlcpy(rest, resolved, sizeof(rest));
            *(strrchr(rest, '/') + 1) = '\0';
        }
        if (strlcat(rest, target, sizeof(rest)) >= sizeof(rest)) {
            return;
        }
        end = rest;
    }
}

char *shim_realpath(const char *path, char *resolved) {
    DARWIN_NODE(node);
    // Unlike other functions, it takes files with slashes at the end.
    char trimmed[PATH_MAX];
    size_t length = path == nullptr ? 0 : strnlen(path, PATH_MAX);
    if (length > 1 && length < PATH_MAX && path[length - 1] == '/') {
        while (length > 1 && path[length - 1] == '/') {
            --length;
        }
        memcpy(trimmed, path, length);
        trimmed[length] = '\0';
        path = trimmed;
    }
    struct stat info;
    if (!darwin_node_resolve_at(AT_FDCWD, path, true, &node) || darwin_node_stat(&node, &info) != 0) {
        if (path != nullptr && resolved != nullptr) {
            HOST_CALL((realpath_failure(path, resolved), 0));
        }
        return nullptr;
    }
    darwin_root_strip(node.guest);
    const char *display = guest_display(node.guest);
    if (resolved == nullptr) {
        return guest_strdup(display);
    }
    strlcpy(resolved, display, PATH_MAX);
    return resolved;
}
DARWIN_SHIM(realpath)

// Also returns the first directory that it made, for the caller to free.
static int shim__mkpath_np(const char *path, mode_t mode, const char **first) {
    char *made = nullptr;
    if (first != nullptr) {
        *first = nullptr;
        made = guest_strdup(path);
        if (made == nullptr) {
            return ENOMEM;
        }
        for (char *end = made; *end != '\0';) {
            end += strspn(end, "/");
            end += strcspn(end, "/");
            char separator = *end;
            struct stat info;
            *end = '\0';
            if (shim_stat(made, &info) != 0) {
                break;
            }
            *end = separator;
            if (separator == '\0') {
                guest_free(made);
                made = nullptr;
                break;
            }
        }
    }
    int error = shim_mkpath_np(path, mode);
    if (error != 0) {
        guest_free(made);
    } else if (first != nullptr) {
        *first = made;
    }
    return error;
}
DARWIN_SHIM(_mkpath_np)

// MARK: - Reading

#ifndef DARWIN_WORKER
enum : size_t { VFD_DIR_BUFFER = 32 << 10 };

typedef struct vfd_dir_pos {
    struct vfd_dir_pos *next;
    off_t block;
    size_t offset;
} vfd_dir_pos;

typedef struct vfd_dir {
    DIR base;
    struct vfd_dir *next;
    vfd_dir_pos *positions;
    off_t block;
} vfd_dir;

static os_unfair_lock vfd_dir_lock = OS_UNFAIR_LOCK_INIT;
static vfd_dir *vfd_dirs;

void darwin_directories_fork_prepare(void) {
    os_unfair_lock_lock(&vfd_dir_lock);
}

void darwin_directories_fork_done(bool child) {
    if (child) {
        vfd_dir_lock = OS_UNFAIR_LOCK_INIT;
    } else {
        os_unfair_lock_unlock(&vfd_dir_lock);
    }
}

static vfd_dir *vfd_dir_find(DIR *dir) {
    os_unfair_lock_lock(&vfd_dir_lock);
    vfd_dir *cur = vfd_dirs;
    while (cur && &cur->base != dir) {
        cur = cur->next;
    }
    os_unfair_lock_unlock(&vfd_dir_lock);
    return cur;
}

DIR *darwin_fdopendir(int fd) {
    if (!darwin_vfd_is_virtual(fd)) {
        return fdopendir(fd);
    }
    struct stat info;
    if (shim_result(darwin_vfd_fstat(fd, &info)) != 0) {
        return nullptr;
    }
    if (!S_ISDIR(info.st_mode)) {
        errno = ENOTDIR;
        return nullptr;
    }
    vfd_dir *d = runtime_calloc(1, sizeof(*d));
    char *buf = runtime_malloc(VFD_DIR_BUFFER);
    if (!d || !buf) {
        runtime_free(d);
        runtime_free(buf);
        errno = ENOMEM;
        return nullptr;
    }
    darwin_vfd_set_fd_flags(fd, darwin_vfd_get_fd_flags(fd) | FD_CLOEXEC);
    d->base.__dd_fd = fd;
    d->base.__dd_buf = buf;
    d->base.__dd_len = (int)VFD_DIR_BUFFER;
    os_unfair_lock_lock(&vfd_dir_lock);
    d->next = vfd_dirs;
    vfd_dirs = d;
    os_unfair_lock_unlock(&vfd_dir_lock);
    return &d->base;
}

static DIR *shim_fdopendir(int fd) {
    return darwin_fd_visible(fd) ? darwin_fdopendir(fd) : nullptr;
}
DARWIN_SHIM(fdopendir)

static int vfd_dir_readdir(vfd_dir *d, struct dirent **out) {
    DIR *dir = &d->base;
    for (;;) {
        if ((size_t)dir->__dd_loc >= (size_t)dir->__dd_size) {
            if (dir->__dd_flags & __DTF_ATEND) {
                return 0;
            }
            ssize_t n = darwin_vfd_getdirentries(dir->__dd_fd, dir->__dd_buf, (size_t)dir->__dd_len, &d->block);
            dir->__dd_loc = 0;
            dir->__dd_size = n > 0 ? (typeof(dir->__dd_size))n : 0;
            if (n <= 0) {
                if (n == 0) {
                    dir->__dd_flags |= __DTF_ATEND;
                }
                return (int)n;
            }
        }
        struct dirent *entry = (struct dirent *)(dir->__dd_buf + dir->__dd_loc);
        if (!entry->d_reclen) {
            return 0;
        }
        dir->__dd_loc += entry->d_reclen;
        if (entry->d_ino) {
            darwin_directory_mount_entry(dir->__dd_fd, entry);
            *out = entry;
            return 1;
        }
    }
}

static int directory_free(DIR *dir, bool keep) {
    if (!dir) {
        errno = EINVAL;
        return -1;
    }
    os_unfair_lock_lock(&vfd_dir_lock);
    vfd_dir **link = &vfd_dirs;
    vfd_dir *found = nullptr;
    while (*link) {
        if (&(*link)->base == dir) {
            found = *link;
            *link = found->next;
            break;
        }
        link = &(*link)->next;
    }
    os_unfair_lock_unlock(&vfd_dir_lock);
    int fd = dir->__dd_fd;
    if (!found) {
        if (keep) {
            int copy = darwin_fd_private(HOST_CALL(fcntl(fd, F_DUPFD_CLOEXEC, 0)));
            if (copy < 0) {
                return shim_result(copy);
            }
            dir->__dd_fd = copy;
        }
        return closedir(dir) != 0 ? -1 : keep ? fd : 0;
    }
    for (vfd_dir_pos *p = found->positions; p;) {
        vfd_dir_pos *next = p->next;
        runtime_free(p);
        p = next;
    }
    runtime_free(found->base.__dd_buf);
    runtime_free(found);
    return keep ? fd : shim_close(fd);
}

int darwin_closedir(DIR *dir) {
    return directory_free(dir, false);
}

static int shim_fdclosedir(DIR *dir) {
    return directory_free(dir, true);
}
DARWIN_SHIM(fdclosedir)

static int shim_closedir(DIR *dir) {
    return darwin_closedir(dir);
}
DARWIN_SHIM(closedir)

static long shim_telldir(DIR *dir) {
    vfd_dir *d = vfd_dir_find(dir);
    if (!d) {
        return telldir(dir);
    }
    vfd_dir_pos *item = runtime_malloc(sizeof(*item));
    if (!item) {
        return -1;
    }
    bool started = dir->__dd_size != 0;
    *item = (vfd_dir_pos){
        .next = d->positions,
        .block = started ? d->block : darwin_vfd_lseek(dir->__dd_fd, 0, SEEK_CUR),
        .offset = started ? (size_t)dir->__dd_loc : 0,
    };
    d->positions = item;
    return (long)item;
}
DARWIN_SHIM(telldir)

static void shim_seekdir(DIR *dir, long token) {
    vfd_dir *d = vfd_dir_find(dir);
    if (!d) {
        seekdir(dir, token);
        return;
    }
    for (const vfd_dir_pos *item = d->positions; item; item = item->next) {
        if ((long)item == token) {
            darwin_vfd_lseek(dir->__dd_fd, item->block, SEEK_SET);
            dir->__dd_loc = 0;
            dir->__dd_size = 0;
            dir->__dd_flags &= ~__DTF_ATEND;
            struct dirent *entry;
            while ((size_t)dir->__dd_loc < item->offset && vfd_dir_readdir(d, &entry) > 0) {}
            return;
        }
    }
}
DARWIN_SHIM(seekdir)

static void shim_rewinddir(DIR *dir) {
    vfd_dir *d = vfd_dir_find(dir);
    if (!d) {
        rewinddir(dir);
        return;
    }
    dir->__dd_flags &= ~(__DTF_SKIPREAD | __DTF_ATEND);
    darwin_vfd_lseek(dir->__dd_fd, 0, SEEK_SET);
    dir->__dd_loc = 0;
    dir->__dd_size = 0;
}
DARWIN_SHIM(rewinddir)

static int shim_dirfd(DIR *dir) {
    vfd_dir *d = vfd_dir_find(dir);
    if (d) {
        return d->base.__dd_fd;
    }
    return dirfd(dir);
}
DARWIN_SHIM(dirfd)
#else
DIR *darwin_fdopendir(int fd) {
    return fdopendir(fd);
}

int darwin_closedir(DIR *dir) {
    return closedir(dir);
}
#endif

DIR *shim_opendir(const char *path) {
    int fd = HOST_CALL(darwin_open_at(AT_FDCWD, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0));
    if (fd < 0) {
        errno = -fd;
        return nullptr;
    }
    DIR *dir;
    int result = HOST_CALL((dir = darwin_fdopendir(fd)) ? 0 : -1);
    if (!dir) {
        HOST_CALL(shim_close(fd));
        errno = -result;
    }
    return dir;
}
DARWIN_SHIM(opendir)

int darwin_readdir(DIR *dir, struct dirent **out) {
#ifndef DARWIN_WORKER
    vfd_dir *vd = vfd_dir_find(dir);
    if (vd) {
        return vfd_dir_readdir(vd, out);
    }
#endif
    int fd = HOST_CALL(dirfd(dir));
    if (!dir->__dd_loc && darwin_process_fd_directory(fd)) {
        size_t length;
        char *entries;
        int result = HOST_CALL((entries = darwin_descriptor_entries(fd, &length)) ? 0 : -1);
        if (!entries) {
            return result;
        }
        char *buffer;
        HOST_CALL((buffer = guest_malloc(MAX(length, 1))) ? 0 : -1);
        if (!buffer) {
            runtime_free(entries);
            return -ENOMEM;
        }
        memcpy(buffer, entries, length);
        runtime_free(entries);
        HOST_CALL((guest_free(dir->__dd_buf), 0));
        dir->__dd_buf = buffer;
        dir->__dd_len = (int)length;
        dir->__dd_size = length;
        dir->__dd_flags |= __DTF_SKIPREAD | __DTF_ATEND;
    }
    int result = HOST_CALL((*out = readdir(dir)) ? 1 : -1);
    if (result > 0) {
        darwin_directory_mount_entry(fd, *out);
    }
    return result;
}

struct dirent *shim_readdir(DIR *dir) {
    struct dirent *entry;
    return shim_result(darwin_readdir(dir, &entry)) > 0 ? entry : nullptr;
}
DARWIN_SHIM(readdir)

static DIR *shim___opendir2(const char *path, int) {
    return shim_opendir(path);
}
DARWIN_SHIM(__opendir2)

int shim_readdir_r(DIR *dir, struct dirent *entry, struct dirent **result) {
    struct dirent *item;
    int status = darwin_readdir(dir, &item);
    *result = status > 0 ? memcpy(entry, item, item->d_reclen) : nullptr;
    return status < 0 ? -status : 0;
}
DARWIN_SHIM(readdir_r)

// What the statistics of dirstat_np(3) consist of.
typedef struct {
    off_t total_size;
    uint64_t descendants;
} directory_statistics;

typedef struct {
    uint64_t *files;
    size_t count;
    size_t capacity;
} linked_files;

// Whether the file is new to the set.
static bool linked_files_add(linked_files *set, uint64_t file) {
    if (set->count * 2 >= set->capacity) {
        linked_files grown = {.capacity = set->capacity == 0 ? 64 : set->capacity * 2};
        grown.files = runtime_calloc(grown.capacity, sizeof(*grown.files));
        if (grown.files == nullptr) {
            return true;
        }
        for (size_t i = 0; i < set->capacity; ++i) {
            if (set->files[i] != 0) {
                linked_files_add(&grown, set->files[i]);
            }
        }
        runtime_free(set->files);
        *set = grown;
    }
    size_t slot = file % set->capacity;
    while (set->files[slot] != 0 && set->files[slot] != file) {
        slot = (slot + 1) % set->capacity;
    }
    if (set->files[slot] == file) {
        return false;
    }
    set->files[slot] = file;
    ++set->count;
    return true;
}

// Counts a file with several links once, and passes over directories that cannot be read. Takes the descriptor.
static void directory_measure(int fd, directory_statistics *statistics, linked_files *linked) {
    struct stat parent;
    DIR *listing = shim_fstat(fd, &parent) == 0 ? darwin_fdopendir(fd) : nullptr;
    if (listing == nullptr) {
        shim_close(fd);
        return;
    }
    for (struct dirent *entry; (entry = shim_readdir(listing)) != nullptr;) {
        struct stat info;
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0 ||
            shim_fstatat(fd, entry->d_name, &info, AT_SYMLINK_NOFOLLOW) != 0) {
            continue;
        }
        ++statistics->descendants;
        if (!S_ISDIR(info.st_mode)) {
            if (info.st_nlink == 1 || linked_files_add(linked, info.st_ino)) {
                statistics->total_size += info.st_blocks * 512;
            }
        } else if (info.st_dev == parent.st_dev) {
            int child = darwin_open_at(fd, entry->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
            if (child >= 0) {
                directory_measure(child, statistics, linked);
            }
        }
    }
    darwin_closedir(listing);
}

static int shim_dirstatat_np(int dirfd, const char *path, int flags, void *stats, size_t size) {
    int fd = darwin_open_at(dirfd, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    int result = -1;
    if (darwin_vfd_is_virtual(fd)) {
        // DIRSTAT_FAST_ONLY, for volumes that keep the statistics.
        if ((flags & 1) != 0) {
            HOST_CALL(shim_close(fd));
            errno = ENOTSUP;
            return -1;
        }
        directory_statistics statistics = {};
        linked_files linked = {};
        HOST_CALL((directory_measure(fd, &statistics, &linked), 0));
        runtime_free(linked.files);
        memcpy(stats, &statistics, MIN(size, sizeof(statistics)));
        return 0;
    } else {
        int (*measure)(int, const char *, int, void *, size_t) = dlsym(RTLD_DEFAULT, "dirstatat_np");
        if (measure != nullptr) {
            result = measure(fd, ".", flags, stats, size);
        } else {
            errno = ENOSYS;
        }
    }
    HOST_CALL(shim_close(fd));
    return result;
}
DARWIN_SHIM(dirstatat_np)

static int shim_dirstat_np(const char *path, int flags, void *stats, size_t size) {
    return shim_dirstatat_np(AT_FDCWD, path, flags, stats, size);
}
DARWIN_SHIM(dirstat_np)

// MARK: - Directory scanning

static void glob_closedir(void *dir) {
    darwin_closedir(dir);
}

static void *glob_opendir(const char *path) {
    return shim_opendir(path);
}

static struct dirent *glob_readdir(void *dir) {
    return shim_readdir(dir);
}

static glob_t *glob_guest(glob_t *result) {
    result->gl_opendir = glob_opendir;
    result->gl_readdir = glob_readdir;
    result->gl_closedir = glob_closedir;
    result->gl_lstat = shim_lstat;
    result->gl_stat = shim_stat;
    return result;
}

int shim_glob(const char *pattern, int flags, int (*error_function)(const char *, int), glob_t *result) {
    return glob(pattern, flags | GLOB_ALTDIRFUNC, error_function, glob_guest(result));
}
DARWIN_SHIM(glob)

int shim_glob_b(const char *pattern, int flags, int (^error_block)(const char *, int), glob_t *result) {
    return glob_b(pattern, flags | GLOB_ALTDIRFUNC, error_block, glob_guest(result));
}
DARWIN_SHIM(glob_b)

typedef int (*scan_select)(const struct dirent *);
typedef int (*scan_compare)(const struct dirent **, const struct dirent **);
typedef int (^scan_select_block)(const struct dirent *);
typedef int (^scan_compare_block)(const struct dirent **, const struct dirent **);

typedef struct {
    scan_select select;
    scan_compare compare;
    scan_select_block select_block;
    scan_compare_block compare_block;
} scan_filter;

static int scan_fd(int fd, struct dirent ***out, scan_filter filter) {
    int duplicate = HOST_CALL(shim_fcntl(fd, F_DUPFD_CLOEXEC, 0));
    if (duplicate < 0) {
        return shim_result(duplicate);
    }
    DIR *dir;
    int result = HOST_CALL((dir = darwin_fdopendir(duplicate)) ? 0 : -1);
    if (!dir) {
        HOST_CALL(shim_close(duplicate));
        return shim_result(result);
    }
    size_t count = 0;
    size_t capacity = 32;
    struct dirent **entries;
    result = HOST_CALL((entries = guest_malloc(capacity * sizeof(*entries))) ? 0 : -1);
    struct dirent *entry;
    while (result >= 0 && (result = darwin_readdir(dir, &entry)) > 0) {
        if ((filter.select && !HOST_CALL((int)(filter.select(entry) != 0))) ||
            (filter.select_block && !HOST_CALL((int)(filter.select_block(entry) != 0)))) {
            continue;
        }
        if (count == capacity) {
            struct dirent **grown;
            result = HOST_CALL((grown = guest_realloc(entries, capacity * 2 * sizeof(*entries))) ? 0 : -1);
            if (!grown) {
                break;
            }
            entries = grown;
            capacity *= 2;
        }
        struct dirent *copy;
        result = HOST_CALL((copy = guest_malloc(entry->d_reclen)) ? 0 : -1);
        if (!copy) {
            break;
        }
        memcpy(copy, entry, entry->d_reclen);
        entries[count++] = copy;
    }
    HOST_CALL(darwin_closedir(dir));
    if (result < 0) {
        while (count > 0) {
            HOST_CALL((guest_free(entries[--count]), 0));
        }
        HOST_CALL((guest_free(entries), 0));
        return shim_result(result);
    }
    if (filter.compare != nullptr) {
        HOST_CALL((qsort(entries, count, sizeof(*entries), (int (*)(const void *, const void *))filter.compare), 0));
    } else if (filter.compare_block != nullptr) {
        HOST_CALL(
            (qsort_b(entries, count, sizeof(*entries), (int (^)(const void *, const void *))filter.compare_block), 0));
    }
    *out = entries;
    return (int)count;
}

static int scan_at(int dirfd, const char *path, struct dirent ***out, scan_filter filter) {
    int fd = HOST_CALL(darwin_open_at(dirfd, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0));
    if (fd < 0) {
        return shim_result(fd);
    }
    int result = scan_fd(fd, out, filter);
    HOST_CALL(shim_close(fd));
    return result;
}

int shim_scandir(const char *path, struct dirent ***out, scan_select select, scan_compare compare) {
    return scan_at(AT_FDCWD, path, out, (scan_filter){.select = select, .compare = compare});
}
DARWIN_SHIM(scandir)

int shim_scandir_b(const char *path, struct dirent ***out, scan_select_block select, scan_compare_block compare) {
    return scan_at(AT_FDCWD, path, out, (scan_filter){.select_block = select, .compare_block = compare});
}
DARWIN_SHIM(scandir_b)

int shim_scandirat(int dirfd, const char *path, struct dirent ***out, scan_select select, scan_compare compare) {
    return scan_at(dirfd, path, out, (scan_filter){.select = select, .compare = compare});
}
DARWIN_SHIM(scandirat)

int shim_scandirat_b(int dirfd, const char *path, struct dirent ***out, scan_select_block select,
                     scan_compare_block compare) {
    return scan_at(dirfd, path, out, (scan_filter){.select_block = select, .compare_block = compare});
}
DARWIN_SHIM(scandirat_b)

int shim_fdscandir(int fd, struct dirent ***out, scan_select select, scan_compare compare) {
    return scan_fd(fd, out, (scan_filter){.select = select, .compare = compare});
}
DARWIN_SHIM(fdscandir)

int shim_fdscandir_b(int fd, struct dirent ***out, scan_select_block select, scan_compare_block compare) {
    return scan_fd(fd, out, (scan_filter){.select_block = select, .compare_block = compare});
}
DARWIN_SHIM(fdscandir_b)

int shim_getmntinfo_r_np(struct statfs **result, int mode) {
    int total = shim_getfsstat(nullptr, 0, mode);
    struct statfs *list = guest_malloc((size_t)total * sizeof(*list));
    if (list == nullptr) {
        return 0;
    }
    int capacity = total;
    total = shim_getfsstat(list, capacity * (int)sizeof(*list), mode);
    *result = list;
    return total;
}
DARWIN_SHIM(getmntinfo_r_np)

int shim_getmntinfo(struct statfs **result, int mode) {
    static struct statfs *mount_info;
    struct statfs *list = nullptr;
    int total = shim_getmntinfo_r_np(&list, mode);
    if (total == 0) {
        return 0;
    }
    guest_free(mount_info);
    mount_info = list;
    *result = list;
    return total;
}
DARWIN_SHIM(getmntinfo)
DARWIN_SHIM_AS(getmntinfo64, shim_getmntinfo)
