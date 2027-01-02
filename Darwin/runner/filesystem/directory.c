#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/root.h"
#include "runner/filesystem/vfd.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/copy.h"
#include "shared/files.h"
#include "shared/fs_client.h"
#include "shared/lock.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <unistd.h>

extern int __pthread_chdir(const char *);
extern int __pthread_fchdir(int);
extern ssize_t __getdirentries64(int, char *, size_t, off_t *);

typedef struct {
    unsigned refs;
    os_unfair_lock lock;
    char *data;
    struct dirent **entries;
    size_t count;
    size_t container_count;
    char path[];
} resource_directory;

static os_unfair_lock resources_lock = OS_UNFAIR_LOCK_INIT;
static _Atomic(resource_directory *) resources[DARWIN_MAX_FILES];

bool darwin_resource_directory(int fd) {
    return (unsigned)fd < DARWIN_MAX_FILES && resources[fd] != nullptr;
}
DARWIN_ENTRY(darwin_resource_directory)

int darwin_resource_opened(int fd, const char *path, int flags) {
    struct stat info;
    if (!(flags & O_DIRECTORY) && (HOST_CALL(shim_fstat(fd, &info)) != 0 || !S_ISDIR(info.st_mode))) {
        return fd;
    }
    int lookup = flags & (O_NOFOLLOW | O_SYMLINK) ? AT_SYMLINK_NOFOLLOW : 0;
    if (flags & O_NOFOLLOW_ANY) {
        lookup = AT_SYMLINK_NOFOLLOW_ANY;
    }
    if (HOST_CALL(fstatat(AT_FDCWD, path, &info, lookup)) != 0 || !S_ISDIR(info.st_mode)) {
        return fd;
    }
    size_t size = strlen(path) + 1;
    resource_directory *directory;
    HOST_CALL((directory = runtime_calloc(1, sizeof(*directory) + size)) ? 0 : -1);
    if (!directory) {
        darwin_fd_discard(fd);
        return shim_fail(ENOMEM);
    }
    memcpy(directory->path, path, size);
    directory->refs = 1;
    resources[fd] = directory;
    return fd;
}
DARWIN_ENTRY(darwin_resource_opened)

static resource_directory *acquire_resource(int fd) {
    if (!darwin_resource_directory(fd)) {
        return nullptr;
    }
    os_unfair_lock_lock(&resources_lock);
    resource_directory *directory = resources[fd];
    if (directory) {
        ++directory->refs;
    }
    os_unfair_lock_unlock(&resources_lock);
    return directory;
}

static void release_resource(resource_directory *directory) {
    os_unfair_lock_lock(&resources_lock);
    bool last = --directory->refs == 0;
    os_unfair_lock_unlock(&resources_lock);
    if (last) {
        HOST_CALL((runtime_free(directory->entries), 0));
        HOST_CALL((runtime_free(directory->data), 0));
        HOST_CALL((runtime_free(directory), 0));
    }
}

void darwin_resource_copy(int source, int target) {
    resource_directory *directory = acquire_resource(source);
    if (directory) {
        resources[target] = directory;
    }
}

void darwin_resource_forget(int fd) {
    if (darwin_resource_directory(fd)) {
        resource_directory *directory = atomic_exchange(&resources[fd], nullptr);
        if (directory) {
            release_resource(directory);
        }
    }
}

void darwin_resource_restore(int fd, int (^install)(void)) {
    resource_directory *directory = darwin_resource_directory(fd) ? atomic_exchange(&resources[fd], nullptr) : nullptr;
    int result = install();
    if (directory) {
        if (result < 0) {
            release_resource(directory);
        } else {
            resources[fd] = directory;
        }
    }
}

void darwin_resource_fork_child(void) {
    for (int fd = 0; fd < DARWIN_MAX_FILES; ++fd) {
        if (!resources[fd]) {
            continue;
        }
#ifdef DARWIN_WORKER
        if (!darwin_fd_claimed(fd)) {
#else
        if (HOST_CALL(fcntl(fd, F_GETFD)) < 0) {
#endif
            darwin_resource_forget(fd);
        }
    }
}
DARWIN_ENTRY(darwin_resource_fork_child)

bool darwin_resource_path(int dirfd, char path[DARWIN_PATH_MAX]) {
    if (dirfd == AT_FDCWD) {
        return darwin_vfd_resource_cwd(path);
    }
    if (!darwin_resource_directory(dirfd)) {
        return false;
    }
    os_unfair_lock_lock(&resources_lock);
    const resource_directory *directory = resources[dirfd];
    if (directory) {
        strlcpy(path, directory->path, DARWIN_PATH_MAX);
    }
    os_unfair_lock_unlock(&resources_lock);
    return directory != nullptr;
}
DARWIN_ENTRY(darwin_resource_path)

// MARK: - Working directory

void darwin_leave_host_directory(bool thread) {
    char directory[PATH_MAX];
    strlcpy(directory, darwin_runtime.run_path, sizeof(directory));
    if (strlcat(directory, "/cwd", sizeof(directory)) < sizeof(directory)) {
        HOST_CALL(thread ? __pthread_chdir(directory) : chdir(directory));
    }
}
DARWIN_ENTRY(darwin_leave_host_directory)

static int darwin_directory_enter(int fd, bool thread) {
    darwin_vfd_file file;
    if (darwin_vfd_get_file(fd, &file)) {
        int result = darwin_vfd_set_cwd(&file, thread, fd);
        if (result == 0) {
            darwin_leave_host_directory(thread);
        }
        return shim_result(result);
    }
    int result = thread ? __pthread_fchdir(fd) : fchdir(fd);
    if (result == 0) {
        if (darwin_resource_directory(fd)) {
            return shim_result(darwin_vfd_set_cwd(&(darwin_vfd_file){}, thread, fd));
        }
        darwin_vfd_clear_cwd(thread);
    }
    return result;
}

void darwin_directory_hand_over(void) {
    if (darwin_vfd_get_cwd(&(darwin_vfd_file){})) {
        if (darwin_vfd_hand_over_cwd()) {
            darwin_leave_host_directory(false);
        }
    } else if (HOST_CALL(chdir(".")) != 0) {
        // The thread that goes on with the program is still there.
        return;
    } else {
        darwin_vfd_hand_over_cwd();
    }
    HOST_CALL(__pthread_fchdir(-1));
}

bool darwin_directory_permitted(int fd) {
    struct stat info;
    if (shim_fstat(fd, &info) != 0) {
        return false;
    }
    if (!S_ISDIR(info.st_mode)) {
        errno = ENOTDIR;
        return false;
    }
    darwin_attr attr = darwin_attr_from(&info);
    if (!darwin_cred_permits(darwin_cred_current(), &attr, X_OK, true)) {
        errno = EACCES;
        return false;
    }
    return true;
}

static int change_directory(int fd, bool thread) {
    return darwin_directory_permitted(fd) ? darwin_directory_enter(fd, thread) : -1;
}

static int enter_image(const darwin_node *node, bool thread) {
    darwin_vfd_file file = {
        .client = node->mount->options.image,
        .ino = node->ino,
        .device = node->mount->device,
    };
    int error = fs_client_open(file.client, file.ino, O_SEARCH, &file.ofd_id, nullptr);
    if (error) {
        return shim_fail(-error);
    }
    int result = darwin_vfd_set_cwd(&file, thread, -1);
    fs_client_close(file.client, file.ofd_id);
    if (result == 0) {
        darwin_leave_host_directory(thread);
    }
    return shim_result(result);
}

static int enter_host(const darwin_node *node, bool thread) {
    char host[PATH_MAX];
    darwin_at at = darwin_node_location(node);
    // A working directory that was removed has no path.
    const char *path = at.fd == AT_FDCWD ? at.name : host;
    if (path == host && darwin_node_host_path(node, host) != 0) {
        return -1;
    }
    int result = thread ? __pthread_chdir(path) : chdir(path);
    if (result == 0) {
        darwin_vfd_clear_cwd(thread);
    }
    return result;
}

static int change_path(const char *path, bool thread) {
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at(AT_FDCWD, path, true, &node)) {
        return -1;
    }
    if (!node.exists) {
        return shim_fail(ENOENT);
    }
    if (!S_ISDIR(node.host.st_mode)) {
        return shim_fail(ENOTDIR);
    }
    if (node.mount->options.fd_directory == DARWIN_FD_DIR_PROCESS && strcmp(node.rel, node.mount->leaf) != 0) {
        return change_directory(atoi(node.rel), thread);
    }
    if (darwin_node_access(&node, X_OK, true) != 0) {
        return -1;
    }
    return node.mount->ops->host_files ? enter_host(&node, thread) : enter_image(&node, thread);
}

int shim_chdir(const char *path) {
    return change_path(path, false);
}
DARWIN_CALL(chdir)

int shim_fchdir(int fd) {
    return change_directory(fd, false);
}
DARWIN_CALL(fchdir)

int shim_pthread_chdir_np(const char *path) {
    return change_path(path, true);
}
DARWIN_CALL(pthread_chdir_np)
DARWIN_CALL_AS(__pthread_chdir, shim_pthread_chdir_np)

int shim_pthread_fchdir_np(int fd) {
    if (fd == -1) {
        darwin_vfd_clear_cwd(true);
        return __pthread_fchdir(-1);
    }
    return change_directory(fd, true);
}
DARWIN_CALL(pthread_fchdir_np)
DARWIN_CALL_AS(__pthread_fchdir, shim_pthread_fchdir_np)

int darwin_getcwd(char guest[DARWIN_PATH_MAX]) {
    int local = darwin_vfd_getcwd(guest, DARWIN_PATH_MAX);
    if (local <= 0) {
        return shim_result(local);
    }
    char host[PATH_MAX];
    if (darwin_host_directory(host) != 0) {
        return -1;
    }
    if (!darwin_host_path_to_guest(host, guest)) {
        errno = ENOENT;
        return -1;
    }
    return 0;
}
DARWIN_ENTRY(darwin_getcwd)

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
DARWIN_CALL(chroot)

// MARK: - Reading

bool darwin_process_fd_directory(int fd) {
    if (darwin_vfd_is_virtual(fd)) {
        return false;
    }
    DARWIN_NODE(node);
    return HOST_CALL((int)darwin_fd_resolve(fd, &node, true)) &&
           node.mount->options.fd_directory == DARWIN_FD_DIR_PROCESS;
}
DARWIN_ENTRY(darwin_process_fd_directory)

enum : size_t { FD_ENTRY_SIZE = (offsetof(struct dirent, d_name) + sizeof("2147483647") + 7) & ~7 };

char *darwin_descriptor_entries(int directory, size_t *length) {
    darwin_fd_info *files;
    int count = darwin_fd_list(&files);
    if (count < 0) {
        errno = -count;
        return nullptr;
    }
    char *buffer = runtime_calloc((size_t)count + 2, FD_ENTRY_SIZE);
    if (!buffer) {
        runtime_free(files);
        return nullptr;
    }
    size_t used = 0;
    for (int index = -2; index < count; ++index) {
        struct dirent *entry = (struct dirent *)(buffer + used);
        struct stat info;
        if (index < 0) {
            strcpy(entry->d_name, index == -2 ? "." : "..");
            if (HOST_CALL(fstatat(directory, entry->d_name, &info, 0)) != 0) {
                continue;
            }
        } else {
            int fd = files[index].fd;
            if (HOST_CALL(shim_fstat(fd, &info)) != 0) {
                continue;
            }
            HOST_CALL(snprintf(entry->d_name, FD_ENTRY_SIZE - offsetof(struct dirent, d_name), "%d", fd));
        }
        used += FD_ENTRY_SIZE;
        entry->d_type = IFTODT(info.st_mode);
        entry->d_ino = info.st_ino ?: path_inode(entry->d_name);
        entry->d_seekoff = used;
        entry->d_namlen = (uint16_t)strlen(entry->d_name);
        entry->d_reclen = FD_ENTRY_SIZE;
    }
    runtime_free(files);
    *length = used;
    return buffer;
}
DARWIN_ENTRY(darwin_descriptor_entries)

void darwin_directory_mount_entry(int fd, struct dirent *entry) {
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
        if (parent.mount == nullptr && !HOST_CALL((int)darwin_fd_resolve(fd, &parent, true))) {
            break;
        }
        if ((length == 0 && strcmp(parent.guest, "/") == 0) ||
            (length == strlen(parent.guest) && strncmp(parent.guest, mount->guest, length) == 0)) {
            DARWIN_NODE(root);
            if (HOST_CALL((int)darwin_namespace_resolve(&darwin_runtime, mount->guest, false, &root)) && root.exists) {
                entry->d_type = IFTODT(root.host.st_mode);
                entry->d_ino = root.host.st_ino;
            }
            break;
        }
    }
}
DARWIN_ENTRY(darwin_directory_mount_entry)

typedef struct {
    char *data;
    size_t capacity;
    size_t size;
    size_t count;
} directory_buffer;

static int collect_entries(int fd, bool image, directory_buffer *buffer) {
    enum : size_t { BLOCK = 32 << 10 };

    for (;;) {
        if (buffer->capacity < buffer->size + BLOCK) {
            buffer->capacity = MAX(buffer->capacity * 2, buffer->size + BLOCK);
            buffer->data = runtime_reallocf(buffer->data, buffer->capacity);
            if (!buffer->data) {
                return -ENOMEM;
            }
        }
        off_t base;
        char *block = buffer->data + buffer->size;
        ssize_t length = image ? darwin_vfd_getdirentries(fd, block, BLOCK, &base)
                               : HOST_CALL(__getdirentries64(fd, block, BLOCK, &base));
        if (length <= 0) {
            return (int)length;
        }
        for (ssize_t offset = 0; offset < length;) {
            const struct dirent *entry = (const struct dirent *)(block + offset);
            buffer->count += entry->d_ino != 0;
            offset += entry->d_reclen;
        }
        buffer->size += (size_t)length;
    }
}

static int resource_entries(resource_directory *directory, int fd) {
    int host = darwin_fd_private(HOST_CALL(open(directory->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC)));
    if (host < 0) {
        return host;
    }
    darwin_vfd_file file;
    bool image = darwin_vfd_get_file(fd, &file);
    bool insensitive =
        image ? fs_client_case_insensitive(file.client) : HOST_CALL(fpathconf(fd, _PC_CASE_SENSITIVE)) == 0;
    directory_buffer buffer = {};
    int error = collect_entries(fd, image, &buffer);
    size_t boundary = buffer.size, slots = buffer.count * 2 + 1;
    if (!error) {
        error = collect_entries(host, false, &buffer);
    }
    HOST_CALL(close(host));
    if (error) {
        runtime_free(buffer.data);
        return error;
    }
    struct dirent **names = runtime_calloc(slots, sizeof(*names));
    struct dirent **entries = runtime_calloc(buffer.count, sizeof(*entries));
    if (!names || !entries) {
        runtime_free(buffer.data);
        runtime_free(names);
        runtime_free(entries);
        return -ENOMEM;
    }
    char *data;
    HOST_CALL((data = runtime_realloc(buffer.data, buffer.size)) ? 0 : -1);
    data = data ?: buffer.data;
    size_t count = 0, container_count = 0;
    for (size_t offset = 0; offset < buffer.size;) {
        bool container = offset < boundary;
        struct dirent *entry = (struct dirent *)(data + offset);
        offset += entry->d_reclen;
        if (!entry->d_ino) {
            continue;
        }
        size_t slot = apfs_name_hash(entry->d_name, entry->d_namlen, insensitive) % slots;
        while (names[slot] && apfs_name_cmp(entry->d_name, entry->d_namlen, names[slot]->d_name, names[slot]->d_namlen,
                                            insensitive) != 0) {
            slot = (slot + 1) % slots;
        }
        if (container) {
            names[slot] = entry;
            ++container_count;
        } else if (names[slot]) {
            continue;
        }
        entries[count++] = entry;
        entry->d_seekoff = count;
    }
    runtime_free(names);
    runtime_free(directory->entries);
    runtime_free(directory->data);
    directory->entries = entries;
    directory->data = data;
    directory->count = count;
    directory->container_count = container_count;
    return 0;
}

int darwin_resource_enumerate(int fd, off_t *base, int (^emit)(const struct dirent *entry, const char *host)) {
    resource_directory *directory = acquire_resource(fd);
    if (!directory) {
        return -EBADF;
    }
    os_unfair_lock_lock(&directory->lock);
    off_t position = HOST_CALL(darwin_fd_seek(fd, 0, SEEK_CUR));
    int error = position < 0 ? (int)position : 0;
    if (!error && (!directory->entries || position == 0)) {
        if (position != 0) {
            error = (int)HOST_CALL(darwin_fd_seek(fd, 0, SEEK_SET));
        }
        if (!error) {
            error = resource_entries(directory, fd);
        }
    }
    if (base) {
        *base = position;
    }
    while (!error && (size_t)position < directory->count) {
        const char *host = (size_t)position < directory->container_count ? nullptr : directory->path;
        error = emit(directory->entries[position], host);
        if (!error) {
            ++position;
        }
    }
    if (position >= 0) {
        off_t result = HOST_CALL(darwin_fd_seek(fd, position, SEEK_SET));
        if (result < 0 && !error) {
            error = (int)result;
        }
    }
    os_unfair_lock_unlock(&directory->lock);
    release_resource(directory);
    return error;
}

// The last bytes of a buffer that is large enough tell about the end (xnu-12377.1.9, bsd/sys/dirent_private.h).
enum : size_t {
    END_FLAGS_BUFFER = 1024,
    END_FLAGS_SIZE = sizeof(uint32_t),
    // XNU reads no more at once either.
    ENTRIES_MAX = 128 << 20,
};

static ssize_t read_entries(int fd, char *out, char *buffer, size_t size, off_t *base) {
    if (darwin_resource_directory(fd)) {
        size_t capacity = size >= END_FLAGS_BUFFER ? size - END_FLAGS_SIZE : size;
        __block size_t used = 0;
        off_t start;
        int error = darwin_resource_enumerate(fd, &start, ^int(const struct dirent *entry, const char *host) {
            if (entry->d_reclen > capacity - used) {
                return -EINVAL;
            }
            struct dirent *copy = memcpy(buffer + used, entry, entry->d_reclen);
            if (!host) {
                darwin_directory_mount_entry(fd, copy);
            }
            used += entry->d_reclen;
            return 0;
        });
        if (error && !used) {
            return shim_result(error);
        }
        if (!copyout(buffer, out, used) || (base && !copyout(&start, base, sizeof(start)))) {
            return -1;
        }
        if (size >= END_FLAGS_BUFFER && !copyout(&(uint32_t){}, out + capacity, END_FLAGS_SIZE)) {
            return -1;
        }
        return (ssize_t)used;
    }
    bool virtual = darwin_vfd_is_virtual(fd);
    off_t start;
    ssize_t length = virtual ? shim_result(darwin_vfd_getdirentries(fd, buffer, size, &start))
                             : __getdirentries64(fd, buffer, size, &start);
    for (ssize_t offset = 0; offset < length;) {
        struct dirent *entry = (struct dirent *)(buffer + offset);
        darwin_directory_mount_entry(fd, entry);
        offset += entry->d_reclen;
    }
    if (length < 0 || !copyout(buffer, out, (size_t)length) || (base && !copyout(&start, base, sizeof(start)))) {
        return -1;
    }
    size_t end = size - END_FLAGS_SIZE;
    return virtual || size < END_FLAGS_BUFFER || copyout(buffer + end, out + end, END_FLAGS_SIZE) ? length : -1;
}

ssize_t shim___getdirentries64(int fd, char *buffer, size_t size, off_t *base) {
    if (!darwin_fd_visible(fd)) {
        return -1;
    }
    if (darwin_process_fd_directory(fd)) {
        off_t start = lseek(fd, 0, SEEK_CUR);
        if (start < 0) {
            return -1;
        }
        size_t length;
        char *entries = darwin_descriptor_entries(fd, &length);
        if (!entries) {
            return -1;
        }
        size_t remaining = (size_t)start < length ? length - (size_t)start : 0;
        size_t bytes = size < remaining ? size - size % FD_ENTRY_SIZE : remaining;
        bool copied = copyout(entries + start, buffer, bytes);
        runtime_free(entries);
        if (!copied) {
            return -1;
        }
        if (remaining && !bytes) {
            errno = EINVAL;
            return -1;
        }
        if (base && !copyout(&start, base, sizeof(start))) {
            return -1;
        }
        if (lseek(fd, (off_t)bytes, SEEK_CUR) < 0) {
            return -1;
        }
        return (ssize_t)bytes;
    }
    size = MIN(size, ENTRIES_MAX);
    char *entries = runtime_malloc(size);
    if (!entries) {
        errno = ENOMEM;
        return -1;
    }
    ssize_t length = read_entries(fd, buffer, entries, size, base);
    runtime_free(entries);
    return length;
}
DARWIN_CALL(__getdirentries64)
