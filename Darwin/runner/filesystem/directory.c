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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <unistd.h>

extern int __pthread_chdir(const char *);
extern int __pthread_fchdir(int);
extern ssize_t __getdirentries64(int, char *, size_t, off_t *);

// MARK: - Working directory

void darwin_leave_host_directory(bool thread) {
    char directory[PATH_MAX];
    strlcpy(directory, darwin_runtime.run_path, sizeof(directory));
    if (strlcat(directory, "/cwd", sizeof(directory)) < sizeof(directory)) {
        thread ? __pthread_chdir(directory) : chdir(directory);
    }
}
DARWIN_ENTRY(darwin_leave_host_directory)

int darwin_directory_enter(int fd, bool thread) {
    darwin_vfd_file file;
    if (darwin_vfd_get_file(fd, &file)) {
        int result = darwin_vfd_set_cwd(&file, thread);
        if (result == 0) {
            darwin_leave_host_directory(thread);
        }
        return result;
    }
    int result = thread ? __pthread_fchdir(fd) : fchdir(fd);
    if (result == 0) {
        darwin_vfd_clear_cwd(thread);
    }
    return result;
}

int darwin_directory_hand_over(int fd) {
    if (fd != AT_FDCWD) {
        if (darwin_directory_enter(fd, false) != 0) {
            return -1;
        }
        darwin_vfd_clear_cwd(true);
    } else if (darwin_vfd_get_cwd(&(darwin_vfd_file){})) {
        if (darwin_vfd_hand_over_cwd()) {
            darwin_leave_host_directory(false);
        }
    } else if (chdir(".") != 0) {
        // The thread that goes on with the program is still there.
        return 0;
    }
    __pthread_fchdir(-1);
    return 0;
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
    int result = darwin_vfd_set_cwd(&file, thread);
    int saved = errno;
    fs_client_close(file.client, file.ofd_id);
    errno = saved;
    if (result == 0) {
        darwin_leave_host_directory(thread);
    }
    return result;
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
        return local;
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
    return darwin_fd_resolve(fd, &node, true) && node.mount->options.fd_directory == DARWIN_FD_DIR_PROCESS;
}
DARWIN_ENTRY(darwin_process_fd_directory)

enum : size_t { FD_ENTRY_SIZE = (offsetof(struct dirent, d_name) + sizeof("2147483647") + 7) & ~7 };

char *darwin_descriptor_entries(int directory, size_t *length) {
    int saved = errno;
    darwin_fd_info *files;
    int count = darwin_fd_list(&files);
    if (count < 0) {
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
    runtime_free(files);
    *length = used;
    errno = saved;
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
DARWIN_ENTRY(darwin_directory_mount_entry)

// The last bytes of a buffer that is large enough tell about the end (xnu-12377.1.9, bsd/sys/dirent_private.h).
enum : size_t {
    END_FLAGS_BUFFER = 1024,
    END_FLAGS_SIZE = sizeof(uint32_t),
    // XNU reads no more at once either.
    ENTRIES_MAX = 128 << 20,
};

static ssize_t read_entries(int fd, char *out, char *buffer, size_t size, off_t *base) {
    bool virtual = darwin_vfd_is_virtual(fd);
    off_t start;
    ssize_t length =
        virtual ? darwin_vfd_getdirentries(fd, buffer, size, &start) : __getdirentries64(fd, buffer, size, &start);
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
        return lseek(fd, (off_t)bytes, SEEK_CUR) < 0 ? -1 : (ssize_t)bytes;
    }
    size = MIN(size, ENTRIES_MAX);
    char *entries = runtime_malloc(size);
    if (!entries) {
        errno = ENOMEM;
        return -1;
    }
    ssize_t length = read_entries(fd, buffer, entries, size, base);
    int saved = errno;
    runtime_free(entries);
    errno = saved;
    return length;
}
DARWIN_CALL(__getdirentries64)
