#include "runner/filesystem/filesystem.h"

#include "runner/runtime.h"
#include "runner/services/control.h"
#include "runner/shim.h"
#include "shared/descriptors.h"
#include "shared/ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/fsgetpath.h>
#include <sys/statvfs.h>
#include <unistd.h>

static int mount_request(ipc_packet *request, pid_t *busy) {
    uint64_t reply = darwin_control_request(request);
    ipc_dispose(request);
    if (busy != nullptr) {
        *busy = (pid_t)(reply >> 32);
    }
    if ((int)reply != 0) {
        errno = (int)reply;
        return -1;
    }
    return 0;
}

static int mount_directory(const char *source, const char *path, uid_t owner, dev_t device) {
    ipc_packet request = {.header = {.kind = IPC_MOUNT, .id = (uint32_t)device | (uint64_t)owner << 32}};
    ipc_add_string(&request, source);
    ipc_add_string(&request, path);
    return mount_request(&request, nullptr);
}
DARWIN_SHIM_AS(swipterm_mount, mount_directory)

static int unmount_volume(const char *path, int flags, pid_t *busy) {
    dev_t device = darwin_mount_device(path, flags);
    if (device == -1) {
        return -1;
    }
    uint64_t id = (uint32_t)device | (uint64_t)(flags & MNT_FORCE) << 32;
    return mount_request(&(ipc_packet){.header = {.kind = IPC_UNMOUNT, .id = id}}, busy);
}
DARWIN_SHIM_AS(swipterm_unmount, unmount_volume)

static int shim_unmount(const char *path, int flags) {
    return unmount_volume(path, flags, nullptr);
}
DARWIN_SHIM(unmount)

static void statfs_place(const darwin_mount *mount, struct statfs *info) {
    mount = mount->volume;
    strlcpy(info->f_mntonname, guest_display(mount->guest), sizeof(info->f_mntonname));
    snprintf(info->f_mntfromname, sizeof(info->f_mntfromname), "/dev/disk%u", (unsigned)mount->device);
    info->f_fsid = (fsid_t){.val = {(int32_t)mount->device, 0}};
    info->f_flags &= ~(uint32_t)(MNT_ROOTFS | MNT_RDONLY | MNT_NOSUID);
    info->f_flags |= mount->options.flags & (MNT_RDONLY | MNT_NOSUID);
    if (mount->guest[0] == '\0') {
        info->f_flags |= MNT_ROOTFS;
    }
}

static int statfs_mount(const darwin_mount *mount, struct statfs *info) {
    if ((mount->fd >= 0 ? fstatfs(mount->fd, info) : statfs(mount->host, info)) != 0) {
        return -1;
    }
    statfs_place(mount, info);
    return 0;
}

int darwin_node_statfs(const darwin_node *node, struct statfs *info) {
    if (!node->exists) {
        errno = ENOENT;
        return -1;
    }
    return statfs_mount(node->mount, info);
}

int shim_statfs(const char *path, struct statfs *info) {
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at(AT_FDCWD, path, true, &node)) {
        return -1;
    }
    return darwin_node_statfs(&node, info);
}
DARWIN_SHIM(statfs)
DARWIN_SHIM_AS(statfs64, shim_statfs)

int darwin_fd_statfs(int fd, struct statfs *info) {
    if (!darwin_fd_visible(fd) || fstatfs(fd, info) != 0) {
        return -1;
    }
    DARWIN_NODE(node);
    if (darwin_fd_resolve(fd, &node)) {
        statfs_place(node.mount, info);
    }
    return 0;
}
DARWIN_SHIM_AS(fstatfs, darwin_fd_statfs)
DARWIN_SHIM_AS(fstatfs64, darwin_fd_statfs)

static int mount_compare(const void *left, const void *right) {
    return strcmp((*(darwin_mount *const *)left)->guest, (*(darwin_mount *const *)right)->guest);
}

static int mounts_list(struct statfs *out, size_t capacity) {
    darwin_mounts *mounts = darwin_mounts_acquire(&darwin_runtime);
    size_t count = mounts->count;
    darwin_mount **sorted = malloc(count * sizeof(*sorted));
    memcpy(sorted, mounts->entries, count * sizeof(*sorted));
    qsort(sorted, count, sizeof(*sorted), mount_compare);
    size_t total = 0;
    struct statfs info;
    for (size_t index = 0; index < count; ++index) {
        if (!sorted[index]->directory || sorted[index]->volume != sorted[index] ||
            statfs_mount(sorted[index], &info) != 0) {
            continue;
        }
        if (total < capacity) {
            out[total] = info;
        }
        total++;
    }
    free(sorted);
    darwin_mounts_release(mounts);
    return (int)total;
}

int shim_getfsstat(struct statfs *buffer, int size, int mode) {
    (void)mode;
    size_t capacity = buffer == nullptr || size < 0 ? 0 : (size_t)size / sizeof(struct statfs);
    int total = mounts_list(buffer, capacity);
    return buffer == nullptr ? total : (int)((size_t)total < capacity ? (size_t)total : capacity);
}
DARWIN_SHIM(getfsstat)
DARWIN_SHIM_AS(getfsstat64, shim_getfsstat)

int shim_getmntinfo_r_np(struct statfs **result, int mode) {
    (void)mode;
    int total = mounts_list(nullptr, 0);
    struct statfs *list = malloc((size_t)total * sizeof(*list));
    if (list == nullptr) {
        return 0;
    }
    int capacity = total;
    total = mounts_list(list, (size_t)capacity);
    total = total < capacity ? total : capacity;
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
    free(mount_info);
    mount_info = list;
    *result = list;
    return total;
}
DARWIN_SHIM(getmntinfo)
DARWIN_SHIM_AS(getmntinfo64, shim_getmntinfo)

static void statvfs_from(const struct statfs *source, struct statvfs *info) {
    uint64_t blocks = source->f_blocks;
    uint64_t free_blocks = source->f_bfree;
    uint64_t available = source->f_bavail;
    unsigned long fragment = source->f_bsize;
    while (blocks > UINT_MAX) {
        blocks >>= 1;
        free_blocks >>= 1;
        available >>= 1;
        fragment <<= 1;
    }
    *info = (struct statvfs){
        .f_bsize = source->f_iosize,
        .f_frsize = fragment,
        .f_blocks = (fsblkcnt_t)blocks,
        .f_bfree = (fsblkcnt_t)free_blocks,
        .f_bavail = (fsblkcnt_t)available,
        .f_files = (fsfilcnt_t)(source->f_files > UINT_MAX ? UINT_MAX : source->f_files),
        .f_ffree = (fsfilcnt_t)(source->f_ffree > UINT_MAX ? UINT_MAX : source->f_ffree),
        .f_favail = (fsfilcnt_t)(source->f_ffree > UINT_MAX ? UINT_MAX : source->f_ffree),
        .f_fsid = (unsigned long)source->f_fsid.val[0],
        .f_flag = ((source->f_flags & MNT_RDONLY) != 0 ? ST_RDONLY : 0) |
                  ((source->f_flags & MNT_NOSUID) != 0 ? ST_NOSUID : 0),
        .f_namemax = NAME_MAX,
    };
}

int shim_statvfs(const char *path, struct statvfs *info) {
    DARWIN_NODE(node);
    struct statfs source;
    if (!darwin_node_resolve_at(AT_FDCWD, path, true, &node) || darwin_node_statfs(&node, &source) != 0) {
        return -1;
    }
    statvfs_from(&source, info);
    return 0;
}
DARWIN_SHIM(statvfs)

int shim_fstatvfs(int fd, struct statvfs *info) {
    struct statfs source;
    int result = darwin_fd_statfs(fd, &source);
    if (result == 0) {
        statvfs_from(&source, info);
    }
    return result;
}
DARWIN_SHIM(fstatvfs)

ssize_t shim_fsgetpath(char *buffer, size_t size, fsid_t *fsid, uint64_t object) {
    darwin_mounts *mounts = darwin_mounts_acquire(&darwin_runtime);
    char host[PATH_MAX];
    char guest[DARWIN_PATH_MAX];
    bool found = false;
    for (size_t index = 0; index < mounts->count && !found; ++index) {
        darwin_mount *mount = mounts->entries[index];
        fsid_t host_fsid = mount->host_fsid;
        found = (int32_t)mount->device == fsid->val[0] && fsgetpath(host, sizeof(host), &host_fsid, object) >= 0 &&
                (darwin_guest_in_mount(mount, host, guest) || darwin_mount_of_host(mounts, host, guest) != nullptr);
    }
    darwin_mounts_release(mounts);
    if (!found) {
        errno = ENOENT;
        return -1;
    }
    size_t length = strlen(guest) + 1;
    if (length > size) {
        errno = ENOSPC;
        return -1;
    }
    memcpy(buffer, guest, length);
    return (ssize_t)length;
}
DARWIN_SHIM(fsgetpath)
