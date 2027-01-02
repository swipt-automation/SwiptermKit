#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/root.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/copy.h"
#include "shared/descriptors.h"
#include "shared/fs_client.h"
#include "shared/ipc.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int mount_request(ipc_packet *request, pid_t *busy) {
    uint64_t reply = ipc_request(&darwin_runtime, request);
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

static int mount_directory(const char *source, const char *path, uid_t owner, dev_t device, int flags) {
    char directory[DARWIN_PATH_MAX], place[DARWIN_PATH_MAX];
    if (!copyin_string(source, directory, sizeof(directory)) || !copyin_string(path, place, sizeof(place))) {
        return -1;
    }
    ipc_packet request = {.header = {.kind = IPC_MOUNT, .id = (uint32_t)device | (uint64_t)owner << 32}};
    ipc_append(&request, &flags, sizeof(flags));
    ipc_add_string(&request, directory);
    ipc_add_string(&request, place);
    return mount_request(&request, nullptr);
}
DARWIN_ENTRY(mount_directory)
DARWIN_CALL_AS(swipterm_mount, mount_directory)

static int unmount_volume(const char *path, int flags, pid_t *busy) {
    dev_t device = darwin_mount_device(path, flags);
    if (device == -1) {
        return -1;
    }
    for (fs_client *client = fs_client_next(nullptr); client != nullptr; client = fs_client_next(client)) {
        fs_client_drain_async(client);
    }
    uint64_t id = (uint32_t)device | (uint64_t)(flags & MNT_FORCE) << 32;
    pid_t holder;
    int result = mount_request(&(ipc_packet){.header = {.kind = IPC_UNMOUNT, .id = id}}, &holder);
    return busy == nullptr || copyout(&holder, busy, sizeof(holder)) ? result : -1;
}
DARWIN_ENTRY(unmount_volume)
DARWIN_CALL_AS(swipterm_unmount, unmount_volume)

static int shim_unmount(const char *path, int flags) {
    return unmount_volume(path, flags, nullptr);
}
DARWIN_CALL(unmount)

static void statfs_place(const darwin_mount *mount, struct statfs *info) {
    mount = mount->volume;
    memset(info->f_mntonname, 0, sizeof(info->f_mntonname));
    memset(info->f_mntfromname, 0, sizeof(info->f_mntfromname));
    strlcpy(info->f_mntonname, guest_display(mount->guest), sizeof(info->f_mntonname));
    snprintf(info->f_mntfromname, sizeof(info->f_mntfromname), "/dev/disk%u", (unsigned)mount->device);
    info->f_fsid = (fsid_t){.val = {(int32_t)mount->device, 0}};
    info->f_flags &= ~(uint32_t)(MNT_ROOTFS | MNT_RDONLY | MNT_NOSUID | MNT_DONTBROWSE);
    info->f_flags |= mount->options.flags & (MNT_RDONLY | MNT_NOSUID | MNT_DONTBROWSE);
    if (mount->guest[0] == '\0') {
        info->f_flags |= MNT_ROOTFS;
    }
}

static int statfs_mount(const darwin_mount *mount, struct statfs *info) {
    if (mount->ops->statfs(mount, info) != 0) {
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
    struct statfs found;
    return darwin_node_statfs(&node, &found) == 0 && copyout(&found, info, sizeof(found)) ? 0 : -1;
}
DARWIN_CALL(statfs)
DARWIN_CALL_AS(statfs64, shim_statfs)

int darwin_fd_statfs(int fd, struct statfs *info) {
    DARWIN_NODE(node);
    if (!darwin_fd_find(fd, &node, true)) {
        return -1;
    }
    // A mount of the host can be a single file, which the host may not tell about.
    const darwin_volume_ops *ops = darwin_node_ops(&node);
    struct statfs found;
    if ((ops->host_files ? fstatfs(fd, &found) : ops->statfs(node.mount, &found)) != 0) {
        return -1;
    }
    if (node.mount != nullptr) {
        statfs_place(node.mount, &found);
    }
    return copyout(&found, info, sizeof(found)) ? 0 : -1;
}
DARWIN_ENTRY(darwin_fd_statfs)
DARWIN_CALL_AS(fstatfs, darwin_fd_statfs)
DARWIN_CALL_AS(fstatfs64, darwin_fd_statfs)

static int mount_compare(const void *left, const void *right) {
    return strcmp((*(darwin_mount *const *)left)->guest, (*(darwin_mount *const *)right)->guest);
}

static int mounts_list(struct statfs *out, size_t capacity, bool images) {
    darwin_mounts *mounts = darwin_mounts_acquire(&darwin_runtime);
    size_t count = mounts->count;
    darwin_mount **sorted = runtime_malloc(count * sizeof(*sorted));
    memcpy(sorted, mounts->entries, count * sizeof(*sorted));
    qsort(sorted, count, sizeof(*sorted), mount_compare);
    size_t total = 0;
    struct statfs info;
    bool copied = true;
    for (size_t index = 0; copied && index < count; ++index) {
        if (!sorted[index]->directory || sorted[index]->volume != sorted[index] ||
            (images && sorted[index]->ops->host_files) || statfs_mount(sorted[index], &info) != 0) {
            continue;
        }
        if (total < capacity) {
            copied = copyout(&info, &out[total], sizeof(info));
        }
        total++;
    }
    int saved = errno;
    runtime_free(sorted);
    darwin_mounts_release(mounts);
    errno = saved;
    return copied ? (int)total : -1;
}

int darwin_images_statfs(struct statfs *out, size_t capacity) {
    return mounts_list(out, capacity, true);
}
DARWIN_ENTRY(darwin_images_statfs)

bool darwin_image_mount_point(dev_t device, char path[MNAMELEN]) {
    darwin_mounts *mounts = darwin_mounts_acquire(&darwin_runtime);
    const darwin_mount *found = nullptr;
    for (size_t i = 0; i < mounts->count; ++i) {
        const darwin_mount *mount = mounts->entries[i];
        if (mount->options.image == nullptr) {
            continue;
        }
        if (mount->device == device) {
            found = mount->volume;
            break;
        }
        if (found == nullptr && mount->options.image_device == device) {
            found = mount->volume;
        }
    }
    if (found != nullptr) {
        strlcpy(path, guest_display(found->guest), MNAMELEN);
    }
    darwin_mounts_release(mounts);
    return found != nullptr;
}

int shim_getfsstat(struct statfs *buffer, int size, int mode) {
    (void)mode;
    size_t capacity = buffer == nullptr || size < 0 ? 0 : (size_t)size / sizeof(struct statfs);
    int total = mounts_list(buffer, capacity, false);
    return buffer == nullptr || total < 0 ? total : (int)((size_t)total < capacity ? (size_t)total : capacity);
}
DARWIN_CALL(getfsstat)
DARWIN_CALL_AS(getfsstat64, shim_getfsstat)

ssize_t shim_fsgetpath(char *buffer, size_t size, fsid_t *volume, uint64_t object) {
    fsid_t fsid;
    if (!copyin(volume, &fsid, sizeof(fsid))) {
        return -1;
    }
    darwin_mounts *mounts = darwin_mounts_acquire(&darwin_runtime);
    char guest[DARWIN_PATH_MAX];
    bool found = false;
    for (size_t index = 0; index < mounts->count && !found; ++index) {
        const darwin_mount *mount = mounts->entries[index];
        found = (int32_t)mount->device == fsid.val[0] && mount->ops->path_of_inode(mounts, mount, object, guest) == 0;
    }
    darwin_mounts_release(mounts);
    if (!found) {
        errno = ENOENT;
        return -1;
    }
    darwin_root_strip(guest);
    size_t length = strlen(guest) + 1;
    if (length > size) {
        errno = ENOSPC;
        return -1;
    }
    return copyout(guest, buffer, length) ? (ssize_t)length : -1;
}
DARWIN_CALL(fsgetpath)
