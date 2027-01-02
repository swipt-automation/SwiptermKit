#include "runner/filesystem/vfd.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/kqueue.h"
#include "runner/filesystem/resolve.h"
#include "runner/filesystem/root.h"
#include "runner/process/spawn.h"
#include "runner/runtime.h"
#include "runner/state.h"
#include "shared/allocation.h"
#include "shared/copy.h"
#include "shared/fs_client.h"
#include "shared/gate.h"
#include "shared/lock.h"
#include "shared/volume.h"
#ifdef DARWIN_WORKER
#include "worker/control.h"
#include "worker/program.h"
#include "worker/terminal.h"
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <os/lock.h>
#include <poll.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/filio.h>
#include <sys/ioctl.h>
#include <sys/param.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "shared/kernel_errno.h"

enum : size_t {
    VFD_INLINE_SLOTS = 2048,
    VFD_OFD_CHUNK_SHIFT = 9,
    VFD_OFD_CHUNK_SIZE = 1u << VFD_OFD_CHUNK_SHIFT,
    VFD_OFD_MAX_CHUNKS = 128,
    VFD_MAX_SLOTS = DARWIN_MAX_FILES,
};

typedef enum : uint8_t {
    VFD_KIND_NONE = 0,
    VFD_KIND_VIRTUAL = 1,
} vfd_kind;

typedef struct {
    uint32_t ofd_id;
    uint16_t local_idx;
    uint8_t kind;
    uint8_t flags;
} vfd_slot;

enum : uint8_t {
    // Host code can use the descriptor as well, as the kernel has the open file.
    VFD_FLAG_HOST = 0x80,
};

typedef struct {
    fs_client *client;
    apfs_ino_t ino;
    uint32_t ofd_id;
    dev_t device;
    // Those of the descriptors, and of the operations that are using it.
    uint32_t refs;
    bool in_use;
    // The host file for host code.
    dev_t host_device;
    ino_t host_inode;
} vfd_local_ofd;

typedef struct {
    fs_client *client;
    uint32_t ofd_id;
    bool last;
    bool visible;
} vfd_close_work;

enum : size_t {
    VFD_THREAD_CWD_SLOTS = 32,
    VFD_PATH_CACHE_SLOTS = 8,
};

typedef struct {
    const fs_client *client;
    apfs_ino_t ino;
    uint64_t gen;
    uint64_t mount_gen;
    bool is_dir;
    bool removed;
    char guest[DARWIN_PATH_MAX];
} vfd_path_cache_entry;

typedef struct {
    uintptr_t thread;
    bool active;
    darwin_vfd_file file;
    char resource[DARWIN_PATH_MAX];
} vfd_thread_cwd;

static os_unfair_lock vfd_lock = OS_UNFAIR_LOCK_INIT;
static vfd_slot vfd_inline[VFD_INLINE_SLOTS];
static vfd_slot *vfd_ext;
static size_t vfd_ext_cap;
static int vfd_high = -1;
// Whether the process can have locks that end when it closes any descriptor of their file.
static _Atomic bool process_locks;
// The kernel has a duplicate of this descriptor of /dev/null for every virtual one, so that nobody else gets its
// number.
static int null_fd = -1;
// The standard descriptors that host code uses, whatever becomes of them.
static uint8_t host_standard;

static vfd_local_ofd ofd_inline[VFD_OFD_CHUNK_SIZE];
static vfd_local_ofd *ofd_chunks[VFD_OFD_MAX_CHUNKS];
static size_t ofd_chunk_count;

// Without a client the kernel knows the working directory, and the same for that of a thread.
static darwin_vfd_file cwd_file;
static char cwd_resource[DARWIN_PATH_MAX];
static vfd_thread_cwd thread_cwds[VFD_THREAD_CWD_SLOTS];
static uint32_t thread_cwd_active;
static vfd_path_cache_entry path_cache[VFD_PATH_CACHE_SLOTS];
static uint32_t path_cache_next;

static vfd_local_ofd *acquire_ofd(int fd, bool need_read, bool need_write, uint16_t *local_idx_out);
static void release_ofd(uint16_t local_idx);

static inline void path_cache_clear_locked(void) {
    memset(path_cache, 0, sizeof(path_cache));
    path_cache_next = 0;
}

static vfd_thread_cwd *thread_cwd_find_locked(uintptr_t self, bool create) {
    vfd_thread_cwd *empty = nullptr;
    for (size_t i = 0; i < VFD_THREAD_CWD_SLOTS; ++i) {
        if (thread_cwds[i].active) {
            if (thread_cwds[i].thread == self) {
                return &thread_cwds[i];
            }
        } else if (!empty) {
            empty = &thread_cwds[i];
        }
    }
    if (create && empty) {
        empty->thread = self;
        empty->active = true;
        empty->file = (darwin_vfd_file){};
        ++thread_cwd_active;
        return empty;
    }
    return nullptr;
}

static vfd_slot *slot_get(int fd) {
    if (fd < 0 || (size_t)fd >= VFD_MAX_SLOTS) {
        return nullptr;
    }
    if ((size_t)fd < VFD_INLINE_SLOTS) {
        return &vfd_inline[fd];
    }
    size_t idx = (size_t)fd - VFD_INLINE_SLOTS;
    return idx < vfd_ext_cap ? &vfd_ext[idx] : nullptr;
}

static vfd_slot *slot_ensure(int fd) {
    if (fd < 0 || (size_t)fd >= VFD_MAX_SLOTS) {
        return nullptr;
    }
    if ((size_t)fd < VFD_INLINE_SLOTS) {
        return &vfd_inline[fd];
    }
    size_t idx = (size_t)fd - VFD_INLINE_SLOTS;
    if (idx >= vfd_ext_cap) {
        size_t next = vfd_ext_cap ? vfd_ext_cap * 2 : 1024;
        while (next <= idx) {
            next *= 2;
        }
        if (next > VFD_MAX_SLOTS - VFD_INLINE_SLOTS) {
            next = VFD_MAX_SLOTS - VFD_INLINE_SLOTS;
        }
        vfd_slot *grown;
        HOST_CALL((grown = runtime_realloc(vfd_ext, next * sizeof(*grown))) ? 0 : -1);
        if (!grown) {
            return nullptr;
        }
        memset(grown + vfd_ext_cap, 0, (next - vfd_ext_cap) * sizeof(*grown));
        vfd_ext = grown;
        vfd_ext_cap = next;
    }
    return &vfd_ext[idx];
}

static vfd_local_ofd *ofd_get(uint16_t local_idx) {
    if (local_idx == 0) {
        return nullptr;
    }
    size_t idx = (size_t)local_idx - 1;
    if (idx < VFD_OFD_CHUNK_SIZE) {
        return &ofd_inline[idx];
    }
    size_t chunk = idx >> VFD_OFD_CHUNK_SHIFT;
    if (chunk >= VFD_OFD_MAX_CHUNKS || ofd_chunks[chunk] == nullptr) {
        return nullptr;
    }
    return &ofd_chunks[chunk][idx & (VFD_OFD_CHUNK_SIZE - 1)];
}

#ifndef DARWIN_WORKER
static size_t ofd_capacity_locked(void) {
    return (ofd_chunk_count ? ofd_chunk_count : 1) * VFD_OFD_CHUNK_SIZE;
}
#endif

static uint16_t ofd_alloc(const darwin_vfd_file *file) {
    if (ofd_chunk_count == 0) {
        ofd_chunks[0] = ofd_inline;
        ofd_chunk_count = 1;
    }
    size_t index = 0;
    while (index < ofd_chunk_count * VFD_OFD_CHUNK_SIZE && ofd_get((uint16_t)(index + 1))->in_use) {
        ++index;
    }
    if (index == ofd_chunk_count * VFD_OFD_CHUNK_SIZE) {
        if (ofd_chunk_count >= VFD_OFD_MAX_CHUNKS || index + VFD_OFD_CHUNK_SIZE > UINT16_MAX) {
            return 0;
        }
        vfd_local_ofd *chunk;
        HOST_CALL((chunk = runtime_calloc(VFD_OFD_CHUNK_SIZE, sizeof(*chunk))) ? 0 : -1);
        if (chunk == nullptr) {
            return 0;
        }
        ofd_chunks[ofd_chunk_count++] = chunk;
    }
    *ofd_get((uint16_t)(index + 1)) = (vfd_local_ofd){
        .client = file->client,
        .ino = file->ino,
        .ofd_id = file->ofd_id,
        .device = file->device,
        .refs = 1,
        .in_use = true,
    };
    return (uint16_t)(index + 1);
}

static int null_descriptor(void) {
    os_unfair_lock_lock(&vfd_lock);
    if (null_fd < 0) {
        null_fd = darwin_fd_private(HOST_CALL((open)("/dev/null", O_RDWR | O_CLOEXEC)));
    }
    int fd = null_fd;
    os_unfair_lock_unlock(&vfd_lock);
    return fd;
}

// Host code can close a descriptor that it uses, after which the number can be that of something else.
static vfd_slot *slot_virtual_locked(int fd) {
    vfd_slot *slot = slot_get(fd);
    if (slot == nullptr || slot->kind != VFD_KIND_VIRTUAL || (slot->flags & VFD_FLAG_HOST) == 0) {
        return slot != nullptr && slot->kind == VFD_KIND_VIRTUAL ? slot : nullptr;
    }
    struct stat info;
    const vfd_local_ofd *ofd = ofd_get(slot->local_idx);
    bool same = HOST_CALL((fstat)(fd, &info)) == 0 && info.st_dev == ofd->host_device && info.st_ino == ofd->host_inode;
    return same ? slot : nullptr;
}

static void slot_fill_locked(int fd, uint16_t local_idx, uint8_t flags) {
    *slot_get(fd) = (vfd_slot){
        .ofd_id = ofd_get(local_idx)->ofd_id,
        .local_idx = local_idx,
        .kind = VFD_KIND_VIRTUAL,
        .flags = flags,
    };
    vfd_high = MAX(vfd_high, fd);
}

static uint8_t slot_flags(bool cloexec, bool clofork) {
    return (uint8_t)((cloexec ? FD_CLOEXEC : 0) | (clofork ? FD_CLOFORK : 0));
}

static void ofd_release_locked(uint16_t local_idx, vfd_close_work *work_out) {
    *work_out = (vfd_close_work){};
    vfd_local_ofd *ofd = ofd_get(local_idx);
    if (ofd == nullptr || !ofd->in_use) {
        return;
    }
    bool last = --ofd->refs == 0;
    *work_out = (vfd_close_work){
        .client = ofd->client,
        .ofd_id = ofd->ofd_id,
        .last = last,
        // What others can notice has to happen before the program continues.
        .visible = process_locks || fs_client_ofd_locked(ofd->client, ofd->ofd_id) ||
                   (fs_client_status_flags(ofd->client, ofd->ofd_id) & O_ACCMODE) != O_RDONLY,
    };
    if (last) {
        ofd->in_use = false;
    }
}

static int ofd_finish_close(const vfd_close_work *w) {
    if (!w->last) {
        return 0;
    }
    if (!w->visible) {
        fs_client_close_async(w->client, w->ofd_id);
        return 0;
    }
    return fs_client_close(w->client, w->ofd_id);
}

// The same after the program closed a descriptor, which ends the locks of the process even when others remain.
static int descriptor_finish_close(const vfd_close_work *w) {
    if (w->client != nullptr && !w->last && process_locks) {
        return fs_client_unlock(w->client, w->ofd_id, FS_LOCK_PROCESS, 0, INT64_MAX);
    }
    return ofd_finish_close(w);
}

// MARK: - Places

// Turns the path of an inode in the volume into its path in the container. `removed` is whether only the inode is left.
static int path_in_container(const darwin_mounts *mounts, fs_client *client, apfs_ino_t ino, bool directory,
                             char guest[DARWIN_PATH_MAX], bool *removed) {
    uint64_t gen = directory ? fs_client_dir_path_gen(client) : fs_client_path_gen(client);
    uint64_t mount_gen = atomic_load_explicit(&darwin_runtime.vfs.generation, memory_order_acquire);
    if (gen != 0) {
        os_unfair_lock_lock(&vfd_lock);
        for (size_t i = 0; i < VFD_PATH_CACHE_SLOTS; ++i) {
            if (path_cache[i].client == client && path_cache[i].ino == ino && path_cache[i].is_dir == directory &&
                path_cache[i].gen == gen && path_cache[i].mount_gen == mount_gen) {
                strlcpy(guest, path_cache[i].guest, DARWIN_PATH_MAX);
                *removed = path_cache[i].removed;
                os_unfair_lock_unlock(&vfd_lock);
                return 0;
            }
        }
        os_unfair_lock_unlock(&vfd_lock);
    }
    char path[DARWIN_PATH_MAX] = "/";
    int err = fs_client_get_path(client, ino, path + 1, sizeof(path) - 1, removed);
    if (err != 0) {
        return err;
    }
    if (!darwin_guest_path_in_image(mounts, client, path[1] == '\0' ? "" : path, guest)) {
        return -ENOENT;
    }
    uint64_t after_gen = directory ? fs_client_dir_path_gen(client) : fs_client_path_gen(client);
    uint64_t after_mount = atomic_load_explicit(&darwin_runtime.vfs.generation, memory_order_acquire);
    if (gen != 0 && after_gen == gen && after_mount == mount_gen) {
        os_unfair_lock_lock(&vfd_lock);
        size_t slot = VFD_PATH_CACHE_SLOTS;
        for (size_t i = 0; i < VFD_PATH_CACHE_SLOTS; ++i) {
            if (path_cache[i].client == client && path_cache[i].ino == ino && path_cache[i].is_dir == directory) {
                slot = i;
                break;
            }
        }
        if (slot == VFD_PATH_CACHE_SLOTS) {
            slot = path_cache_next++ % VFD_PATH_CACHE_SLOTS;
        }
        path_cache[slot].client = client;
        path_cache[slot].ino = ino;
        path_cache[slot].gen = gen;
        path_cache[slot].mount_gen = mount_gen;
        path_cache[slot].is_dir = directory;
        path_cache[slot].removed = *removed;
        strlcpy(path_cache[slot].guest, guest, sizeof(path_cache[slot].guest));
        os_unfair_lock_unlock(&vfd_lock);
    }
    return 0;
}

int darwin_vfd_inode_path(const darwin_mounts *mounts, fs_client *client, apfs_ino_t ino, char guest[DARWIN_PATH_MAX]) {
    bool removed;
    int err = path_in_container(mounts, client, ino, false, guest, &removed);
    return err ?: (removed ? -ENOENT : 0);
}

static darwin_vfd_file cwd_locked(void) {
    const vfd_thread_cwd *thread = thread_cwd_active ? thread_cwd_find_locked(darwin_thread_storage(), false) : nullptr;
    return thread != nullptr ? thread->file : cwd_file;
}

bool darwin_vfd_get_cwd(darwin_vfd_file *file) {
    os_unfair_lock_lock(&vfd_lock);
    *file = cwd_locked();
    os_unfair_lock_unlock(&vfd_lock);
    return file->client != nullptr;
}
DARWIN_ENTRY(darwin_vfd_get_cwd)

bool darwin_vfd_resource_cwd(char path[DARWIN_PATH_MAX]) {
    os_unfair_lock_lock(&vfd_lock);
    const vfd_thread_cwd *thread = thread_cwd_active ? thread_cwd_find_locked(darwin_thread_storage(), false) : nullptr;
    const char *resource = thread ? thread->resource : cwd_resource;
    bool found = *resource != '\0';
    if (found) {
        strlcpy(path, resource, DARWIN_PATH_MAX);
    }
    os_unfair_lock_unlock(&vfd_lock);
    return found;
}

int darwin_vfd_locate(const darwin_mounts *mounts, int fd, bool need_path, darwin_node *node) {
    darwin_vfd_file file;
    if (fd == AT_FDCWD ? darwin_vfd_get_cwd(&file) : darwin_vfd_get_file(fd, &file)) {
        return darwin_vfd_locate_file(mounts, &file, need_path, node);
    }
    return -EBADF;
}

int darwin_vfd_locate_file(const darwin_mounts *mounts, const darwin_vfd_file *file, bool need_path,
                           darwin_node *node) {
    apfs_stat stat = {};
    int err = fs_client_getattr(file->client, file->ino, &stat);
    if (err == 0) {
        node->mount = nullptr;
        if (!need_path && file->device != 0) {
            for (size_t i = 0; i < mounts->count; ++i) {
                if (mounts->entries[i]->options.image == file->client && mounts->entries[i]->device == file->device) {
                    node->mount = mounts->entries[i];
                    break;
                }
            }
        }
        if (node->mount == nullptr && (node->mount = darwin_mount_of_image(mounts, file->client)) == nullptr) {
            err = -ENOENT;
        }
    }
    if (err != 0) {
        return err;
    }
    node->guest[0] = '\0';
    node->rel[0] = '\0';
    if (need_path) {
        bool removed;
        if (path_in_container(mounts, file->client, file->ino, S_ISDIR(stat.mode), node->guest, &removed) == 0) {
            darwin_node_place(node, darwin_mount_covering(mounts, node->guest));
        } else {
            strcpy(node->guest, node->mount->guest);
        }
    }
    darwin_image_found(node, &stat);
    node->parent_ino = stat.parent_ino;
    return 0;
}

static int locate(const darwin_mounts *mounts, int fd, darwin_node *node) {
    if (!(fd == AT_FDCWD ? darwin_vfd_get_cwd(&(darwin_vfd_file){}) : darwin_vfd_is_virtual(fd))) {
        return 0;
    }
    int error = darwin_vfd_locate(mounts, fd, true, node);
    if (error) {
        return error;
    }
    if (node->rel[0] == '\0' && S_ISDIR(node->host.st_mode)) {
        return -ENOENT;
    }
    return 1;
}

void darwin_vfd_attach(darwin_mounts *mounts) {
    os_unfair_lock_lock(&vfd_lock);
    path_cache_clear_locked();
    os_unfair_lock_unlock(&vfd_lock);
    for (size_t i = 0; i < mounts->count; ++i) {
        if (!mounts->entries[i]->ops->host_files) {
            mounts->locate = locate;
        }
    }
}

void darwin_vfd_post_fork_reset(void) {
    vfd_lock = OS_UNFAIR_LOCK_INIT;
    vfd_ext = nullptr;
    vfd_ext_cap = 0;
    vfd_high = -1;
    process_locks = false;
    null_fd = -1;
    memset(ofd_chunks, 0, sizeof(ofd_chunks));
    ofd_chunk_count = 0;
    cwd_file = (darwin_vfd_file){};
    memset(vfd_inline, 0, sizeof(vfd_inline));
    memset(ofd_inline, 0, sizeof(ofd_inline));
    memset(thread_cwds, 0, sizeof(thread_cwds));
    thread_cwd_active = 0;
    path_cache_clear_locked();
}
DARWIN_ENTRY(darwin_vfd_post_fork_reset)

static void drain_all(void) {
    fs_client *client = nullptr;
    while ((client = fs_client_next(client)) != nullptr) {
        fs_client_drain_async(client);
    }
}

static void null_close(void) {
    if (null_fd >= 0) {
        HOST_CALL((close)(null_fd));
        null_fd = -1;
    }
}

void darwin_vfd_reset(void) {
    darwin_vfd_reset_mmaps();
    darwin_vfd_close_all(false);
    null_close();
    drain_all();
    darwin_vfd_file close_cwds[VFD_THREAD_CWD_SLOTS + 1];
    size_t close_n = 0;
    os_unfair_lock_lock(&vfd_lock);
    if (cwd_file.client != nullptr) {
        close_cwds[close_n++] = cwd_file;
    }
    for (size_t i = 0; i < VFD_THREAD_CWD_SLOTS; ++i) {
        if (thread_cwds[i].active && thread_cwds[i].file.client != nullptr) {
            close_cwds[close_n++] = thread_cwds[i].file;
        }
    }

    cwd_file = (darwin_vfd_file){};
    cwd_resource[0] = '\0';
    host_standard = 0;
    vfd_high = -1;
    process_locks = false;
    vfd_ext = nullptr;
    vfd_ext_cap = 0;
    memset(ofd_chunks, 0, sizeof(ofd_chunks));
    ofd_chunk_count = 0;
    memset(vfd_inline, 0, sizeof(vfd_inline));
    memset(ofd_inline, 0, sizeof(ofd_inline));
    memset(thread_cwds, 0, sizeof(thread_cwds));
    thread_cwd_active = 0;
    path_cache_clear_locked();
    os_unfair_lock_unlock(&vfd_lock);
    for (size_t i = 0; i < close_n; ++i) {
        fs_client_close(close_cwds[i].client, close_cwds[i].ofd_id);
    }
}
DARWIN_ENTRY(darwin_vfd_reset)

// MARK: - Queries & Installation

bool darwin_vfd_is_virtual(int fd) {
    os_unfair_lock_lock(&vfd_lock);
    vfd_slot *s = slot_virtual_locked(fd);
    bool is = s != nullptr;
    os_unfair_lock_unlock(&vfd_lock);
    return is;
}
DARWIN_ENTRY(darwin_vfd_is_virtual)

static bool file_locked(int fd, darwin_vfd_file *file) {
    const vfd_slot *slot = slot_virtual_locked(fd);
    if (slot == nullptr) {
        return false;
    }
    const vfd_local_ofd *ofd = ofd_get(slot->local_idx);
    *file = (darwin_vfd_file){.client = ofd->client, .ino = ofd->ino, .ofd_id = ofd->ofd_id, .device = ofd->device};
    return true;
}

bool darwin_vfd_get_file(int fd, darwin_vfd_file *file) {
    os_unfair_lock_lock(&vfd_lock);
    bool ok = file_locked(fd, file);
    os_unfair_lock_unlock(&vfd_lock);
    return ok;
}
DARWIN_ENTRY(darwin_vfd_get_file)

int darwin_vfd_get_fd_flags(int fd) {
    os_unfair_lock_lock(&vfd_lock);
    vfd_slot *s = slot_virtual_locked(fd);
    int res = s != nullptr ? (int)(s->flags & (FD_CLOEXEC | FD_CLOFORK)) : -EBADF;
    os_unfair_lock_unlock(&vfd_lock);
    return res;
}
DARWIN_ENTRY(darwin_vfd_get_fd_flags)

int darwin_vfd_set_fd_flags(int fd, int flags) {
    os_unfair_lock_lock(&vfd_lock);
    vfd_slot *s = slot_virtual_locked(fd);
    if (s == nullptr) {
        os_unfair_lock_unlock(&vfd_lock);
        return -EBADF;
    }
    flags &= FD_CLOEXEC | FD_CLOFORK;
    s->flags = (uint8_t)((s->flags & VFD_FLAG_HOST) | flags);
    HOST_CALL(fcntl(fd, F_SETFD, flags));
    os_unfair_lock_unlock(&vfd_lock);
    return 0;
}
DARWIN_ENTRY(darwin_vfd_set_fd_flags)

int darwin_vfd_get_status_flags(int fd) {
    os_unfair_lock_lock(&vfd_lock);
    darwin_vfd_file file;
    int flags = file_locked(fd, &file) ? (int)fs_client_status_flags(file.client, file.ofd_id) : -EBADF;
    os_unfair_lock_unlock(&vfd_lock);
    return flags;
}
DARWIN_ENTRY(darwin_vfd_get_status_flags)

// Places an open file at a number that the kernel has reserved.
static int install(int fd, const darwin_vfd_file *file, uint8_t flags) {
    os_unfair_lock_lock(&vfd_lock);
    uint16_t local_idx = slot_ensure(fd) != nullptr ? ofd_alloc(file) : 0;
    if (local_idx != 0) {
        slot_fill_locked(fd, local_idx, flags);
    }
    os_unfair_lock_unlock(&vfd_lock);
    return local_idx ? 0 : -ENOMEM;
}

int darwin_vfd_install(const darwin_vfd_file *file, bool cloexec, bool clofork) {
    int null = null_descriptor();
    uint8_t flags = slot_flags(cloexec, clofork);
    int number = null < 0 ? null : HOST_CALL(fcntl(null, cloexec ? F_DUPFD_CLOEXEC : F_DUPFD, 0));
    return darwin_fd_created_with(number, ^int(int fd) {
        if (clofork) {
            HOST_CALL(fcntl(fd, F_SETFD, flags));
        }
        return install(fd, file, flags);
    });
}

int darwin_vfd_install_at(int target, const darwin_vfd_file *file, bool cloexec, bool clofork) {
    uint8_t flags = slot_flags(cloexec, clofork);
    int null = null_descriptor();
    if (null < 0) {
        return null;
    }
    return darwin_fd_placed_with(null, target, flags, ^int(int fd) {
        int error = install(fd, file, flags);
#ifdef DARWIN_WORKER
        if (!error) {
            terminal_mark_non_terminal(fd);
        }
#endif
        return error;
    });
}
DARWIN_ENTRY(darwin_vfd_install_at)

bool darwin_vfd_release(int fd, int *error_out) {
    vfd_close_work work = {};
    os_unfair_lock_lock(&vfd_lock);
    bool virtual = slot_virtual_locked(fd) != nullptr;
    vfd_slot *slot = slot_get(fd);
    if (slot != nullptr && slot->kind == VFD_KIND_VIRTUAL) {
        ofd_release_locked(slot->local_idx, &work);
        *slot = (vfd_slot){};
    }
    os_unfair_lock_unlock(&vfd_lock);
    *error_out = descriptor_finish_close(&work);
    return virtual;
}

// Lets go of the open file whose number the kernel gave to something else.
void darwin_vfd_replaced(int fd) {
    int error;
    darwin_vfd_release(fd, &error);
}

void darwin_vfd_use_host(int fd) {
    if (fd >= 0 && fd <= STDERR_FILENO) {
        host_standard |= (uint8_t)(1 << fd);
    }
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = acquire_ofd(fd, false, false, &local_idx);
    if (ofd == nullptr) {
        return;
    }
    os_unfair_lock_lock(&vfd_lock);
    const vfd_slot *slot = slot_virtual_locked(fd);
    bool needed = slot != nullptr && (slot->flags & VFD_FLAG_HOST) == 0;
    os_unfair_lock_unlock(&vfd_lock);
    int host = -1;
    struct stat info;
    if (needed && fs_client_open_host(ofd->client, ofd->ofd_id, &host) == 0 && HOST_CALL((fstat)(host, &info)) == 0) {
        os_unfair_lock_lock(&vfd_lock);
        ofd->host_device = info.st_dev;
        ofd->host_inode = info.st_ino;
        vfd_slot *used = slot_virtual_locked(fd);
        if (used != nullptr && used->local_idx == local_idx && (used->flags & VFD_FLAG_HOST) == 0 &&
            HOST_CALL((dup2)(host, fd)) == fd) {
            HOST_CALL(fcntl(fd, F_SETFD, used->flags & (FD_CLOEXEC | FD_CLOFORK)));
            used->flags |= VFD_FLAG_HOST;
        }
        os_unfair_lock_unlock(&vfd_lock);
    }
    if (host >= 0) {
        HOST_CALL((close)(host));
    }
    release_ofd(local_idx);
}
DARWIN_ENTRY(darwin_vfd_use_host)

void darwin_vfd_use_standard(int fd) {
    if (fd <= STDERR_FILENO && (host_standard & (1 << fd)) != 0) {
        darwin_vfd_use_host(fd);
    }
}
DARWIN_ENTRY(darwin_vfd_use_standard)

void darwin_vfd_host_closed(int fd) {
    os_unfair_lock_lock(&vfd_lock);
    const vfd_slot *slot = slot_get(fd);
    bool closed = slot != nullptr && slot->kind == VFD_KIND_VIRTUAL && slot_virtual_locked(fd) == nullptr;
    os_unfair_lock_unlock(&vfd_lock);
    if (closed) {
        darwin_vfd_replaced(fd);
    }
}

int darwin_vfd_send(int fd) {
    uint16_t local_idx = 0;
    const vfd_local_ofd *ofd = acquire_ofd(fd, false, false, &local_idx);
    if (ofd == nullptr) {
        return -EBADF;
    }
    int token = -1;
    int err = fs_client_scm_export(ofd->client, ofd->ofd_id, &token);
    release_ofd(local_idx);
    if (err != 0) {
        return err;
    }
    return token;
}

void darwin_vfd_sent(int token, bool delivered) {
    if (!delivered) {
        fs_scm_abort(token);
    }
    HOST_CALL((close)(token));
}

int darwin_vfd_receive(int token) {
    darwin_vfd_file file = {};
    int error = fs_scm_redeem(token, &file.client, &file.ofd_id, &file.ino);
    if (error == -EFTYPE) {
        return error;
    }
    HOST_CALL((close)(token));
    if (error != 0) {
        return error;
    }
    int fd = darwin_vfd_install(&file, false, false);
    if (fd < 0) {
        fs_client_close(file.client, file.ofd_id);
    }
    return fd;
}

int darwin_vfd_share(int fd, int target, uint8_t flags) {
    os_unfair_lock_lock(&vfd_lock);
    const vfd_slot *source = slot_virtual_locked(fd);
    int error = source == nullptr ? EBADF : slot_ensure(target) == nullptr ? ENOMEM : 0;
    if (error == 0) {
        // The slots can have moved.
        source = slot_get(fd);
        ofd_get(source->local_idx)->refs++;
        slot_fill_locked(target, source->local_idx, flags | (source->flags & VFD_FLAG_HOST));
    }
    os_unfair_lock_unlock(&vfd_lock);
    return -error;
}

void darwin_vfd_close_all(bool only_close_on_exec) {
    os_unfair_lock_lock(&vfd_lock);
    int high = vfd_high;
    os_unfair_lock_unlock(&vfd_lock);
    for (int fd = 0; fd <= high; ++fd) {
        int flags = darwin_vfd_get_fd_flags(fd);
        if (flags < 0) {
            darwin_vfd_host_closed(fd);
        } else if (!only_close_on_exec || (flags & FD_CLOEXEC) != 0) {
            darwin_fd_discard(fd);
        }
    }
}
DARWIN_ENTRY(darwin_vfd_close_all)

// Returns the count of all, of which it stores as many as fit.
static int list_virtual(int *fds_out, int capacity) {
    int count = 0;
    os_unfair_lock_lock(&vfd_lock);
    for (int fd = 0; fd <= vfd_high; ++fd) {
        if (slot_virtual_locked(fd) != nullptr) {
            if (fds_out && count < capacity) {
                fds_out[count] = fd;
            }
            ++count;
        }
    }
    os_unfair_lock_unlock(&vfd_lock);
    return count;
}

int darwin_vfd_snapshot(int **fds_out) {
    int *fds = nullptr;
    int capacity = 0;
    for (;;) {
        int count = list_virtual(fds, capacity);
        if (count <= capacity) {
            *fds_out = fds;
            return count;
        }
        HOST_CALL((runtime_free(fds), 0));
        HOST_CALL((fds = runtime_calloc((size_t)count, sizeof(*fds))) ? 0 : -1);
        if (!fds) {
            *fds_out = nullptr;
            return -ENOMEM;
        }
        capacity = count;
    }
}
DARWIN_ENTRY(darwin_vfd_snapshot)

// MARK: - Data I/O

static vfd_local_ofd *acquire_ofd(int fd, bool need_read, bool need_write, uint16_t *local_idx_out) {
    os_unfair_lock_lock(&vfd_lock);
    vfd_slot *s = slot_virtual_locked(fd);
    vfd_local_ofd *ofd = s != nullptr ? ofd_get(s->local_idx) : nullptr;
    uint32_t access = ofd != nullptr ? fs_client_status_flags(ofd->client, ofd->ofd_id) & O_ACCMODE : 0;
    if (ofd == nullptr || (need_read && access == O_WRONLY) || (need_write && access == O_RDONLY)) {
        os_unfair_lock_unlock(&vfd_lock);
        return nullptr;
    }
    ofd->refs++;
    *local_idx_out = s->local_idx;
    os_unfair_lock_unlock(&vfd_lock);
    return ofd;
}

static void release_ofd(uint16_t local_idx) {
    vfd_close_work cw = {};
    os_unfair_lock_lock(&vfd_lock);
    ofd_release_locked(local_idx, &cw);
    os_unfair_lock_unlock(&vfd_lock);
    ofd_finish_close(&cw);
}

static fs_io read_vectors(const struct iovec *vectors, int count,
                          fs_io (^get)(void *buffer, size_t size, size_t done)) {
    fs_io total = {};
    for (int i = 0; i < count; ++i) {
        fs_io io = get(vectors[i].iov_base, vectors[i].iov_len, total.done);
        total = (fs_io){.done = total.done + io.done, .error = io.error};
        if (io.done < vectors[i].iov_len) {
            break;
        }
    }
    return total;
}

static fs_io read_at(const vfd_local_ofd *ofd, const struct iovec *vectors, int count, int64_t offset) {
    return read_vectors(vectors, count, ^fs_io(void *buffer, size_t size, size_t done) {
        return fs_client_pread(ofd->client, ofd->ino, ofd->ofd_id, buffer, size, (uint64_t)offset + done);
    });
}

static fs_io read_next(const vfd_local_ofd *ofd, const struct iovec *vectors, int count) {
    _Atomic int64_t *place = fs_client_offset(ofd->client, ofd->ofd_id);
    int64_t offset = atomic_load_explicit(place, memory_order_acquire);
    fs_io io;
    do {
        if (offset == FS_OFFSET_HOST) {
            return read_vectors(vectors, count, ^fs_io(void *buffer, size_t size, size_t) {
                return fs_client_read_host(ofd->client, ofd->ofd_id, buffer, size);
            });
        }
        io = read_at(ofd, vectors, count, offset);
    } while (io.done > 0 && !atomic_compare_exchange_strong_explicit(place, &offset, offset + (int64_t)io.done,
                                                                     memory_order_acq_rel, memory_order_acquire));
    return io;
}

static fs_io write_next(const vfd_local_ofd *ofd, const struct iovec *vectors, int count, size_t size) {
    if ((fs_client_status_flags(ofd->client, ofd->ofd_id) & O_APPEND) != 0) {
        return fs_client_write(ofd->client, ofd->ofd_id, vectors, count);
    }
    _Atomic int64_t *place = fs_client_offset(ofd->client, ofd->ofd_id);
    int64_t offset = atomic_load_explicit(place, memory_order_acquire);
    int64_t end;
    do {
        if (offset == FS_OFFSET_HOST) {
            return fs_client_write(ofd->client, ofd->ofd_id, vectors, count);
        }
        if (__builtin_add_overflow(offset, size, &end)) {
            return (fs_io){.error = -EFBIG};
        }
    } while (!atomic_compare_exchange_weak_explicit(place, &offset, end, memory_order_acq_rel, memory_order_acquire));
    fs_io io = fs_client_pwrite(ofd->client, ofd->ino, ofd->ofd_id, vectors, count, (uint64_t)offset);
    int64_t reached = offset + (int64_t)io.done;
    if (reached != end) {
        atomic_compare_exchange_strong_explicit(place, &end, reached, memory_order_acq_rel, memory_order_relaxed);
    }
    return io;
}

static int seek(const vfd_local_ofd *ofd, int64_t distance, int whence, int64_t *result) {
    _Atomic int64_t *place = fs_client_offset(ofd->client, ofd->ofd_id);
    int64_t offset = atomic_load_explicit(place, memory_order_acquire);
    do {
        if (offset == FS_OFFSET_HOST) {
            return fs_client_seek_host(ofd->client, ofd->ofd_id, distance, whence, result);
        }
        int64_t base = 0;
        int err = 0;
        switch (whence) {
        case SEEK_SET:
            break;
        case SEEK_CUR:
            base = offset;
            break;
        case SEEK_END: {
            apfs_stat stat = {};
            err = fs_client_getattr(ofd->client, ofd->ino, &stat);
            base = (int64_t)stat.size;
            break;
        }
        case SEEK_HOLE:
        case SEEK_DATA: {
            uint64_t found = 0;
            err = distance < 0 ? -EINVAL
                               : fs_client_seek_data_hole(ofd->client, ofd->ino, (uint64_t)distance,
                                                          whence == SEEK_HOLE, &found);
            base = (int64_t)found - distance;
            break;
        }
        default:
            err = -EINVAL;
            break;
        }
        if (err == 0 && __builtin_add_overflow(base, distance, result)) {
            err = -EOVERFLOW;
        }
        if (err != 0) {
            return err;
        }
        if (*result < 0) {
            return -EINVAL;
        }
    } while (*result != offset && !atomic_compare_exchange_weak_explicit(place, &offset, *result, memory_order_acq_rel,
                                                                         memory_order_acquire));
    return 0;
}

// XNU reports what ended a transfer even when a part was done, which the offset tells, unless it was interrupted or
// would have to wait.
static ssize_t io_result(fs_io io) {
    if (io.error != 0 && (io.done == 0 || (io.error != -EINTR && io.error != -EWOULDBLOCK))) {
        return io.error;
    }
    return (ssize_t)io.done;
}

static int vectors_in(const struct iovec *program, struct iovec *vectors, int count, size_t *total) {
    if (copy_bytes(program, vectors, (size_t)count * sizeof(*vectors)).number) {
        return -EFAULT;
    }
    *total = 0;
    for (int i = 0; i < count; ++i) {
        if (vectors[i].iov_len > INT_MAX - *total) {
            return -EINVAL;
        }
        *total += vectors[i].iov_len;
    }
    return 0;
}

ssize_t darwin_vfd_read(int fd, void *buffer, size_t size) {
    return darwin_vfd_readv(fd, &(struct iovec){.iov_base = buffer, .iov_len = size}, 1);
}
DARWIN_ENTRY(darwin_vfd_read)

ssize_t darwin_vfd_write(int fd, const void *buffer, size_t size) {
    return darwin_vfd_writev(fd, &(struct iovec){.iov_base = (void *)buffer, .iov_len = size}, 1);
}
DARWIN_ENTRY(darwin_vfd_write)

ssize_t darwin_vfd_pread(int fd, void *buffer, size_t size, off_t offset) {
    return darwin_vfd_preadv(fd, &(struct iovec){.iov_base = buffer, .iov_len = size}, 1, offset);
}

ssize_t darwin_vfd_pwrite(int fd, const void *buffer, size_t size, off_t offset) {
    return darwin_vfd_pwritev(fd, &(struct iovec){.iov_base = (void *)buffer, .iov_len = size}, 1, offset);
}
DARWIN_ENTRY(darwin_vfd_pwrite)

ssize_t darwin_vfd_readv(int fd, const struct iovec *program, int count) {
    if (count <= 0 || count > IOV_MAX) {
        return -EINVAL;
    }
    struct iovec vectors[count];
    size_t size;
    int error = vectors_in(program, vectors, count, &size);
    if (error) {
        return error;
    }
    uint16_t local_idx = 0;
    const vfd_local_ofd *ofd = acquire_ofd(fd, true, false, &local_idx);
    if (ofd == nullptr) {
        return -EBADF;
    }
    fs_io io = read_next(ofd, vectors, count);
    release_ofd(local_idx);
    return io_result(io);
}

ssize_t darwin_vfd_writev(int fd, const struct iovec *program, int count) {
    if (count <= 0 || count > IOV_MAX) {
        return -EINVAL;
    }
    struct iovec vectors[count];
    size_t size;
    int error = vectors_in(program, vectors, count, &size);
    if (error) {
        return error;
    }
    uint16_t local_idx = 0;
    const vfd_local_ofd *ofd = acquire_ofd(fd, false, true, &local_idx);
    if (ofd == nullptr) {
        return -EBADF;
    }
    fs_io io = write_next(ofd, vectors, count, size);
    release_ofd(local_idx);
    return io_result(io);
}
DARWIN_ENTRY(darwin_vfd_writev)

ssize_t darwin_vfd_preadv(int fd, const struct iovec *program, int count, off_t offset) {
    if (count <= 0 || count > IOV_MAX || offset < 0) {
        return -EINVAL;
    }
    struct iovec vectors[count];
    size_t size;
    int error = vectors_in(program, vectors, count, &size);
    if (error) {
        return error;
    }
    uint16_t local_idx = 0;
    const vfd_local_ofd *ofd = acquire_ofd(fd, true, false, &local_idx);
    if (ofd == nullptr) {
        return -EBADF;
    }
    fs_io io = read_at(ofd, vectors, count, offset);
    release_ofd(local_idx);
    return io_result(io);
}

ssize_t darwin_vfd_pwritev(int fd, const struct iovec *program, int count, off_t offset) {
    if (count <= 0 || count > IOV_MAX || offset < 0) {
        return -EINVAL;
    }
    struct iovec vectors[count];
    size_t size;
    int error = vectors_in(program, vectors, count, &size);
    if (error) {
        return error;
    }
    uint16_t local_idx = 0;
    const vfd_local_ofd *ofd = acquire_ofd(fd, false, true, &local_idx);
    if (ofd == nullptr) {
        return -EBADF;
    }
    fs_io io = fs_client_pwrite(ofd->client, ofd->ino, ofd->ofd_id, vectors, count, (uint64_t)offset);
    release_ofd(local_idx);
    return io_result(io);
}

off_t darwin_vfd_lseek(int fd, off_t offset, int whence) {
    uint16_t local_idx = 0;
    const vfd_local_ofd *ofd = acquire_ofd(fd, false, false, &local_idx);
    if (ofd == nullptr) {
        return -EBADF;
    }
    const fs_client *client = ofd->client;
    apfs_ino_t ino = ofd->ino;
    int64_t result = 0;
    int err = seek(ofd, offset, whence, &result);
    release_ofd(local_idx);
    if (err != 0) {
        return err;
    }
    darwin_kqueue_moved(client, ino);
    return result;
}
DARWIN_ENTRY(darwin_vfd_lseek)

int darwin_vfd_ftruncate(int fd, off_t length) {
    if (length < 0) {
        return -EINVAL;
    }
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = acquire_ofd(fd, false, true, &local_idx);
    if (ofd == nullptr) {
        return -EBADF;
    }
    apfs_stat stat;
    int err = fs_client_getattr(ofd->client, ofd->ino, &stat);
    if (err == 0 && (stat.bsd_flags & (UF_APPEND | SF_APPEND)) != 0) {
        err = -EPERM;
    }
    err = err ?: fs_client_truncate(ofd->client, ofd->ino, (uint64_t)length);
    release_ofd(local_idx);
    return err;
}

static int punch_hole(int fd, const fpunchhole_t *hole) {
    if (hole->fp_flags != 0 || hole->reserved != 0 || hole->fp_offset < 0 || hole->fp_length < 0 ||
        hole->fp_offset > INT64_MAX - hole->fp_length || hole->fp_offset % APFS_BLOCK_SIZE != 0 ||
        hole->fp_length % APFS_BLOCK_SIZE != 0) {
        return -EINVAL;
    }
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = acquire_ofd(fd, false, true, &local_idx);
    if (ofd == nullptr) {
        // Unlike for a write.
        return darwin_vfd_is_virtual(fd) ? -EPERM : -EBADF;
    }
    int err = hole->fp_length == 0 ? 0
                                   : fs_client_punch_hole(ofd->client, ofd->ino, (uint64_t)hole->fp_offset,
                                                          (uint64_t)(hole->fp_offset + hole->fp_length));
    release_ofd(local_idx);
    return err;
}

// The image allocates blocks as they are written, so this only answers for the space that there is.
static int preallocate(int fd, fstore_t *store) {
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = acquire_ofd(fd, false, true, &local_idx);
    if (ofd == nullptr) {
        return -EBADF;
    }
    fs_client *client = ofd->client;
    release_ofd(local_idx);
    store->fst_bytesalloc = 0;
    if ((store->fst_posmode != F_PEOFPOSMODE && store->fst_posmode != F_VOLPOSMODE) || store->fst_offset != 0 ||
        store->fst_length < 0) {
        return -EINVAL;
    }
    apfs_statfs_info info = {};
    int err = fs_client_statfs(client, &info);
    if (err == 0 && (uint64_t)store->fst_length > info.free_blocks * info.block_size) {
        err = -ENOSPC;
    }
    if (err != 0) {
        return err;
    }
    store->fst_bytesalloc = store->fst_length;
    return 0;
}

// As APFS does, which does not tell where the blocks are.
static int device_offset(int fd, struct log2phys *place, bool extended) {
    struct stat info;
    int error = darwin_vfd_fstat(fd, &info);
    if (error) {
        return error;
    }
    if (extended && place->l2p_devoffset >= info.st_size) {
        return -ERANGE;
    }
    place->l2p_flags = 0;
    place->l2p_devoffset = -1;
    return 0;
}

int darwin_vfd_sync_volume(int fd, bool full_sync) {
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = acquire_ofd(fd, false, false, &local_idx);
    if (ofd == nullptr) {
        return -EBADF;
    }
    int err = fs_client_sync(ofd->client, full_sync);
    release_ofd(local_idx);
    return err;
}

int darwin_vfd_fsync(int fd, bool full_sync) {
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = acquire_ofd(fd, false, false, &local_idx);
    if (ofd == nullptr) {
        return -EBADF;
    }
    int err = fs_client_fsync(ofd->client, ofd->ino, full_sync);
    release_ofd(local_idx);
    return err;
}
DARWIN_ENTRY(darwin_vfd_fsync)

int darwin_vfd_remaining(int fd, int64_t *count_out) {
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = acquire_ofd(fd, false, false, &local_idx);
    if (ofd == nullptr) {
        return -EBADF;
    }
    apfs_stat st = {};
    int64_t offset = 0;
    int err = seek(ofd, 0, SEEK_CUR, &offset) ?: fs_client_getattr(ofd->client, ofd->ino, &st);
    release_ofd(local_idx);
    if (err != 0) {
        return err;
    }
    *count_out = (int64_t)st.size - offset;
    return 0;
}

// MARK: - Locks

int darwin_vfd_flock(int fd, int operation) {
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = acquire_ofd(fd, false, false, &local_idx);
    if (ofd == nullptr) {
        return -EBADF;
    }
    int err = -EBADF;
    if ((operation & LOCK_UN) != 0) {
        err = fs_client_unlock(ofd->client, ofd->ofd_id, FS_LOCK_FLOCK, 0, INT64_MAX);
    } else if ((operation & (LOCK_SH | LOCK_EX)) != 0) {
        err = fs_client_lock(ofd->client, ofd->ofd_id, FS_LOCK_FLOCK, (operation & LOCK_EX) != 0, 0, INT64_MAX,
                             (operation & LOCK_NB) == 0 ? FS_LOCK_WAIT_FOREVER : FS_LOCK_NO_WAIT);
    }
    release_ofd(local_idx);
    return err;
}

// Both ends of the result are part of the range.
static int lock_range(const vfd_local_ofd *ofd, const struct flock *request, int64_t *start, int64_t *end) {
    int64_t base = 0;
    int err = 0;
    if (request->l_whence == SEEK_CUR) {
        err = seek(ofd, 0, SEEK_CUR, &base);
    } else if (request->l_whence == SEEK_END) {
        apfs_stat st = {};
        err = fs_client_getattr(ofd->client, ofd->ino, &st);
        base = (int64_t)st.size;
    } else if (request->l_whence != SEEK_SET) {
        err = -EINVAL;
    }
    if (err != 0) {
        return err;
    }
    int64_t length = request->l_len;
    if (__builtin_add_overflow(base, request->l_start, start)) {
        return -EOVERFLOW;
    }
    if (length == 0) {
        *end = INT64_MAX;
    } else if (length < 0) {
        *end = *start - 1;
        *start += length;
    } else if (__builtin_add_overflow(*start, length - 1, end)) {
        return -EOVERFLOW;
    }
    return *start < 0 ? -EINVAL : 0;
}

static int control_lock(int fd, int command, struct flock *request, uint64_t timeout) {
    bool query = command == F_GETLK || command == F_OFD_GETLK;
    bool of_process = command == F_GETLK || command == F_SETLK || command == F_SETLKW || command == F_SETLKWTIMEOUT;
    fs_lock_kind kind = of_process ? FS_LOCK_PROCESS : FS_LOCK_OPEN_FILE;
    bool exclusive = request->l_type == F_WRLCK;
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd =
        acquire_ofd(fd, !query && request->l_type == F_RDLCK, !query && request->l_type == F_WRLCK, &local_idx);
    if (ofd == nullptr) {
        return -EBADF;
    }
    int64_t start, end;
    int err = request->l_type == F_UNLCK || request->l_type == F_RDLCK || exclusive
                  ? lock_range(ofd, request, &start, &end)
                  : -EINVAL;
    if (err == 0 && query) {
        fs_lock conflict = {};
        if (request->l_type != F_UNLCK) {
            err = fs_client_lock_query(ofd->client, ofd->ofd_id, kind, exclusive, start, end, &conflict);
        }
        if (err == 0 && conflict.ino == 0) {
            request->l_type = F_UNLCK;
        } else if (err == 0) {
            *request = (struct flock){
                .l_start = conflict.start,
                .l_len = conflict.end == INT64_MAX ? 0 : conflict.end - conflict.start + 1,
                .l_pid = conflict.owner.kind == FS_LOCK_PROCESS ? (pid_t)conflict.owner.id : -1,
                .l_type = conflict.exclusive ? F_WRLCK : F_RDLCK,
                .l_whence = SEEK_SET,
            };
        }
    } else if (err == 0 && request->l_type == F_UNLCK) {
        err = fs_client_unlock(ofd->client, ofd->ofd_id, kind, start, end);
    } else if (err == 0) {
        if (of_process) {
            process_locks = true;
        }
        err = fs_client_lock(ofd->client, ofd->ofd_id, kind, exclusive, start, end, timeout);
    }
    release_ofd(local_idx);
    return err;
}

static int vfd_fcntl_lock(int fd, int command, struct flock *argument, uint64_t timeout) {
    struct flock request;
    if (copy_bytes(argument, &request, sizeof(request)).number) {
        return -EFAULT;
    }
    int error = control_lock(fd, command, &request, timeout);
    bool query = command == F_GETLK || command == F_OFD_GETLK;
    return error ?: (query && copy_bytes(&request, argument, sizeof(request)).number ? -EFAULT : 0);
}

int darwin_vfd_fstat(int fd, struct stat *info) {
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = acquire_ofd(fd, false, false, &local_idx);
    if (ofd == nullptr) {
        return -EBADF;
    }
    fs_client *client = ofd->client;
    apfs_ino_t ino = ofd->ino;
    dev_t device = ofd->device;
    apfs_stat st = {};
    int err = fs_client_getattr(client, ino, &st);
    if (err == 0 && device == 0) {
        darwin_mounts *mounts = darwin_mounts_acquire(&darwin_runtime);
        char guest[DARWIN_PATH_MAX];
        bool removed;
        if (path_in_container(mounts, client, ino, S_ISDIR(st.mode), guest, &removed) == 0) {
            const darwin_mount *mount = darwin_mount_covering(mounts, guest);
            device = mount != nullptr ? mount->device : 0;
        }
        darwin_mounts_release(mounts);
        if (device == 0) {
            device = fs_client_device(client);
        }
        os_unfair_lock_lock(&vfd_lock);
        ofd->device = device;
        os_unfair_lock_unlock(&vfd_lock);
    }
    release_ofd(local_idx);
    if (err != 0) {
        return err;
    }
    struct stat found;
    darwin_image_stat(&st, device, &found);
    return copy_bytes(&found, info, sizeof(found)).number ? -EFAULT : 0;
}
DARWIN_ENTRY(darwin_vfd_fstat)

int darwin_vfd_get_path(const darwin_vfd_file *file, char guest[DARWIN_PATH_MAX]) {
    darwin_mounts *mounts = darwin_mounts_acquire(&darwin_runtime);
    bool removed;
    int err = path_in_container(mounts, file->client, file->ino, false, guest, &removed);
    darwin_mounts_release(mounts);
    if (err != 0) {
        return err;
    }
    darwin_root_strip(guest);
    return 0;
}

int darwin_vfd_fcntl(int fd, int command, intptr_t argument) {
    switch (command) {
    case F_DUPFD:
        return darwin_fd_duplicate(fd, (int)argument, 0);
    case F_DUPFD_CLOEXEC:
        return darwin_fd_duplicate(fd, (int)argument, FD_CLOEXEC);
    case F_DUPFD_CLOFORK:
        return darwin_fd_duplicate(fd, (int)argument, FD_CLOFORK);
    case F_GETFD:
        return darwin_vfd_get_fd_flags(fd);
    case F_SETFD:
        return darwin_vfd_set_fd_flags(fd, (int)argument);
    case F_GETFL:
        return darwin_vfd_get_status_flags(fd);
    case F_SETFL: {
        uint16_t local_idx = 0;
        vfd_local_ofd *ofd = acquire_ofd(fd, false, false, &local_idx);
        if (ofd == nullptr) {
            return -EBADF;
        }
        int err = fs_client_setfl(ofd->client, ofd->ofd_id, (uint32_t)argument);
        release_ofd(local_idx);
        return err;
    }
    case F_GETPATH:
    case F_GETPATH_MTMINFO:
    case F_GETPATH_NOFIRMLINK: {
        darwin_vfd_file file;
        if (!darwin_vfd_get_file(fd, &file)) {
            return -EBADF;
        }
        char path[DARWIN_PATH_MAX];
        int error = darwin_vfd_get_path(&file, path);
        return error ?: (copy_bytes(path, (char *)argument, strlen(path) + 1).number ? -EFAULT : 0);
    }
    case F_FULLFSYNC:
        return darwin_vfd_fsync(fd, true);
    case F_BARRIERFSYNC:
        return darwin_vfd_fsync(fd, false);
    // Advice about caches and disks that the image does not have, and signals that a file never sends.
    case F_NOCACHE:
    case F_NOCACHE_EXT:
    case F_NODIRECT:
    case F_RDAHEAD:
    case F_GLOBAL_NOCACHE:
    case F_FLUSH_DATA:
    case F_SINGLE_WRITER:
    case F_SPECULATIVE_READ:
    case F_RDADVISEV:
    case F_SETNOSIGPIPE:
    case F_GETNOSIGPIPE:
        return 0;
    case F_RDADVISE: {
        struct radvisory advice;
        if (copy_bytes((const void *)argument, &advice, sizeof(advice)).number) {
            return -EFAULT;
        }
        if (advice.ra_offset < 0 || advice.ra_count < 0) {
            return -EINVAL;
        }
        return 0;
    }
    case F_PREALLOCATE: {
        fstore_t store;
        if (copy_bytes((const void *)argument, &store, sizeof(store)).number) {
            return -EFAULT;
        }
        int result = preallocate(fd, &store);
        return copy_bytes(&store, (void *)argument, sizeof(store)).number ? -EFAULT : result;
    }
    case F_PUNCHHOLE: {
        fpunchhole_t hole;
        return copy_bytes((const void *)argument, &hole, sizeof(hole)).number ? -EFAULT : punch_hole(fd, &hole);
    }
    case F_LOG2PHYS:
    case F_LOG2PHYS_EXT: {
        struct log2phys place = {};
        bool extended = command == F_LOG2PHYS_EXT;
        if (extended && copy_bytes((const void *)argument, &place, sizeof(place)).number) {
            return -EFAULT;
        }
        int error = device_offset(fd, &place, extended);
        return error ?: (copy_bytes(&place, (void *)argument, sizeof(place)).number ? -EFAULT : 0);
    }
    case F_GETPROTECTIONCLASS: {
        // See ATTR_CMN_DATA_PROTECT_FLAGS.
        struct stat info;
        return darwin_vfd_fstat(fd, &info) ?: (S_ISREG(info.st_mode) ? 3 : 0);
    }
    case F_SETPROTECTIONCLASS:
        // The host protects the image as a whole.
        return 0;
    case F_SETSIZE: {
        off_t size;
        if (copy_bytes((const void *)argument, &size, sizeof(size)).number) {
            return -EFAULT;
        }
        if (darwin_cred_current()->uid != 0) {
            return -EACCES;
        }
        return darwin_vfd_ftruncate(fd, size);
    }
    case F_GETLK:
    case F_SETLK:
    case F_OFD_GETLK:
    case F_OFD_SETLK:
        return vfd_fcntl_lock(fd, command, (struct flock *)argument, FS_LOCK_NO_WAIT);
    case F_SETLKW:
    case F_OFD_SETLKW:
        return vfd_fcntl_lock(fd, command, (struct flock *)argument, FS_LOCK_WAIT_FOREVER);
    case F_SETLKWTIMEOUT:
    case F_OFD_SETLKWTIMEOUT: {
        struct flocktimeout request;
        if (copy_bytes((const void *)argument, &request, sizeof(request)).number) {
            return -EFAULT;
        }
        const struct timespec *limit = &request.timeout;
        uint64_t timeout;
        if (limit->tv_sec < 0 || (limit->tv_sec == 0 && limit->tv_nsec <= 0) ||
            __builtin_mul_overflow((uint64_t)limit->tv_sec, NSEC_PER_SEC, &timeout) ||
            __builtin_add_overflow(timeout, (uint64_t)limit->tv_nsec, &timeout)) {
            timeout = FS_LOCK_WAIT_FOREVER;
        }
        return control_lock(fd, command, &request.fl, timeout);
    }
    case F_TRANSFEREXTENTS:
    case F_GETCODEDIR:
    case F_FINDSIGS:
        return -ENOTSUP;
    default:
        return command < 0 ? -EINVAL : -ENOTTY;
    }
}
DARWIN_ENTRY(darwin_vfd_fcntl)

int darwin_vfd_control(int fd, unsigned long request, void *argument) {
    switch (request) {
    case FIOCLEX:
    case FIONCLEX: {
        int flags = darwin_vfd_get_fd_flags(fd);
        if (flags < 0) {
            return flags;
        }
        flags = request == FIOCLEX ? (flags | FD_CLOEXEC) : (flags & ~FD_CLOEXEC);
        return darwin_vfd_set_fd_flags(fd, flags);
    }
    case FIONBIO: {
        int nonblock = *(const int *)argument;
        int fl = darwin_vfd_get_status_flags(fd);
        if (fl < 0) {
            return fl;
        }
        return darwin_vfd_fcntl(fd, F_SETFL, nonblock ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
    }
    case FIONREAD: {
        int64_t remaining;
        int error = darwin_vfd_remaining(fd, &remaining);
        if (error) {
            return error;
        }
        *(int *)argument = (int)MIN(MAX(remaining, 0), INT_MAX);
        return 0;
    }
    default:
        return -ENOTTY;
    }
}

// MARK: - Directories (__getdirentries64)

static size_t pack_dirent(char *dst, size_t remaining, uint64_t ino, uint64_t seekoff, uint8_t dtype, const char *name,
                          size_t name_len) {
    size_t reclen = (offsetof(struct dirent, d_name) + name_len + 1 + 7u) & ~7u;
    if (reclen > remaining) {
        return 0;
    }
    struct dirent *de = (struct dirent *)dst;
    memset(de, 0, reclen);
    de->d_ino = ino;
    de->d_seekoff = seekoff;
    de->d_reclen = (uint16_t)reclen;
    de->d_namlen = (uint16_t)name_len;
    de->d_type = dtype;
    memcpy(de->d_name, name, name_len);
    de->d_name[name_len] = '\0';
    return reclen;
}

enum : uint64_t { VFD_DIR_EOF = (uint64_t)INT64_MAX };

typedef struct {
    char *buffer;
    size_t size;
    size_t used;
    uint64_t cookie;
    struct dirent *last_de;
    bool full;
    bool emitted_any;
} vfd_dirent_pack_ctx;

static bool vfd_dirent_pack_emit(void *vctx, apfs_ino_t ino, uint64_t next_cookie, uint8_t dtype, const char *name,
                                 uint16_t name_len) {
    vfd_dirent_pack_ctx *c = vctx;
    uint64_t entry_next = (next_cookie == UINT64_MAX || next_cookie >= VFD_DIR_EOF - 2) ? VFD_DIR_EOF : next_cookie + 2;
    size_t n = pack_dirent(c->buffer + c->used, c->size - c->used, ino, entry_next, dtype, name, name_len);
    if (n == 0) {
        c->full = true;
        return false;
    }
    c->last_de = (struct dirent *)(c->buffer + c->used);
    c->used += n;
    c->cookie = entry_next;
    c->emitted_any = true;
    return entry_next != VFD_DIR_EOF;
}

// Returns the size of the entries from `offset` on, or a negative error code.
static ssize_t read_entries(const vfd_local_ofd *ofd, int64_t offset, char *buffer, size_t size, int64_t *next) {
    *next = offset;
    if ((uint64_t)offset == VFD_DIR_EOF) {
        return 0;
    }
    vfd_dirent_pack_ctx pctx = {
        .buffer = buffer,
        .size = size,
        .used = 0,
        .cookie = (uint64_t)offset,
    };
    if (pctx.cookie == 0) {
        size_t n = pack_dirent(buffer + pctx.used, size - pctx.used, ofd->ino, 1, DT_DIR, ".", 1);
        if (n == 0) {
            return -EINVAL;
        }
        pctx.last_de = (struct dirent *)(buffer + pctx.used);
        pctx.used += n;
        pctx.cookie = 1;
    }
    if (pctx.cookie == 1) {
        apfs_stat st = {};
        apfs_ino_t parent = ofd->ino;
        if (fs_client_getattr(ofd->client, ofd->ino, &st) == 0 && st.parent_ino != 0) {
            parent = st.parent_ino;
        }
        size_t n = pack_dirent(buffer + pctx.used, size - pctx.used, parent, 2, DT_DIR, "..", 2);
        if (n == 0) {
            *next = (int64_t)pctx.cookie;
            return pctx.used > 0 ? (ssize_t)pctx.used : -EINVAL;
        }
        pctx.last_de = (struct dirent *)(buffer + pctx.used);
        pctx.used += n;
        pctx.cookie = 2;
    }

    uint64_t volume_cookie = pctx.cookie - 2;
    const size_t min_reclen = (offsetof(struct dirent, d_name) + 2 + 7u) & ~7u;
    while (pctx.used < size) {
        size_t avail = size - pctx.used;
        if (pctx.used > 0 && avail < min_reclen) {
            break;
        }
        size_t want = MAX(avail / min_reclen, 1);
        pctx.full = false;
        pctx.emitted_any = false;
        uint64_t next_cookie = volume_cookie;
        bool eof = false;
        int err = fs_client_readdir_iter(ofd->client, ofd->ino, &next_cookie, want, vfd_dirent_pack_emit, &pctx, &eof);
        if (err != 0) {
            if (pctx.used > 0) {
                break;
            }
            return err;
        }
        if (!pctx.full && eof) {
            pctx.cookie = VFD_DIR_EOF;
            if (pctx.last_de != nullptr) {
                pctx.last_de->d_seekoff = VFD_DIR_EOF;
            }
            break;
        }
        if (pctx.full) {
            if (pctx.used == 0) {
                return -EINVAL;
            }
            break;
        }
        if (!pctx.emitted_any) {
            pctx.cookie = VFD_DIR_EOF;
            break;
        }
        if (pctx.cookie == VFD_DIR_EOF) {
            break;
        }
        volume_cookie = next_cookie;
    }
    *next = (int64_t)pctx.cookie;
    return (ssize_t)pctx.used;
}

ssize_t darwin_vfd_getdirentries(int fd, char *buffer, size_t size, off_t *base) {
    uint16_t local_idx = 0;
    const vfd_local_ofd *ofd = acquire_ofd(fd, true, false, &local_idx);
    if (ofd == nullptr) {
        return -EBADF;
    }
    _Atomic int64_t *place = fs_client_offset(ofd->client, ofd->ofd_id);
    int64_t offset = atomic_load_explicit(place, memory_order_acquire);
    int64_t next;
    ssize_t n;
    do {
        n = read_entries(ofd, offset, buffer, size, &next);
    } while (
        n >= 0 && next != offset &&
        !atomic_compare_exchange_strong_explicit(place, &offset, next, memory_order_acq_rel, memory_order_acquire));
    release_ofd(local_idx);
    if (n >= 0 && base) {
        *base = offset;
    }
    return n;
}
DARWIN_ENTRY(darwin_vfd_getdirentries)

// MARK: - Virtual CWD

int darwin_vfd_set_cwd(const darwin_vfd_file *file, bool thread, int fd) {
    int dup_err = file->client ? fs_client_dup_ofd(file->client, file->ofd_id) : 0;
    if (dup_err != 0) {
        return dup_err;
    }
    os_unfair_lock_lock(&vfd_lock);
    darwin_vfd_file *cwd = &cwd_file;
    char *resource = cwd_resource;
    if (thread) {
        vfd_thread_cwd *tc = thread_cwd_find_locked(darwin_thread_storage(), true);
        cwd = tc ? &tc->file : nullptr;
        resource = tc ? tc->resource : nullptr;
    }
    darwin_vfd_file old = cwd ? *cwd : *file;
    if (cwd) {
        *cwd = *file;
        if (fd < 0 || !darwin_resource_path(fd, resource)) {
            resource[0] = '\0';
        }
    }
    os_unfair_lock_unlock(&vfd_lock);
    if (old.client != nullptr) {
        fs_client_close(old.client, old.ofd_id);
    }
    if (!cwd) {
        return -ENOMEM;
    }
    return 0;
}
DARWIN_ENTRY(darwin_vfd_set_cwd)

void darwin_vfd_clear_cwd(bool thread) {
    darwin_vfd_file old = {};
    os_unfair_lock_lock(&vfd_lock);
    if (thread) {
        vfd_thread_cwd *tc = thread_cwd_active ? thread_cwd_find_locked(darwin_thread_storage(), false) : nullptr;
        if (tc) {
            old = tc->file;
            *tc = (vfd_thread_cwd){};
            --thread_cwd_active;
        }
    } else {
        old = cwd_file;
        cwd_file = (darwin_vfd_file){};
        cwd_resource[0] = '\0';
    }
    os_unfair_lock_unlock(&vfd_lock);
    if (old.client != nullptr) {
        fs_client_close(old.client, old.ofd_id);
    }
}
DARWIN_ENTRY(darwin_vfd_clear_cwd)

bool darwin_vfd_hand_over_cwd(void) {
    os_unfair_lock_lock(&vfd_lock);
    vfd_thread_cwd *own = thread_cwd_active ? thread_cwd_find_locked(darwin_thread_storage(), false) : nullptr;
    darwin_vfd_file old = {};
    if (own) {
        old = cwd_file;
        cwd_file = own->file;
        strlcpy(cwd_resource, own->resource, sizeof(cwd_resource));
        *own = (vfd_thread_cwd){};
        --thread_cwd_active;
    }
    os_unfair_lock_unlock(&vfd_lock);
    if (old.client != nullptr) {
        fs_client_close(old.client, old.ofd_id);
    }
    return own != nullptr;
}

int darwin_vfd_getcwd(char *buffer, size_t size) {
    darwin_vfd_file file;
    if (!darwin_vfd_get_cwd(&file)) {
        return 1;
    }
    char guest[DARWIN_PATH_MAX];
    darwin_mounts *mounts = darwin_mounts_acquire(&darwin_runtime);
    bool removed;
    int err = path_in_container(mounts, file.client, file.ino, true, guest, &removed);
    darwin_mounts_release(mounts);
    if (err || removed) {
        return -ENOENT;
    }
    darwin_root_strip(guest);
    size_t length = strlen(guest) + 1;
    if (size < length) {
        return -ERANGE;
    }
    memcpy(buffer, guest, length);
    return 0;
}

// MARK: - Poll / Select Helpers

short darwin_vfd_poll_events(int fd, short events) {
    if (!darwin_vfd_is_virtual(fd)) {
        return 0;
    }
    return (short)(events & (POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM));
}

// MARK: - Transfer / Inheritance (fork, posix_spawn, execve, LOOP_REPLACE)

typedef struct {
    fs_client *client;
    fs_inherited_fd entry;
} vfd_transfer_file;

// Adds an open file to what a program hands over, over all volumes. Returns false for a file that the kernel knows.
static bool transfer_add_locked(int fd, int target, uint8_t fd_flags, vfd_transfer_file *item) {
    darwin_vfd_file file;
    if (!file_locked(fd, &file)) {
        return false;
    }
    *item = (vfd_transfer_file){
        .client = file.client,
        .entry = {.fd = target, .ofd_id = file.ofd_id, .fd_flags = fd_flags},
    };
    return true;
}

static int transfer_prepare_locked(fs_transfer_kind kind, const darwin_vfd_file *cwd, const vfd_transfer_file *files,
                                   uint32_t count, fs_transfer_ref *transfer) {
    fs_inherited_fd *selected;
    HOST_CALL((selected = count > 0 ? runtime_malloc(count * sizeof(*selected)) : nullptr) ? 0 : -1);
    if (count > 0 && selected == nullptr) {
        return ENOMEM;
    }
    int err = 0;
    fs_client *client = nullptr;
    while (err == 0 && (client = fs_client_next(client)) != nullptr) {
        uint32_t used = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (files[i].client == client) {
                selected[used++] = files[i].entry;
            }
        }
        uint32_t cwd_ofd = cwd->client == client ? cwd->ofd_id : 0;
        // A volume in use can have leases or locks to hand over.
        if (used > 0 || cwd_ofd != 0 || (kind != FS_TRANSFER_SPAWN && fs_client_ready(client))) {
            err = fs_client_transfer_prepare(client, kind, cwd_ofd, selected, used, transfer);
        }
    }
    HOST_CALL((runtime_free(selected), 0));
    if (err != 0) {
        fs_transfer_abort(*transfer);
        *transfer = (fs_transfer_ref){};
    }
    return -err;
}

int darwin_vfd_export_transfer(bool for_fork, fs_transfer_ref *transfer) {
    *transfer = (fs_transfer_ref){};
    uint8_t excluded = for_fork ? FD_CLOFORK : FD_CLOEXEC;
    os_unfair_lock_lock(&vfd_lock);
    darwin_vfd_file cwd = cwd_locked();
    size_t capacity = (size_t)(vfd_high + 1);
    vfd_transfer_file *files;
    HOST_CALL((files = capacity > 0 ? runtime_malloc(capacity * sizeof(*files)) : nullptr) ? 0 : -1);
    int err = capacity > 0 && files == nullptr ? ENOMEM : 0;
    uint32_t count = 0;
    for (int fd = 0; err == 0 && fd <= vfd_high; ++fd) {
        const vfd_slot *s = slot_get(fd);
        uint8_t flags = s != nullptr ? s->flags & (FD_CLOEXEC | FD_CLOFORK) : 0;
        if ((flags & excluded) == 0 && transfer_add_locked(fd, fd, flags, &files[count])) {
            ++count;
        }
    }
    err =
        err ?: transfer_prepare_locked(for_fork ? FS_TRANSFER_FORK : FS_TRANSFER_REPLACE, &cwd, files, count, transfer);
    os_unfair_lock_unlock(&vfd_lock);
    HOST_CALL((runtime_free(files), 0));
    return err;
}
DARWIN_ENTRY(darwin_vfd_export_transfer)

int darwin_vfd_export_spawn(const darwin_spawn_files *files, short flags, fs_transfer_ref *transfer) {
    *transfer = (fs_transfer_ref){};
    vfd_transfer_file *passed;
    HOST_CALL((passed = files->file_count > 0 ? runtime_malloc(files->file_count * sizeof(*passed)) : nullptr) ? 0
                                                                                                               : -1);
    int err = files->file_count > 0 && passed == nullptr ? ENOMEM : 0;
    uint32_t count = 0;
    os_unfair_lock_lock(&vfd_lock);
    darwin_vfd_file cwd = {};
    if (files->dirfd == AT_FDCWD) {
        cwd = cwd_locked();
    } else {
        file_locked(files->dirfd, &cwd);
    }
    for (size_t i = 0; err == 0 && i < files->file_count; ++i) {
        const darwin_spawn_file *f = &files->files[i];
        if (darwin_spawn_file_passes(f, flags) &&
            transfer_add_locked(f->source, f->target, f->close_on_fork ? FD_CLOFORK : 0, &passed[count])) {
            ++count;
        }
    }
    err = err
              ?: transfer_prepare_locked(flags & POSIX_SPAWN_SETEXEC ? FS_TRANSFER_REPLACE : FS_TRANSFER_SPAWN, &cwd,
                                         passed, count, transfer);
    os_unfair_lock_unlock(&vfd_lock);
    HOST_CALL((runtime_free(passed), 0));
    return err;
}
DARWIN_ENTRY(darwin_vfd_export_spawn)

int darwin_vfd_import(pid_t pid, fs_transfer_ref transfer) {
    os_unfair_lock_lock(&vfd_lock);
    path_cache_clear_locked();
    os_unfair_lock_unlock(&vfd_lock);
    return -fs_clients_begin(
        pid, transfer, ^(fs_client *client, const fs_session_header *header, const fs_inherited_fd *fds) {
            if (header->locks) {
                process_locks = true;
            }
            darwin_vfd_file file = {.client = client, .ofd_id = header->cwd_ofd};
            if (file.ofd_id != 0) {
                file.ino = fs_client_ofd_ino(client, file.ofd_id);
                os_unfair_lock_lock(&vfd_lock);
                cwd_file = file;
                os_unfair_lock_unlock(&vfd_lock);
            }
            for (uint32_t i = 0; i < header->fd_count; ++i) {
                file = (darwin_vfd_file){
                    .client = client, .ino = fs_client_ofd_ino(client, fds[i].ofd_id), .ofd_id = fds[i].ofd_id};
                int fd = fds[i].fd;
                darwin_fd_claim(fd);
                darwin_resource_restore(fd, ^{
                    return darwin_vfd_install_at(fd, &file, (fds[i].fd_flags & FD_CLOEXEC) != 0,
                                                 (fds[i].fd_flags & FD_CLOFORK) != 0);
                });
            }
        });
}
DARWIN_ENTRY(darwin_vfd_import)

struct darwin_vfd_saved {
    darwin_vfd_file cwd;
    char resource[DARWIN_PATH_MAX];
    bool process_locks;
    uint32_t count;

    struct {
        int fd;
        darwin_vfd_file file;
        uint16_t orig_local_idx;
        uint8_t fd_flags;
    } items[];
};

darwin_vfd_saved *darwin_vfd_save_for_replace(void) {
    drain_all();
    null_close();
    os_unfair_lock_lock(&vfd_lock);
    uint32_t count = 0;
    for (int fd = 0; fd <= vfd_high; ++fd) {
        const vfd_slot *s = slot_virtual_locked(fd);
        if (s != nullptr && (s->flags & FD_CLOEXEC) == 0) {
            ++count;
        }
    }
    darwin_vfd_saved *saved;
    HOST_CALL((saved = process_calloc(1, sizeof(*saved) + count * sizeof(saved->items[0]))) ? 0 : -1);
    if (!saved) {
        os_unfair_lock_unlock(&vfd_lock);
        return nullptr;
    }
    saved->process_locks = process_locks;
    saved->cwd = cwd_file;
    strlcpy(saved->resource, cwd_resource, sizeof(saved->resource));
    cwd_file = (darwin_vfd_file){};
    cwd_resource[0] = '\0';
    uint32_t pos = 0;
    for (int fd = 0; fd <= vfd_high; ++fd) {
        const vfd_slot *s = slot_virtual_locked(fd);
        if (s != nullptr && (s->flags & FD_CLOEXEC) == 0) {
            vfd_local_ofd *ofd = ofd_get(s->local_idx);
            saved->items[pos++] = (typeof(saved->items[0])){
                .fd = fd,
                .file = {.client = ofd ? ofd->client : nullptr,
                         .ino = ofd ? ofd->ino : 0,
                         .ofd_id = s->ofd_id,
                         .device = ofd ? ofd->device : 0},
                .orig_local_idx = s->local_idx,
                .fd_flags = (uint8_t)(s->flags & FD_CLOFORK),
            };
        }
    }
    for (uint32_t i = 0; i < pos; ++i) {
        vfd_slot *s = slot_get(saved->items[i].fd);
        if (s) {
            vfd_local_ofd *ofd = ofd_get(s->local_idx);
            if (ofd) {
                ofd->in_use = false;
            }
            *s = (vfd_slot){};
        }
    }
    saved->count = pos;
    os_unfair_lock_unlock(&vfd_lock);
    return saved;
}
DARWIN_ENTRY(darwin_vfd_save_for_replace)

void darwin_vfd_restore_after_replace(darwin_vfd_saved *saved) {
    if (!saved) {
        return;
    }
    darwin_host_paths_reset();
    os_unfair_lock_lock(&vfd_lock);
    path_cache_clear_locked();
    process_locks = saved->process_locks;
    cwd_file = saved->cwd;
    strlcpy(cwd_resource, saved->resource, sizeof(cwd_resource));
    // The kernel still has the numbers, of which some can be above a limit that the program lowered.
    for (uint32_t i = 0; i < saved->count; ++i) {
        const typeof(saved->items[0]) *item = &saved->items[i];
        uint16_t local_idx = 0;
        for (uint32_t j = 0; local_idx == 0 && j < i; ++j) {
            if (saved->items[j].orig_local_idx == item->orig_local_idx) {
                local_idx = slot_get(saved->items[j].fd)->local_idx;
                ++ofd_get(local_idx)->refs;
            }
        }
        if (slot_ensure(item->fd) != nullptr && (local_idx != 0 || (local_idx = ofd_alloc(&item->file)) != 0)) {
            slot_fill_locked(item->fd, local_idx, item->fd_flags);
        }
        darwin_fd_claim(item->fd);
#ifdef DARWIN_WORKER
        terminal_mark_non_terminal(item->fd);
#endif
    }
    os_unfair_lock_unlock(&vfd_lock);
    HOST_CALL((process_free(saved), 0));
}
DARWIN_ENTRY(darwin_vfd_restore_after_replace)

#ifndef DARWIN_WORKER
int darwin_vfd_fork_prepare(fs_transfer_ref *transfer) {
    *transfer = (fs_transfer_ref){};
    os_unfair_lock_lock(&vfd_lock);
    darwin_vfd_file cwd = cwd_locked();
    size_t capacity = ofd_capacity_locked();
    bool *seen;
    HOST_CALL((seen = runtime_calloc(capacity, sizeof(*seen))) ? 0 : -1);
    vfd_transfer_file *files;
    HOST_CALL((files = runtime_malloc(capacity * sizeof(*files))) ? 0 : -1);
    int err = seen == nullptr || files == nullptr ? ENOMEM : 0;
    uint32_t count = 0;
    // The child has the descriptors already, and closes a file that several of them share once.
    for (int fd = 0; err == 0 && fd <= vfd_high; ++fd) {
        const vfd_slot *s = slot_virtual_locked(fd);
        if (s != nullptr && (s->flags & FD_CLOFORK) == 0 && !seen[s->local_idx - 1]) {
            seen[s->local_idx - 1] = true;
            count += transfer_add_locked(fd, fd, s->flags & FD_CLOEXEC, &files[count]);
        }
    }
    err = err ?: transfer_prepare_locked(FS_TRANSFER_FORK, &cwd, files, count, transfer);
    HOST_CALL((runtime_free(files), 0));
    HOST_CALL((runtime_free(seen), 0));
    os_unfair_lock_unlock(&vfd_lock);
    return err;
}

void darwin_vfd_fork_child(void) {
    process_locks = false;
    // The operations of other threads that use an open file do not continue here.
    size_t capacity = ofd_capacity_locked();
    for (size_t i = 1; i <= capacity; ++i) {
        ofd_get((uint16_t)i)->refs = 0;
    }
    for (int fd = 0; fd <= vfd_high; ++fd) {
        vfd_slot *s = slot_virtual_locked(fd);
        if (s != nullptr && (s->flags & FD_CLOFORK) == 0) {
            ++ofd_get(s->local_idx)->refs;
        } else if ((s = slot_get(fd)) != nullptr) {
            *s = (vfd_slot){};
        }
    }
    for (size_t i = 1; i <= capacity; ++i) {
        vfd_local_ofd *ofd = ofd_get((uint16_t)i);
        ofd->in_use = ofd->refs > 0;
    }
    const vfd_thread_cwd *own = thread_cwd_active ? thread_cwd_find_locked(darwin_thread_storage(), false) : nullptr;
    if (own) {
        cwd_file = own->file;
        strlcpy(cwd_resource, own->resource, sizeof(cwd_resource));
    }
    memset(thread_cwds, 0, sizeof(thread_cwds));
    thread_cwd_active = 0;
    path_cache_clear_locked();
    darwin_resource_fork_child();
    darwin_kqueue_fork_child();
    fs_clients_fork_child();
}
#endif
