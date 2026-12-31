#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/root.h"
#include "runner/filesystem/vfd.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/files.h"
#include "shared/hold.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <os/lock.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <unistd.h>

extern int pthread_chdir_np(const char *);
extern int pthread_fchdir_np(int);
extern ssize_t __getdirentries64(int, char *, size_t, off_t *);

// MARK: - Working directory

void darwin_leave_host_directory(bool thread) {
    char directory[PATH_MAX];
    strlcpy(directory, darwin_runtime.run_path, sizeof(directory));
    if (strlcat(directory, "/cwd", sizeof(directory)) < sizeof(directory)) {
        thread ? pthread_chdir_np(directory) : chdir(directory);
    }
}

static int enter_directory(int fd, bool thread) {
    darwin_vfd_file file;
    if (darwin_vfd_get_file(fd, &file)) {
        int result = darwin_vfd_set_cwd(&file, thread);
        if (result == 0) {
            darwin_leave_host_directory(thread);
        }
        return result;
    }
    int result = thread ? pthread_fchdir_np(fd) : fchdir(fd);
    if (result == 0) {
        darwin_vfd_clear_cwd(thread);
    }
    return result;
}

static int change_directory(int fd, bool thread) {
    struct stat info;
    if (shim_fstat(fd, &info) != 0) {
        return -1;
    }
    if (!S_ISDIR(info.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    darwin_attr attr = darwin_attr_from(&info);
    if (!darwin_cred_permits(darwin_cred_current(), &attr, X_OK, true)) {
        errno = EACCES;
        return -1;
    }
    return enter_directory(fd, thread);
}

static int change_path(const char *path, bool thread) {
    int fd = darwin_open_at(AT_FDCWD, path, O_SEARCH | O_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    int result = enter_directory(fd, thread);
    darwin_close_keep_errno(fd);
    return result;
}

int shim_chdir(const char *path) {
    return change_path(path, false);
}
DARWIN_SHIM(chdir)

int shim_fchdir(int fd) {
    return change_directory(fd, false);
}
DARWIN_SHIM(fchdir)

int shim_pthread_chdir_np(const char *path) {
    return change_path(path, true);
}
DARWIN_SHIM(pthread_chdir_np)
DARWIN_SHIM_AS(__pthread_chdir, shim_pthread_chdir_np)

int shim_pthread_fchdir_np(int fd) {
    if (fd == -1) {
        darwin_vfd_clear_cwd(true);
        return pthread_fchdir_np(-1);
    }
    return change_directory(fd, true);
}
DARWIN_SHIM(pthread_fchdir_np)
DARWIN_SHIM_AS(__pthread_fchdir, shim_pthread_fchdir_np)

char *shim_getcwd(char *buffer, size_t size) {
    char host[PATH_MAX];
    char guest[DARWIN_PATH_MAX];
    int vfd_res = darwin_vfd_getcwd(guest, sizeof(guest));
    if (vfd_res < 0) {
        return nullptr;
    }
    if (vfd_res != 0) {
        if (getcwd(host, sizeof(host)) == nullptr) {
            return nullptr;
        }
        if (!darwin_path_to_guest(host, guest)) {
            errno = ENOENT;
            return nullptr;
        }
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
        buffer = malloc(size);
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

int shim_chroot(const char *path) {
    if (darwin_cred_current()->uid != 0) {
        errno = EPERM;
        return -1;
    }
    DARWIN_NODE(node);
    struct stat info;
    if (!darwin_node_resolve_at(AT_FDCWD, path, true, &node) || darwin_node_stat(&node, &info) != 0) {
        return -1;
    }
    if (!S_ISDIR(info.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    int error = darwin_root_set(node.guest);
    if (error) {
        errno = error;
        return -1;
    }
    return 0;
}
DARWIN_SHIM(chroot)

// MARK: - Reading

static void directory_mount_entry(int fd, struct dirent *entry);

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

static vfd_dir *vfd_dir_find(DIR *dir) {
    darwin_unfair_lock(&vfd_dir_lock);
    vfd_dir *cur = vfd_dirs;
    while (cur && &cur->base != dir) {
        cur = cur->next;
    }
    darwin_unfair_unlock(&vfd_dir_lock);
    return cur;
}

DIR *darwin_fdopendir(int fd) {
    if (!darwin_vfd_is_virtual(fd)) {
        return fdopendir(fd);
    }
    struct stat info;
    if (darwin_vfd_fstat(fd, &info) != 0) {
        return nullptr;
    }
    if (!S_ISDIR(info.st_mode)) {
        errno = ENOTDIR;
        return nullptr;
    }
    vfd_dir *d = calloc(1, sizeof(*d));
    char *buf = malloc(VFD_DIR_BUFFER);
    if (!d || !buf) {
        free(d);
        free(buf);
        errno = ENOMEM;
        return nullptr;
    }
    darwin_vfd_set_fd_flags(fd, darwin_vfd_get_fd_flags(fd) | FD_CLOEXEC);
    d->base.__dd_fd = fd;
    d->base.__dd_buf = buf;
    d->base.__dd_len = (int)VFD_DIR_BUFFER;
    darwin_unfair_lock(&vfd_dir_lock);
    d->next = vfd_dirs;
    vfd_dirs = d;
    darwin_unfair_unlock(&vfd_dir_lock);
    return &d->base;
}

static DIR *shim_fdopendir(int fd) {
    return darwin_fd_visible(fd) ? darwin_fdopendir(fd) : nullptr;
}
DARWIN_SHIM(fdopendir)

static struct dirent *vfd_dir_readdir(vfd_dir *d) {
    DIR *dir = &d->base;
    for (;;) {
        if ((size_t)dir->__dd_loc >= (size_t)dir->__dd_size) {
            if (dir->__dd_flags & __DTF_ATEND) {
                return nullptr;
            }
            d->block = darwin_vfd_lseek(dir->__dd_fd, 0, SEEK_CUR);
            off_t base;
            ssize_t n = darwin_vfd_getdirentries(dir->__dd_fd, dir->__dd_buf, (size_t)dir->__dd_len, &base);
            dir->__dd_loc = 0;
            dir->__dd_size = n > 0 ? (typeof(dir->__dd_size))n : 0;
            if (n <= 0) {
                if (n == 0) {
                    dir->__dd_flags |= __DTF_ATEND;
                }
                return nullptr;
            }
        }
        struct dirent *entry = (struct dirent *)(dir->__dd_buf + dir->__dd_loc);
        if (!entry->d_reclen) {
            return nullptr;
        }
        dir->__dd_loc += entry->d_reclen;
        if (entry->d_ino) {
            directory_mount_entry(dir->__dd_fd, entry);
            return entry;
        }
    }
}

static int directory_free(DIR *dir, bool keep) {
    if (!dir) {
        errno = EINVAL;
        return -1;
    }
    darwin_unfair_lock(&vfd_dir_lock);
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
    darwin_unfair_unlock(&vfd_dir_lock);
    int fd = dir->__dd_fd;
    if (!found) {
        if (keep && (dir->__dd_fd = darwin_fd_private(fcntl(fd, F_DUPFD_CLOEXEC, 0))) < 0) {
            dir->__dd_fd = fd;
            return -1;
        }
        return closedir(dir) != 0 ? -1 : keep ? fd : 0;
    }
    for (vfd_dir_pos *p = found->positions; p;) {
        vfd_dir_pos *next = p->next;
        free(p);
        p = next;
    }
    free(found->base.__dd_buf);
    free(found);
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
    vfd_dir_pos *item = malloc(sizeof(*item));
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
            while ((size_t)dir->__dd_loc < item->offset && vfd_dir_readdir(d)) {}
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
    int fd = darwin_open_at(AT_FDCWD, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (fd < 0) {
        return nullptr;
    }
    DIR *dir = darwin_fdopendir(fd);
    if (dir == nullptr) {
        darwin_close_keep_errno(fd);
    }
    return dir;
}
DARWIN_SHIM(opendir)

static bool process_fd_directory(int fd) {
    if (darwin_vfd_is_virtual(fd)) {
        return false;
    }
    DARWIN_NODE(node);
    return darwin_fd_resolve(fd, &node, true) && node.mount->options.fd_directory == DARWIN_FD_DIR_PROCESS;
}

enum : size_t { FD_ENTRY_SIZE = (offsetof(struct dirent, d_name) + sizeof("2147483647") + 7) & ~7 };

static char *descriptor_entries(int directory, size_t *length) {
    int saved = errno;
    darwin_fd_info *files;
    int count = darwin_fd_list(&files);
    if (count < 0) {
        return nullptr;
    }
    char *buffer = calloc((size_t)count + 2, FD_ENTRY_SIZE);
    if (!buffer) {
        free(files);
        return nullptr;
    }
    size_t used = 0;
    for (int index = -2; index < count; ++index) {
        struct dirent *entry = (struct dirent *)(buffer + used);
        struct stat info;
        if (index < 0) {
            strcpy(entry->d_name, index == -2 ? "." : "..");
            if (fstatat(directory, entry->d_name, &info, 0) != 0) {
                continue;
            }
        } else {
            int fd = files[index].fd;
            if (shim_fstat(fd, &info) != 0) {
                continue;
            }
            snprintf(entry->d_name, FD_ENTRY_SIZE - offsetof(struct dirent, d_name), "%d", fd);
        }
        used += FD_ENTRY_SIZE;
        entry->d_type = IFTODT(info.st_mode);
        entry->d_ino = info.st_ino ?: path_inode(entry->d_name);
        entry->d_seekoff = used;
        entry->d_namlen = (uint16_t)strlen(entry->d_name);
        entry->d_reclen = FD_ENTRY_SIZE;
    }
    free(files);
    *length = used;
    errno = saved;
    return buffer;
}

static void directory_mount_entry(int fd, struct dirent *entry) {
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
        return;
    }
    DARWIN_NODE(parent);
    parent.mounts = darwin_mounts_acquire(&darwin_runtime);
    darwin_mounts *mounts = parent.mounts;
    for (size_t i = 0; i < mounts->count; ++i) {
        const darwin_mount *mount = mounts->entries[i];
        if (mount->guest_length <= entry->d_namlen) {
            continue;
        }
        size_t length = mount->guest_length - entry->d_namlen - 1;
        if (mount->guest[length] != '/' || strcmp(mount->guest + length + 1, entry->d_name) != 0) {
            continue;
        }
        if (parent.mount == nullptr && !darwin_fd_resolve(fd, &parent, true)) {
            break;
        }
        if ((length == 0 && strcmp(parent.guest, "/") == 0) ||
            (length == strlen(parent.guest) && strncmp(parent.guest, mount->guest, length) == 0)) {
            DARWIN_NODE(root);
            if (darwin_namespace_resolve(&darwin_runtime, mount->guest, false, &root) && root.exists) {
                entry->d_type = IFTODT(root.host.st_mode);
                entry->d_ino = root.host.st_ino;
            }
            break;
        }
    }
}

struct dirent *shim_readdir(DIR *dir) {
#ifndef DARWIN_WORKER
    vfd_dir *vd = vfd_dir_find(dir);
    if (vd) {
        return vfd_dir_readdir(vd);
    }
#endif
    if (!dir->__dd_loc && process_fd_directory(dirfd(dir))) {
        size_t length;
        char *buffer = descriptor_entries(dirfd(dir), &length);
        if (!buffer) {
            return nullptr;
        }
        free(dir->__dd_buf);
        dir->__dd_buf = buffer;
        dir->__dd_len = (int)length;
        dir->__dd_size = length;
        dir->__dd_flags |= __DTF_SKIPREAD | __DTF_ATEND;
    }
    struct dirent *entry = readdir(dir);
    if (entry) {
        directory_mount_entry(dirfd(dir), entry);
    }
    return entry;
}
DARWIN_SHIM(readdir)

int shim_readdir_r(DIR *dir, struct dirent *entry, struct dirent **result) {
    int saved = errno;
    errno = 0;
    struct dirent *item = shim_readdir(dir);
    int error = item == nullptr ? errno : 0;
    *result = item != nullptr ? memcpy(entry, item, item->d_reclen) : nullptr;
    errno = saved;
    return error;
}
DARWIN_SHIM(readdir_r)

ssize_t shim___getdirentries64(int fd, char *buffer, size_t size, off_t *base) {
    if (!darwin_fd_visible(fd)) {
        return -1;
    }
    if (process_fd_directory(fd)) {
        off_t start = lseek(fd, 0, SEEK_CUR);
        if (start < 0) {
            return -1;
        }
        size_t length;
        char *entries = descriptor_entries(fd, &length);
        if (!entries) {
            return -1;
        }
        size_t remaining = (size_t)start < length ? length - (size_t)start : 0;
        size_t bytes = size < remaining ? size - size % FD_ENTRY_SIZE : remaining;
        if (bytes) {
            memcpy(buffer, entries + start, bytes);
        }
        free(entries);
        if (remaining && !bytes) {
            errno = EINVAL;
            return -1;
        }
        if (base) {
            *base = start;
        }
        return lseek(fd, (off_t)bytes, SEEK_CUR) < 0 ? -1 : (ssize_t)bytes;
    }
    ssize_t length = darwin_vfd_is_virtual(fd) ? darwin_vfd_getdirentries(fd, buffer, size, base)
                                               : __getdirentries64(fd, buffer, size, base);
    for (ssize_t offset = 0; offset < length;) {
        struct dirent *entry = (struct dirent *)(buffer + offset);
        directory_mount_entry(fd, entry);
        offset += entry->d_reclen;
    }
    return length;
}
DARWIN_SHIM(__getdirentries64)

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
        grown.files = calloc(grown.capacity, sizeof(*grown.files));
        if (grown.files == nullptr) {
            return true;
        }
        for (size_t i = 0; i < set->capacity; ++i) {
            if (set->files[i] != 0) {
                linked_files_add(&grown, set->files[i]);
            }
        }
        free(set->files);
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
            shim_close(fd);
            errno = ENOTSUP;
            return -1;
        }
        int saved = errno;
        directory_statistics statistics = {};
        linked_files linked = {};
        directory_measure(fd, &statistics, &linked);
        free(linked.files);
        memcpy(stats, &statistics, MIN(size, sizeof(statistics)));
        errno = saved;
        return 0;
    } else {
        int (*measure)(int, const char *, int, void *, size_t) = dlsym(RTLD_DEFAULT, "dirstatat_np");
        if (measure != nullptr) {
            result = measure(fd, ".", flags, stats, size);
        } else {
            errno = ENOSYS;
        }
    }
    darwin_close_keep_errno(fd);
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
    int duplicate = shim_fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (duplicate < 0) {
        return -1;
    }
    DIR *dir = darwin_fdopendir(duplicate);
    if (dir == nullptr) {
        darwin_close_keep_errno(duplicate);
        return -1;
    }
    size_t count = 0;
    size_t capacity = 32;
    struct dirent **entries = malloc(capacity * sizeof(*entries));
    if (entries == nullptr) {
        goto fail;
    }
    struct dirent *entry;
    while ((entry = shim_readdir(dir)) != nullptr) {
        if ((filter.select != nullptr && filter.select(entry) == 0) ||
            (filter.select_block != nullptr && filter.select_block(entry) == 0)) {
            continue;
        }
        if (count == capacity) {
            struct dirent **grown = realloc(entries, capacity * 2 * sizeof(*entries));
            if (grown == nullptr) {
                goto fail;
            }
            entries = grown;
            capacity *= 2;
        }
        struct dirent *copy = malloc(entry->d_reclen);
        if (copy == nullptr) {
            goto fail;
        }
        memcpy(copy, entry, entry->d_reclen);
        entries[count++] = copy;
    }
    darwin_closedir(dir);
    if (filter.compare != nullptr) {
        qsort(entries, count, sizeof(*entries), (int (*)(const void *, const void *))filter.compare);
    } else if (filter.compare_block != nullptr) {
        qsort_b(entries, count, sizeof(*entries), (int (^)(const void *, const void *))filter.compare_block);
    }
    *out = entries;
    return (int)count;

fail:;
    int saved = errno;
    while (count > 0) {
        free(entries[--count]);
    }
    free(entries);
    darwin_closedir(dir);
    errno = saved;
    return -1;
}

static int scan_at(int dirfd, const char *path, struct dirent ***out, scan_filter filter) {
    int fd = darwin_open_at(dirfd, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    int result = scan_fd(fd, out, filter);
    darwin_close_keep_errno(fd);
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
