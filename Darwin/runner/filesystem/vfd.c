#include "runner/filesystem/vfd.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/kqueue.h"
#include "runner/filesystem/resolve.h"
#include "runner/filesystem/root.h"
#include "runner/process/spawn.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "runner/state.h"
#include "shared/fs_client.h"
#include "shared/hold.h"
#include "shared/volume.h"
#ifdef DARWIN_WORKER
#include "worker/control.h"
#include "worker/program.h"
#include "worker/terminal.h"
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <os/lock.h>
#include <poll.h>
#include <pthread.h>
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

extern int fdatasync(int);

enum : size_t {
    VFD_INLINE_SLOTS = 2048,
    VFD_OFD_CHUNK_SHIFT = 9,
    VFD_OFD_CHUNK_SIZE = 1u << VFD_OFD_CHUNK_SHIFT,
    VFD_OFD_MAX_CHUNKS = 128,
    VFD_MAX_SLOTS = DARWIN_MAX_FILES,
};

enum : uint32_t { VFD_STATUS_FLAGS = O_ACCMODE | O_APPEND | O_NONBLOCK | O_SYNC | O_DSYNC | O_EVTONLY };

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
    os_unfair_lock io_lock;
    fs_client *client;
    apfs_ino_t ino;
    int64_t offset;
    uint64_t dir_cookie;
    uint32_t ofd_id;
    dev_t device;
    uint32_t refs;
    uint32_t status_flags;
    bool shared;
    bool in_use;
    // Whether it can have locks that end when it is closed.
    _Atomic bool locked;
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
    pthread_t thread;
    bool active;
    darwin_vfd_file file;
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
static vfd_thread_cwd thread_cwds[VFD_THREAD_CWD_SLOTS];
static uint32_t thread_cwd_active;
static vfd_path_cache_entry path_cache[VFD_PATH_CACHE_SLOTS];
static uint32_t path_cache_next;

static vfd_local_ofd *io_acquire_ofd(int fd, bool need_read, bool need_write, uint16_t *local_idx_out);
static void io_release_ofd(vfd_local_ofd *ofd, uint16_t local_idx);
static int ensure_shared_ofd_locked(vfd_local_ofd *ofd);
static void use_standard(int fd);

static inline void path_cache_clear_locked(void) {
    memset(path_cache, 0, sizeof(path_cache));
    path_cache_next = 0;
}

static vfd_thread_cwd *thread_cwd_find_locked(pthread_t self, bool create) {
    vfd_thread_cwd *empty = nullptr;
    for (size_t i = 0; i < VFD_THREAD_CWD_SLOTS; ++i) {
        if (thread_cwds[i].active) {
            if (pthread_equal(thread_cwds[i].thread, self)) {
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
        vfd_slot *grown = realloc(vfd_ext, next * sizeof(*grown));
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

static uint16_t ofd_alloc(const darwin_vfd_file *file, uint32_t status_flags, bool shared, bool locked) {
    if (ofd_chunk_count == 0) {
        ofd_chunks[0] = ofd_inline;
        ofd_chunk_count = 1;
    }
    for (size_t c = 0; c < ofd_chunk_count; ++c) {
        vfd_local_ofd *chunk = c == 0 ? ofd_inline : ofd_chunks[c];
        if (chunk == nullptr) {
            continue;
        }
        for (size_t i = 0; i < VFD_OFD_CHUNK_SIZE; ++i) {
            if (!chunk[i].in_use) {
                chunk[i] = (vfd_local_ofd){
                    .io_lock = OS_UNFAIR_LOCK_INIT,
                    .client = file->client,
                    .ino = file->ino,
                    .ofd_id = file->ofd_id,
                    .device = file->device,
                    .refs = 1,
                    .status_flags = status_flags,
                    .shared = shared,
                    .in_use = true,
                    .locked = locked,
                };
                return (uint16_t)(c * VFD_OFD_CHUNK_SIZE + i + 1);
            }
        }
    }
    if (ofd_chunk_count >= VFD_OFD_MAX_CHUNKS || (ofd_chunk_count + 1) * VFD_OFD_CHUNK_SIZE > UINT16_MAX) {
        return 0;
    }
    vfd_local_ofd *chunk = calloc(VFD_OFD_CHUNK_SIZE, sizeof(*chunk));
    if (chunk == nullptr) {
        return 0;
    }
    size_t c = ofd_chunk_count++;
    ofd_chunks[c] = chunk;
    chunk[0] = (vfd_local_ofd){
        .io_lock = OS_UNFAIR_LOCK_INIT,
        .client = file->client,
        .ino = file->ino,
        .ofd_id = file->ofd_id,
        .device = file->device,
        .refs = 1,
        .status_flags = status_flags,
        .shared = shared,
        .in_use = true,
        .locked = locked,
    };
    return (uint16_t)(c * VFD_OFD_CHUNK_SIZE + 1);
}

static int null_descriptor(void) {
    darwin_unfair_lock(&vfd_lock);
    if (null_fd < 0) {
        null_fd = darwin_fd_private((open)("/dev/null", O_RDWR | O_CLOEXEC));
    }
    int fd = null_fd;
    darwin_unfair_unlock(&vfd_lock);
    return fd;
}

// Host code can close a descriptor that it uses, after which the number can be that of something else.
static vfd_slot *slot_virtual_locked(int fd) {
    vfd_slot *slot = slot_get(fd);
    if (slot == nullptr || slot->kind != VFD_KIND_VIRTUAL || (slot->flags & VFD_FLAG_HOST) == 0) {
        return slot != nullptr && slot->kind == VFD_KIND_VIRTUAL ? slot : nullptr;
    }
    int saved = errno;
    struct stat info;
    const vfd_local_ofd *ofd = ofd_get(slot->local_idx);
    bool same = (fstat)(fd, &info) == 0 && info.st_dev == ofd->host_device && info.st_ino == ofd->host_inode;
    errno = saved;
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
        .visible = ofd->shared || ofd->locked || process_locks || (ofd->status_flags & O_ACCMODE) != O_RDONLY,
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
        darwin_unfair_lock(&vfd_lock);
        for (size_t i = 0; i < VFD_PATH_CACHE_SLOTS; ++i) {
            if (path_cache[i].client == client && path_cache[i].ino == ino && path_cache[i].is_dir == directory &&
                path_cache[i].gen == gen && path_cache[i].mount_gen == mount_gen) {
                strlcpy(guest, path_cache[i].guest, DARWIN_PATH_MAX);
                *removed = path_cache[i].removed;
                darwin_unfair_unlock(&vfd_lock);
                return 0;
            }
        }
        darwin_unfair_unlock(&vfd_lock);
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
        darwin_unfair_lock(&vfd_lock);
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
        darwin_unfair_unlock(&vfd_lock);
    }
    return 0;
}

int darwin_vfd_inode_path(const darwin_mounts *mounts, fs_client *client, apfs_ino_t ino, char guest[DARWIN_PATH_MAX]) {
    bool removed;
    int err = path_in_container(mounts, client, ino, false, guest, &removed);
    if (err != 0 || removed) {
        errno = err != 0 ? -err : ENOENT;
        return -1;
    }
    return 0;
}

bool darwin_vfd_get_cwd(darwin_vfd_file *file) {
    darwin_unfair_lock(&vfd_lock);
    vfd_thread_cwd *tc = thread_cwd_active ? thread_cwd_find_locked(pthread_self(), false) : nullptr;
    *file = tc ? tc->file : cwd_file;
    darwin_unfair_unlock(&vfd_lock);
    return file->client != nullptr;
}

bool darwin_vfd_locate(const darwin_mounts *mounts, int fd, bool need_path, darwin_node *node) {
    darwin_vfd_file file;
    if (fd == AT_FDCWD ? darwin_vfd_get_cwd(&file) : darwin_vfd_get_file(fd, &file)) {
        return darwin_vfd_locate_file(mounts, &file, need_path, node);
    }
    errno = EBADF;
    return false;
}

bool darwin_vfd_locate_file(const darwin_mounts *mounts, const darwin_vfd_file *file, bool need_path,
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
        errno = -err;
        return false;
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
    return true;
}

static int locate(const darwin_mounts *mounts, int fd, darwin_node *node) {
    if (!(fd == AT_FDCWD ? darwin_vfd_get_cwd(&(darwin_vfd_file){}) : darwin_vfd_is_virtual(fd))) {
        return 0;
    }
    if (!darwin_vfd_locate(mounts, fd, true, node)) {
        return -1;
    }
    if (node->rel[0] == '\0' && S_ISDIR(node->host.st_mode)) {
        errno = ENOENT;
        return -1;
    }
    return 1;
}

#ifndef DARWIN_WORKER
static int (*orig_std_read[3])(void *, char *, int);
static int (*orig_std_write[3])(void *, const char *, int);
static fpos_t (*orig_std_seek[3])(void *, fpos_t, int);
static int (*orig_std_close[3])(void *);
static bool runner_stdio_hooked;

static int std_index(const FILE *f) {
    return f == __stdinp ? 0 : f == __stdoutp ? 1 : f == __stderrp ? 2 : -1;
}

static int runner_std_read(void *cookie, char *buf, int len) {
    FILE *f = cookie;
    if (f->_file >= 0 && darwin_vfd_is_virtual(f->_file)) {
        return (int)darwin_vfd_read(f->_file, buf, (size_t)len);
    }
    int idx = std_index(f);
    return idx >= 0 && orig_std_read[idx] ? orig_std_read[idx](cookie, buf, len) : -1;
}

static int runner_std_write(void *cookie, const char *buf, int len) {
    FILE *f = cookie;
    if (f->_file >= 0 && darwin_vfd_is_virtual(f->_file)) {
        return (int)darwin_vfd_write(f->_file, buf, (size_t)len);
    }
    int idx = std_index(f);
    return idx >= 0 && orig_std_write[idx] ? orig_std_write[idx](cookie, buf, len) : -1;
}

static fpos_t runner_std_seek(void *cookie, fpos_t off, int whence) {
    FILE *f = cookie;
    if (f->_file >= 0 && darwin_vfd_is_virtual(f->_file)) {
        return (fpos_t)darwin_vfd_lseek(f->_file, (off_t)off, whence);
    }
    int idx = std_index(f);
    return idx >= 0 && orig_std_seek[idx] ? orig_std_seek[idx](cookie, off, whence) : -1;
}

static int runner_std_close(void *cookie) {
    FILE *f = cookie;
    if (f->_file >= 0 && darwin_vfd_is_virtual(f->_file)) {
        return shim_close(f->_file);
    }
    int idx = std_index(f);
    return idx >= 0 && orig_std_close[idx] ? orig_std_close[idx](cookie) : 0;
}

static void runner_hook_stdio(void) {
    if (runner_stdio_hooked) {
        return;
    }
    runner_stdio_hooked = true;
    FILE *streams[3] = {__stdinp, __stdoutp, __stderrp};
    for (int i = 0; i < 3; ++i) {
        if (!streams[i]) {
            continue;
        }
        orig_std_read[i] = streams[i]->_read;
        orig_std_write[i] = streams[i]->_write;
        orig_std_seek[i] = streams[i]->_seek;
        orig_std_close[i] = streams[i]->_close;
        if (streams[i]->_read) {
            streams[i]->_read = runner_std_read;
        }
        if (streams[i]->_write) {
            streams[i]->_write = runner_std_write;
        }
        if (streams[i]->_seek) {
            streams[i]->_seek = runner_std_seek;
        }
        if (streams[i]->_close) {
            streams[i]->_close = runner_std_close;
        }
    }
}
#endif

void darwin_vfd_attach(darwin_mounts *mounts) {
    darwin_unfair_lock(&vfd_lock);
    path_cache_clear_locked();
    darwin_unfair_unlock(&vfd_lock);
    for (size_t i = 0; i < mounts->count; ++i) {
        if (!mounts->entries[i]->ops->host_files) {
            mounts->locate = locate;
        }
    }
#ifndef DARWIN_WORKER
    if (mounts->locate != nullptr) {
        runner_hook_stdio();
    }
#endif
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
    darwin_host_paths_fork_child();
    darwin_vfd_post_fork_reset_mmaps();
}

static void drain_all(void) {
    fs_client *client = nullptr;
    while ((client = fs_client_next(client)) != nullptr) {
        fs_client_drain_async(client);
    }
}

static void null_close(void) {
    if (null_fd >= 0) {
        (close)(null_fd);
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
    darwin_unfair_lock(&vfd_lock);
    if (cwd_file.client != nullptr) {
        close_cwds[close_n++] = cwd_file;
    }
    for (size_t i = 0; i < VFD_THREAD_CWD_SLOTS; ++i) {
        if (thread_cwds[i].active && thread_cwds[i].file.client != nullptr) {
            close_cwds[close_n++] = thread_cwds[i].file;
        }
    }

    cwd_file = (darwin_vfd_file){};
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
    darwin_unfair_unlock(&vfd_lock);
    for (size_t i = 0; i < close_n; ++i) {
        fs_client_close(close_cwds[i].client, close_cwds[i].ofd_id);
    }
}

// MARK: - Queries & Installation

bool darwin_vfd_is_virtual(int fd) {
    darwin_unfair_lock(&vfd_lock);
    vfd_slot *s = slot_virtual_locked(fd);
    bool is = s != nullptr;
    darwin_unfair_unlock(&vfd_lock);
    return is;
}

bool darwin_vfd_get_file(int fd, darwin_vfd_file *file) {
    darwin_unfair_lock(&vfd_lock);
    vfd_slot *s = slot_virtual_locked(fd);
    bool ok = false;
    if (s != nullptr) {
        vfd_local_ofd *ofd = ofd_get(s->local_idx);
        if (ofd != nullptr && ofd->in_use) {
            *file =
                (darwin_vfd_file){.client = ofd->client, .ino = ofd->ino, .ofd_id = ofd->ofd_id, .device = ofd->device};
            ok = true;
        }
    }
    darwin_unfair_unlock(&vfd_lock);
    return ok;
}

int darwin_vfd_get_fd_flags(int fd) {
    darwin_unfair_lock(&vfd_lock);
    vfd_slot *s = slot_virtual_locked(fd);
    int res = s != nullptr ? (int)(s->flags & (FD_CLOEXEC | FD_CLOFORK)) : -1;
    darwin_unfair_unlock(&vfd_lock);
    return res;
}

int darwin_vfd_set_fd_flags(int fd, int flags) {
    darwin_unfair_lock(&vfd_lock);
    vfd_slot *s = slot_virtual_locked(fd);
    if (s == nullptr) {
        darwin_unfair_unlock(&vfd_lock);
        errno = EBADF;
        return -1;
    }
    flags &= FD_CLOEXEC | FD_CLOFORK;
    s->flags = (uint8_t)((s->flags & VFD_FLAG_HOST) | flags);
    fcntl(fd, F_SETFD, flags);
    darwin_unfair_unlock(&vfd_lock);
    return 0;
}

int darwin_vfd_get_status_flags(int fd) {
    darwin_unfair_lock(&vfd_lock);
    vfd_slot *s = slot_virtual_locked(fd);
    int flags = -1;
    if (s != nullptr) {
        vfd_local_ofd *ofd = ofd_get(s->local_idx);
        if (ofd != nullptr && ofd->in_use) {
            flags = (int)ofd->status_flags;
        }
    }
    darwin_unfair_unlock(&vfd_lock);
    return flags;
}

// Places an open file at a number that the kernel has reserved.
static bool install(int fd, const darwin_vfd_file *file, uint32_t status_flags, bool locked, uint8_t flags) {
    darwin_unfair_lock(&vfd_lock);
    bool shared = (status_flags & O_APPEND) != 0;
    bool server_shared = false;
    if (fs_client_ofd_info(file->client, file->ofd_id, nullptr, nullptr, &server_shared) && server_shared) {
        shared = true;
    }
    uint16_t local_idx = slot_ensure(fd) != nullptr ? ofd_alloc(file, status_flags, shared, locked) : 0;
    if (local_idx != 0) {
        slot_fill_locked(fd, local_idx, flags);
    }
    darwin_unfair_unlock(&vfd_lock);
    if (local_idx == 0) {
        errno = ENOMEM;
    }
    return local_idx != 0;
}

int darwin_vfd_install(const darwin_vfd_file *file, int open_flags, bool cloexec, bool clofork) {
    int null = null_descriptor();
    int number = null < 0 ? -1 : fcntl(null, cloexec ? F_DUPFD_CLOEXEC : F_DUPFD, 0);
    uint8_t flags = slot_flags(cloexec, clofork);
    return darwin_fd_created_with(number, ^bool(int fd) {
        if (clofork) {
            fcntl(fd, F_SETFD, flags);
        }
        return install(fd, file, (uint32_t)open_flags & VFD_STATUS_FLAGS, (open_flags & (O_EXLOCK | O_SHLOCK)) != 0,
                       flags);
    });
}

int darwin_vfd_install_at(int target, const darwin_vfd_file *file, int open_flags, bool cloexec, bool clofork) {
    uint8_t flags = slot_flags(cloexec, clofork);
    uint32_t status_flags = (uint32_t)open_flags;
    fs_client_ofd_info(file->client, file->ofd_id, nullptr, &status_flags, nullptr);
    return darwin_fd_placed_with(null_descriptor(), target, flags, ^bool(int fd) {
        if (!install(fd, file, status_flags & VFD_STATUS_FLAGS, false, flags)) {
            return false;
        }
#ifdef DARWIN_WORKER
        terminal_mark_non_terminal(fd);
#endif
        use_standard(fd);
        return true;
    });
}

bool darwin_vfd_release(int fd, int *error_out) {
    vfd_close_work work = {};
    darwin_unfair_lock(&vfd_lock);
    bool virtual = slot_virtual_locked(fd) != nullptr;
    vfd_slot *slot = slot_get(fd);
    if (slot != nullptr && slot->kind == VFD_KIND_VIRTUAL) {
        ofd_release_locked(slot->local_idx, &work);
        *slot = (vfd_slot){};
    }
    darwin_unfair_unlock(&vfd_lock);
    *error_out = -descriptor_finish_close(&work);
    return virtual;
}

// Lets go of the open file whose number the kernel gave to something else.
void darwin_vfd_replaced(int fd) {
    int saved = errno;
    int error;
    darwin_vfd_release(fd, &error);
    errno = saved;
}

void darwin_vfd_use_host(int fd) {
    int saved = errno;
    if (fd >= 0 && fd <= STDERR_FILENO) {
        host_standard |= (uint8_t)(1 << fd);
    }
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = io_acquire_ofd(fd, false, false, &local_idx);
    if (ofd == nullptr) {
        errno = saved;
        return;
    }
    darwin_unfair_lock(&vfd_lock);
    const vfd_slot *slot = slot_virtual_locked(fd);
    bool needed = slot != nullptr && (slot->flags & VFD_FLAG_HOST) == 0;
    darwin_unfair_unlock(&vfd_lock);
    int host = -1;
    struct stat info;
    if (needed && ensure_shared_ofd_locked(ofd) == 0 && fs_client_open_host(ofd->client, ofd->ofd_id, &host) == 0 &&
        (fstat)(host, &info) == 0) {
        darwin_unfair_lock(&vfd_lock);
        ofd->host_device = info.st_dev;
        ofd->host_inode = info.st_ino;
        vfd_slot *used = slot_virtual_locked(fd);
        if (used != nullptr && used->local_idx == local_idx && (dup2)(host, fd) == fd) {
            fcntl(fd, F_SETFD, used->flags & (FD_CLOEXEC | FD_CLOFORK));
            used->flags |= VFD_FLAG_HOST;
        }
        darwin_unfair_unlock(&vfd_lock);
    }
    if (host >= 0) {
        (close)(host);
    }
    io_release_ofd(ofd, local_idx);
    errno = saved;
}

static void use_standard(int fd) {
    if (fd <= STDERR_FILENO && (host_standard & (1 << fd)) != 0) {
        darwin_vfd_use_host(fd);
    }
}

void darwin_vfd_host_closed(int fd) {
    darwin_unfair_lock(&vfd_lock);
    const vfd_slot *slot = slot_get(fd);
    bool closed = slot != nullptr && slot->kind == VFD_KIND_VIRTUAL && slot_virtual_locked(fd) == nullptr;
    darwin_unfair_unlock(&vfd_lock);
    if (closed) {
        darwin_vfd_replaced(fd);
    }
}

int darwin_vfd_send(int fd) {
    darwin_unfair_lock(&vfd_lock);
    vfd_slot *s = slot_virtual_locked(fd);
    if (s == nullptr) {
        darwin_unfair_unlock(&vfd_lock);
        errno = EBADF;
        return -1;
    }
    uint16_t local_idx = s->local_idx;
    vfd_local_ofd *ofd = ofd_get(local_idx);
    if (ofd == nullptr || !ofd->in_use) {
        darwin_unfair_unlock(&vfd_lock);
        errno = EBADF;
        return -1;
    }
    ofd->refs++;
    darwin_unfair_unlock(&vfd_lock);

    darwin_unfair_lock(&ofd->io_lock);
    int err = 0;
    uint32_t ofd_id = ofd->ofd_id;
    if (!ofd->shared) {
        err = fs_client_promote_ofd(ofd->client, ofd_id, ofd->offset);
        if (err == 0) {
            ofd->shared = true;
        }
    }
    darwin_unfair_unlock(&ofd->io_lock);

    int token = -1;
    if (err == 0) {
        err = fs_client_scm_export(ofd->client, ofd_id, &token);
    }

    vfd_close_work cw = {};
    darwin_unfair_lock(&vfd_lock);
    ofd_release_locked(local_idx, &cw);
    darwin_unfair_unlock(&vfd_lock);
    ofd_finish_close(&cw);

    if (err != 0) {
        errno = -err;
        return -1;
    }
    return token;
}

void darwin_vfd_sent(int token, bool delivered) {
    if (!delivered) {
        fs_scm_abort(token);
    }
    (close)(token);
}

int darwin_vfd_receive(int token) {
    darwin_vfd_file file = {};
    uint32_t flags = 0;
    int error = fs_scm_redeem(token, &file.client, &file.ofd_id, &file.ino, &flags);
    if (error == -EFTYPE) {
        return -ENOENT;
    }
    (close)(token);
    if (error != 0) {
        return shim_fail(-error);
    }
    int fd = darwin_vfd_install(&file, (int)flags, false, false);
    if (fd < 0) {
        fs_client_close(file.client, file.ofd_id);
        return -1;
    }
    return fd;
}

bool darwin_vfd_share(int fd, int target, uint8_t flags) {
    darwin_unfair_lock(&vfd_lock);
    const vfd_slot *source = slot_virtual_locked(fd);
    int error = source == nullptr ? EBADF : slot_ensure(target) == nullptr ? ENOMEM : 0;
    if (error == 0) {
        // The slots can have moved.
        source = slot_get(fd);
        ofd_get(source->local_idx)->refs++;
        slot_fill_locked(target, source->local_idx, flags | (source->flags & VFD_FLAG_HOST));
    }
    darwin_unfair_unlock(&vfd_lock);
    if (error != 0) {
        errno = error;
        return false;
    }
    use_standard(target);
    return true;
}

void darwin_vfd_close_all(bool only_close_on_exec) {
    darwin_unfair_lock(&vfd_lock);
    int high = vfd_high;
    darwin_unfair_unlock(&vfd_lock);
    for (int fd = 0; fd <= high; ++fd) {
        int flags = darwin_vfd_get_fd_flags(fd);
        if (flags < 0) {
            darwin_vfd_host_closed(fd);
        } else if (!only_close_on_exec || (flags & FD_CLOEXEC) != 0) {
            darwin_fd_discard(fd);
        }
    }
}

#ifdef DARWIN_WORKER
#pragma push_macro("calloc")
#pragma push_macro("free")
#undef calloc
#undef free

static void *host_calloc(size_t count, size_t size) {
    darwin_hold();
    void *ptr = calloc(count, size);
    darwin_unhold();
    return ptr;
}

static void host_free(void *ptr) {
    darwin_hold();
    free(ptr);
    darwin_unhold();
}

#pragma pop_macro("free")
#pragma pop_macro("calloc")
#else
static void *host_calloc(size_t count, size_t size) {
    darwin_hold();
    void *ptr = calloc(count, size);
    darwin_unhold();
    return ptr;
}

static void host_free(void *ptr) {
    darwin_hold();
    free(ptr);
    darwin_unhold();
}
#endif

// Returns the count of all, of which it stores as many as fit.
static int list_virtual(int *fds_out, int capacity) {
    int count = 0;
    darwin_unfair_lock(&vfd_lock);
    for (int fd = 0; fd <= vfd_high; ++fd) {
        if (slot_virtual_locked(fd) != nullptr) {
            if (fds_out && count < capacity) {
                fds_out[count] = fd;
            }
            ++count;
        }
    }
    darwin_unfair_unlock(&vfd_lock);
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
        host_free(fds);
        fds = host_calloc((size_t)count, sizeof(*fds));
        if (!fds) {
            *fds_out = nullptr;
            return -1;
        }
        capacity = count;
    }
}

// MARK: - Data I/O

static vfd_local_ofd *acquire_ofd(int fd, bool need_read, bool need_write, uint16_t *local_idx_out) {
    darwin_unfair_lock(&vfd_lock);
    vfd_slot *s = slot_virtual_locked(fd);
    vfd_local_ofd *ofd = s != nullptr ? ofd_get(s->local_idx) : nullptr;
    int access = ofd != nullptr ? (int)(ofd->status_flags & O_ACCMODE) : 0;
    if (ofd == nullptr || !ofd->in_use || (need_read && access == O_WRONLY) || (need_write && access == O_RDONLY)) {
        darwin_unfair_unlock(&vfd_lock);
        errno = EBADF;
        return nullptr;
    }
    ofd->refs++;
    *local_idx_out = s->local_idx;
    darwin_unfair_unlock(&vfd_lock);
    return ofd;
}

static void release_ofd(uint16_t local_idx) {
    vfd_close_work cw = {};
    darwin_unfair_lock(&vfd_lock);
    ofd_release_locked(local_idx, &cw);
    darwin_unfair_unlock(&vfd_lock);
    ofd_finish_close(&cw);
}

static vfd_local_ofd *io_acquire_ofd(int fd, bool need_read, bool need_write, uint16_t *local_idx_out) {
    vfd_local_ofd *ofd = acquire_ofd(fd, need_read, need_write, local_idx_out);
    if (ofd != nullptr) {
        darwin_unfair_lock(&ofd->io_lock);
    }
    return ofd;
}

static void io_release_ofd(vfd_local_ofd *ofd, uint16_t local_idx) {
    darwin_unfair_unlock(&ofd->io_lock);
    release_ofd(local_idx);
}

static int ensure_shared_ofd_locked(vfd_local_ofd *ofd) {
    if (ofd->shared) {
        return 0;
    }
    int err = fs_client_promote_ofd(ofd->client, ofd->ofd_id, ofd->offset);
    if (err != 0) {
        return err;
    }
    ofd->shared = true;
    return 0;
}

static int ofd_offset_locked(vfd_local_ofd *ofd, int64_t *offset) {
    *offset = ofd->offset;
    return ofd->shared ? fs_client_lseek_shared(ofd->client, ofd->ofd_id, 0, SEEK_CUR, offset) : 0;
}

ssize_t darwin_vfd_read(int fd, void *buffer, size_t size) {
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = io_acquire_ofd(fd, true, false, &local_idx);
    if (ofd == nullptr) {
        return -1;
    }
    ssize_t n;
    if (ofd->shared) {
        n = fs_client_read_shared(ofd->client, ofd->ofd_id, buffer, size);
    } else {
        if (ofd->offset < 0) {
            io_release_ofd(ofd, local_idx);
            errno = EINVAL;
            return -1;
        }
        n = fs_client_pread(ofd->client, ofd->ino, ofd->ofd_id, buffer, size, (uint64_t)ofd->offset);
        if (n > 0) {
            ofd->offset += n;
        }
    }
    io_release_ofd(ofd, local_idx);
    if (n < 0) {
        errno = -(int)n;
        return -1;
    }
    return n;
}

ssize_t darwin_vfd_write(int fd, const void *buffer, size_t size) {
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = io_acquire_ofd(fd, false, true, &local_idx);
    if (ofd == nullptr) {
        return -1;
    }
    ssize_t n = (ofd->status_flags & O_APPEND) != 0 ? ensure_shared_ofd_locked(ofd) : 0;
    if (n == 0 && ofd->shared) {
        n = fs_client_write_shared(ofd->client, ofd->ofd_id, buffer, size);
    } else if (n == 0) {
        n = ofd->offset < 0
                ? -EINVAL
                : fs_client_pwrite(ofd->client, ofd->ino, ofd->ofd_id, buffer, size, (uint64_t)ofd->offset, nullptr);
        if (n > 0) {
            ofd->offset += n;
        }
    }
    io_release_ofd(ofd, local_idx);
    if (n < 0) {
        errno = -(int)n;
        return -1;
    }
    return n;
}

ssize_t darwin_vfd_pread(int fd, void *buffer, size_t size, off_t offset) {
    if (offset < 0) {
        errno = EINVAL;
        return -1;
    }
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = io_acquire_ofd(fd, true, false, &local_idx);
    if (ofd == nullptr) {
        return -1;
    }
    ssize_t n = fs_client_pread(ofd->client, ofd->ino, ofd->ofd_id, buffer, size, (uint64_t)offset);
    io_release_ofd(ofd, local_idx);
    if (n < 0) {
        errno = -(int)n;
        return -1;
    }
    return n;
}

ssize_t darwin_vfd_pwrite(int fd, const void *buffer, size_t size, off_t offset) {
    if (offset < 0) {
        errno = EINVAL;
        return -1;
    }
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = io_acquire_ofd(fd, false, true, &local_idx);
    if (ofd == nullptr) {
        return -1;
    }
    ssize_t n = fs_client_pwrite(ofd->client, ofd->ino, ofd->ofd_id, buffer, size, (uint64_t)offset, nullptr);
    io_release_ofd(ofd, local_idx);
    if (n < 0) {
        errno = -(int)n;
        return -1;
    }
    return n;
}

ssize_t darwin_vfd_readv(int fd, const struct iovec *vectors, int count) {
    if (count < 0 || count > IOV_MAX) {
        errno = EINVAL;
        return -1;
    }
    ssize_t total = 0;
    for (int i = 0; i < count; ++i) {
        if (vectors[i].iov_len == 0) {
            continue;
        }
        ssize_t n = darwin_vfd_read(fd, vectors[i].iov_base, vectors[i].iov_len);
        if (n < 0) {
            return total > 0 ? total : -1;
        }
        total += n;
        if ((size_t)n < vectors[i].iov_len) {
            break;
        }
    }
    return total;
}

// Collects the vectors, as others must not see or write to the file in between. Returns -1 for invalid ones.
static ssize_t vectors_collect(const struct iovec *vectors, int count, void **buffer) {
    size_t total = 0;
    for (int i = 0; i < count; ++i) {
        if (__builtin_add_overflow(total, vectors[i].iov_len, &total) || total > SSIZE_MAX) {
            errno = EINVAL;
            return -1;
        }
    }
    *buffer = malloc(total);
    if (*buffer == nullptr) {
        errno = ENOMEM;
        return -1;
    }
    for (size_t i = 0, offset = 0; i < (size_t)count; offset += vectors[i++].iov_len) {
        if (vectors[i].iov_len != 0) {
            memcpy((uint8_t *)*buffer + offset, vectors[i].iov_base, vectors[i].iov_len);
        }
    }
    return (ssize_t)total;
}

ssize_t darwin_vfd_writev(int fd, const struct iovec *vectors, int count) {
    if (count <= 0 || count > IOV_MAX) {
        errno = EINVAL;
        return -1;
    }
    if (count == 1) {
        return darwin_vfd_write(fd, vectors->iov_base, vectors->iov_len);
    }
    void *buffer;
    ssize_t total = vectors_collect(vectors, count, &buffer);
    if (total < 0) {
        return -1;
    }
    ssize_t result = darwin_vfd_write(fd, buffer, (size_t)total);
    int saved = errno;
    free(buffer);
    errno = saved;
    return result;
}

ssize_t darwin_vfd_preadv(int fd, const struct iovec *vectors, int count, off_t offset) {
    if (count < 0 || count > IOV_MAX || offset < 0) {
        errno = EINVAL;
        return -1;
    }
    ssize_t total = 0;
    for (int i = 0; i < count; ++i) {
        if (vectors[i].iov_len == 0) {
            continue;
        }
        ssize_t n = darwin_vfd_pread(fd, vectors[i].iov_base, vectors[i].iov_len, offset + total);
        if (n < 0) {
            return total > 0 ? total : -1;
        }
        total += n;
        if ((size_t)n < vectors[i].iov_len) {
            break;
        }
    }
    return total;
}

ssize_t darwin_vfd_pwritev(int fd, const struct iovec *vectors, int count, off_t offset) {
    if (count <= 0 || count > IOV_MAX || offset < 0) {
        errno = EINVAL;
        return -1;
    }
    if (count == 1) {
        return darwin_vfd_pwrite(fd, vectors->iov_base, vectors->iov_len, offset);
    }
    void *buffer;
    ssize_t total = vectors_collect(vectors, count, &buffer);
    if (total < 0) {
        return -1;
    }
    ssize_t result = darwin_vfd_pwrite(fd, buffer, (size_t)total, offset);
    int saved = errno;
    free(buffer);
    errno = saved;
    return result;
}

off_t darwin_vfd_lseek(int fd, off_t offset, int whence) {
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = io_acquire_ofd(fd, false, false, &local_idx);
    if (ofd == nullptr) {
        return -1;
    }
    fs_client *client = ofd->client;
    apfs_ino_t ino = ofd->ino;
    if (ofd->shared) {
        int64_t pos = 0;
        int err = fs_client_lseek_shared(client, ofd->ofd_id, offset, whence, &pos);
        if (err == 0) {
            ofd->offset = pos;
            ofd->dir_cookie = (uint64_t)pos;
        }
        io_release_ofd(ofd, local_idx);
        if (err != 0) {
            errno = -err;
            return -1;
        }
        darwin_kqueue_moved(client, ino);
        return (off_t)pos;
    }
    int64_t next = 0;
    int err = 0;
    switch (whence) {
    case SEEK_SET:
        next = offset;
        break;
    case SEEK_CUR:
        next = ofd->offset + offset;
        break;
    case SEEK_END: {
        apfs_stat st = {};
        err = fs_client_getattr(client, ino, &st);
        if (err == 0) {
            next = (int64_t)st.size + offset;
        }
        break;
    }
    case SEEK_HOLE:
    case SEEK_DATA: {
        if (offset < 0) {
            err = -EINVAL;
        } else {
            uint64_t out = 0;
            err = fs_client_seek_data_hole(client, ino, (uint64_t)offset, whence == SEEK_HOLE, &out);
            next = (int64_t)out;
        }
        break;
    }
    default:
        err = -EINVAL;
        break;
    }
    if (err == 0 && next < 0) {
        err = -EINVAL;
    }
    if (err == 0) {
        ofd->offset = next;
        ofd->dir_cookie = (uint64_t)next;
    }
    io_release_ofd(ofd, local_idx);
    if (err != 0) {
        errno = -err;
        return -1;
    }
    darwin_kqueue_moved(client, ino);
    return (off_t)next;
}

int darwin_vfd_ftruncate(int fd, off_t length) {
    if (length < 0) {
        errno = EINVAL;
        return -1;
    }
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = io_acquire_ofd(fd, false, true, &local_idx);
    if (ofd == nullptr) {
        return -1;
    }
    apfs_stat stat;
    int err = fs_client_getattr(ofd->client, ofd->ino, &stat);
    if (err == 0 && (stat.bsd_flags & (UF_APPEND | SF_APPEND)) != 0) {
        err = -EPERM;
    }
    err = err ?: fs_client_truncate(ofd->client, ofd->ino, (uint64_t)length);
    io_release_ofd(ofd, local_idx);
    if (err != 0) {
        errno = -err;
        return -1;
    }
    return 0;
}

static int punch_hole(int fd, const fpunchhole_t *hole) {
    if (hole->fp_flags != 0 || hole->reserved != 0 || hole->fp_offset < 0 || hole->fp_length < 0 ||
        hole->fp_offset > INT64_MAX - hole->fp_length || hole->fp_offset % APFS_BLOCK_SIZE != 0 ||
        hole->fp_length % APFS_BLOCK_SIZE != 0) {
        errno = EINVAL;
        return -1;
    }
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = io_acquire_ofd(fd, false, true, &local_idx);
    if (ofd == nullptr) {
        // Unlike for a write.
        errno = darwin_vfd_is_virtual(fd) ? EPERM : EBADF;
        return -1;
    }
    int err = hole->fp_length == 0 ? 0
                                   : fs_client_punch_hole(ofd->client, ofd->ino, (uint64_t)hole->fp_offset,
                                                          (uint64_t)(hole->fp_offset + hole->fp_length));
    io_release_ofd(ofd, local_idx);
    if (err != 0) {
        errno = -err;
        return -1;
    }
    return 0;
}

// The image allocates blocks as they are written, so this only answers for the space that there is.
static int preallocate(int fd, fstore_t *store) {
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = io_acquire_ofd(fd, false, true, &local_idx);
    if (ofd == nullptr) {
        return -1;
    }
    fs_client *client = ofd->client;
    io_release_ofd(ofd, local_idx);
    store->fst_bytesalloc = 0;
    if ((store->fst_posmode != F_PEOFPOSMODE && store->fst_posmode != F_VOLPOSMODE) || store->fst_offset != 0 ||
        store->fst_length < 0) {
        errno = EINVAL;
        return -1;
    }
    apfs_statfs_info info = {};
    int err = fs_client_statfs(client, &info);
    if (err == 0 && (uint64_t)store->fst_length > info.free_blocks * info.block_size) {
        err = -ENOSPC;
    }
    if (err != 0) {
        errno = -err;
        return -1;
    }
    store->fst_bytesalloc = store->fst_length;
    return 0;
}

// As APFS does, which does not tell where the blocks are.
static int device_offset(int fd, struct log2phys *place, bool extended) {
    struct stat info;
    if (darwin_vfd_fstat(fd, &info) != 0) {
        return -1;
    }
    if (extended && place->l2p_devoffset >= info.st_size) {
        errno = ERANGE;
        return -1;
    }
    place->l2p_flags = 0;
    place->l2p_devoffset = -1;
    return 0;
}

int darwin_vfd_sync_volume(int fd, bool full_sync) {
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = io_acquire_ofd(fd, false, false, &local_idx);
    if (ofd == nullptr) {
        return -1;
    }
    int err = fs_client_sync(ofd->client, full_sync);
    io_release_ofd(ofd, local_idx);
    if (err != 0) {
        errno = -err;
        return -1;
    }
    return 0;
}

int darwin_vfd_fsync(int fd, bool full_sync) {
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = io_acquire_ofd(fd, false, false, &local_idx);
    if (ofd == nullptr) {
        return -1;
    }
    int err = fs_client_fsync(ofd->client, ofd->ino, full_sync);
    io_release_ofd(ofd, local_idx);
    if (err != 0) {
        errno = -err;
        return -1;
    }
    return 0;
}

int darwin_vfd_remaining(int fd, int64_t *count_out) {
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = io_acquire_ofd(fd, false, false, &local_idx);
    if (ofd == nullptr) {
        return -1;
    }
    apfs_stat st = {};
    int64_t offset = 0;
    int err = ofd_offset_locked(ofd, &offset) ?: fs_client_getattr(ofd->client, ofd->ino, &st);
    io_release_ofd(ofd, local_idx);
    if (err != 0) {
        errno = -err;
        return -1;
    }
    *count_out = (int64_t)st.size - offset;
    return 0;
}

// MARK: - Locks

int darwin_vfd_flock(int fd, int operation) {
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = acquire_ofd(fd, false, false, &local_idx);
    if (ofd == nullptr) {
        return -1;
    }
    int err = -EBADF;
    if ((operation & LOCK_UN) != 0) {
        err = fs_client_unlock(ofd->client, ofd->ofd_id, FS_LOCK_FLOCK, 0, INT64_MAX);
    } else if ((operation & (LOCK_SH | LOCK_EX)) != 0) {
        ofd->locked = true;
        err = fs_client_lock(ofd->client, ofd->ofd_id, FS_LOCK_FLOCK, (operation & LOCK_EX) != 0, 0, INT64_MAX,
                             (operation & LOCK_NB) == 0 ? FS_LOCK_WAIT_FOREVER : FS_LOCK_NO_WAIT);
    }
    release_ofd(local_idx);
    if (err != 0) {
        errno = -err;
        return -1;
    }
    return 0;
}

// Both ends of the result are part of the range.
static int lock_range(vfd_local_ofd *ofd, const struct flock *request, int64_t *start, int64_t *end) {
    int64_t base = 0;
    int err = 0;
    if (request->l_whence == SEEK_CUR) {
        darwin_unfair_lock(&ofd->io_lock);
        err = ofd_offset_locked(ofd, &base);
        darwin_unfair_unlock(&ofd->io_lock);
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

static int vfd_fcntl_lock(int fd, int command, struct flock *request, uint64_t timeout) {
    bool query = command == F_GETLK || command == F_OFD_GETLK;
    bool of_process = command == F_GETLK || command == F_SETLK || command == F_SETLKW || command == F_SETLKWTIMEOUT;
    fs_lock_kind kind = of_process ? FS_LOCK_PROCESS : FS_LOCK_OPEN_FILE;
    bool exclusive = request->l_type == F_WRLCK;
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd =
        acquire_ofd(fd, !query && request->l_type == F_RDLCK, !query && request->l_type == F_WRLCK, &local_idx);
    if (ofd == nullptr) {
        return -1;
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
        } else {
            ofd->locked = true;
        }
        err = fs_client_lock(ofd->client, ofd->ofd_id, kind, exclusive, start, end, timeout);
    }
    release_ofd(local_idx);
    if (err != 0) {
        errno = -err;
        return -1;
    }
    return 0;
}

int darwin_vfd_fstat(int fd, struct stat *info) {
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = io_acquire_ofd(fd, false, false, &local_idx);
    if (ofd == nullptr) {
        errno = EBADF;
        return -1;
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
        ofd->device = device;
    }
    io_release_ofd(ofd, local_idx);
    if (err != 0) {
        errno = -err;
        return -1;
    }
    darwin_image_stat(&st, device, info);
    return 0;
}

int darwin_vfd_get_path(const darwin_vfd_file *file, char guest[DARWIN_PATH_MAX]) {
    darwin_mounts *mounts = darwin_mounts_acquire(&darwin_runtime);
    bool removed;
    int err = path_in_container(mounts, file->client, file->ino, false, guest, &removed);
    darwin_mounts_release(mounts);
    if (err != 0) {
        errno = -err;
        return -1;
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
    case F_GETFD: {
        int flags = darwin_vfd_get_fd_flags(fd);
        if (flags < 0) {
            errno = EBADF;
            return -1;
        }
        return flags;
    }
    case F_SETFD:
        return darwin_vfd_set_fd_flags(fd, (int)argument);
    case F_GETFL: {
        int flags = darwin_vfd_get_status_flags(fd);
        if (flags < 0) {
            errno = EBADF;
            return -1;
        }
        return flags;
    }
    case F_SETFL: {
        uint16_t local_idx = 0;
        vfd_local_ofd *ofd = io_acquire_ofd(fd, false, false, &local_idx);
        if (ofd == nullptr) {
            return -1;
        }
        int err = 0;

        enum : uint32_t { CHANGEABLE = O_APPEND | O_NONBLOCK | O_SYNC | O_DSYNC };

        uint32_t next = (ofd->status_flags & ~CHANGEABLE) | ((uint32_t)argument & CHANGEABLE);
        if ((next & O_APPEND) != 0) {
            err = ensure_shared_ofd_locked(ofd);
        }
        if (err == 0) {
            err = fs_client_setfl(ofd->client, ofd->ofd_id, next);
        }
        if (err == 0) {
            ofd->status_flags = next;
        }
        io_release_ofd(ofd, local_idx);
        if (err != 0) {
            errno = -err;
            return -1;
        }
        return 0;
    }
    case F_GETPATH:
    case F_GETPATH_MTMINFO:
    case F_GETPATH_NOFIRMLINK: {
        darwin_vfd_file file;
        if (!darwin_vfd_get_file(fd, &file)) {
            errno = EBADF;
            return -1;
        }
        return darwin_vfd_get_path(&file, (char *)argument);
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
        const struct radvisory *advice = (const struct radvisory *)argument;
        if (advice->ra_offset < 0 || advice->ra_count < 0) {
            errno = EINVAL;
            return -1;
        }
        return 0;
    }
    case F_PREALLOCATE:
        return preallocate(fd, (fstore_t *)argument);
    case F_PUNCHHOLE:
        return punch_hole(fd, (const fpunchhole_t *)argument);
    case F_LOG2PHYS:
    case F_LOG2PHYS_EXT:
        return device_offset(fd, (struct log2phys *)argument, command == F_LOG2PHYS_EXT);
    case F_GETPROTECTIONCLASS: {
        // See ATTR_CMN_DATA_PROTECT_FLAGS.
        struct stat info;
        return darwin_vfd_fstat(fd, &info) != 0 ? -1 : S_ISREG(info.st_mode) ? 3 : 0;
    }
    case F_SETPROTECTIONCLASS:
        // The host protects the image as a whole.
        return 0;
    case F_SETSIZE:
        if (darwin_cred_current()->uid != 0) {
            errno = EACCES;
            return -1;
        }
        return darwin_vfd_ftruncate(fd, *(const off_t *)argument);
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
        struct flocktimeout *request = (struct flocktimeout *)argument;
        const struct timespec *limit = &request->timeout;
        uint64_t timeout;
        if (limit->tv_sec < 0 || (limit->tv_sec == 0 && limit->tv_nsec <= 0) ||
            __builtin_mul_overflow((uint64_t)limit->tv_sec, NSEC_PER_SEC, &timeout) ||
            __builtin_add_overflow(timeout, (uint64_t)limit->tv_nsec, &timeout)) {
            timeout = FS_LOCK_WAIT_FOREVER;
        }
        return vfd_fcntl_lock(fd, command, &request->fl, timeout);
    }
    case F_TRANSFEREXTENTS:
    case F_GETCODEDIR:
    case F_FINDSIGS:
        errno = ENOTSUP;
        return -1;
    default:
        errno = command < 0 ? EINVAL : ENOTTY;
        return -1;
    }
}

int darwin_vfd_ioctl(int fd, unsigned long request, void *argument) {
    switch (request) {
    case FIOCLEX:
    case FIONCLEX: {
        int flags = darwin_vfd_get_fd_flags(fd);
        if (flags < 0) {
            errno = EBADF;
            return -1;
        }
        flags = request == FIOCLEX ? (flags | FD_CLOEXEC) : (flags & ~FD_CLOEXEC);
        return darwin_vfd_set_fd_flags(fd, flags);
    }
    case FIONBIO: {
        int nonblock = argument ? *(const int *)argument : 0;
        int fl = darwin_vfd_get_status_flags(fd);
        if (fl < 0) {
            errno = EBADF;
            return -1;
        }
        return darwin_vfd_fcntl(fd, F_SETFL, nonblock ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
    }
    case FIONREAD: {
        int64_t remaining;
        if (darwin_vfd_remaining(fd, &remaining) != 0) {
            return -1;
        }
        *(int *)argument = (int)MIN(MAX(remaining, 0), INT_MAX);
        return 0;
    }
    default:
        errno = ENOTTY;
        return -1;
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

ssize_t darwin_vfd_getdirentries(int fd, char *buffer, size_t size, off_t *base) {
    uint16_t local_idx = 0;
    vfd_local_ofd *ofd = io_acquire_ofd(fd, true, false, &local_idx);
    if (ofd == nullptr) {
        return -1;
    }
    uint64_t cookie = 0;
    if (ofd->shared && fs_client_get_dir_cookie(ofd->client, ofd->ofd_id, &cookie)) {
        if (cookie == UINT64_MAX) {
            cookie = VFD_DIR_EOF;
        }
    } else {
        cookie = ofd->dir_cookie;
    }
    if (base) {
        *base = (off_t)cookie;
    }
    if (cookie == VFD_DIR_EOF) {
        io_release_ofd(ofd, local_idx);
        return 0;
    }

    vfd_dirent_pack_ctx pctx = {
        .buffer = buffer,
        .size = size,
        .used = 0,
        .cookie = cookie,
    };
    if (pctx.cookie == 0) {
        size_t n = pack_dirent(buffer + pctx.used, size - pctx.used, ofd->ino, 1, DT_DIR, ".", 1);
        if (n == 0) {
            io_release_ofd(ofd, local_idx);
            errno = EINVAL;
            return -1;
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
            if (pctx.used > 0) {
                goto done;
            }
            io_release_ofd(ofd, local_idx);
            errno = EINVAL;
            return -1;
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
        size_t want = avail / min_reclen;
        if (want < 1) {
            want = 1;
        }
        pctx.full = false;
        pctx.emitted_any = false;
        uint64_t next_cookie = volume_cookie;
        bool eof = false;
        int err =
            fs_client_readdir_iter(ofd->client, ofd->ino, 0, &next_cookie, want, vfd_dirent_pack_emit, &pctx, &eof);
        if (err != 0) {
            if (pctx.used > 0) {
                break;
            }
            io_release_ofd(ofd, local_idx);
            errno = -err;
            return -1;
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
                io_release_ofd(ofd, local_idx);
                errno = EINVAL;
                return -1;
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

done:
    cookie = pctx.cookie;
    if (ofd->shared) {
        fs_client_set_dir_cookie(ofd->client, ofd->ofd_id, cookie == VFD_DIR_EOF ? UINT64_MAX : cookie);
    }
    ofd->dir_cookie = cookie;
    ofd->offset = (int64_t)cookie;
    io_release_ofd(ofd, local_idx);
    return (ssize_t)pctx.used;
}

// MARK: - Virtual CWD

int darwin_vfd_set_cwd(const darwin_vfd_file *file, bool thread) {
    int dup_err = fs_client_dup_ofd(file->client, file->ofd_id);
    if (dup_err != 0) {
        errno = -dup_err;
        return -1;
    }
    darwin_unfair_lock(&vfd_lock);
    darwin_vfd_file *cwd = &cwd_file;
    if (thread) {
        vfd_thread_cwd *tc = thread_cwd_find_locked(pthread_self(), true);
        cwd = tc ? &tc->file : nullptr;
    }
    darwin_vfd_file old = cwd ? *cwd : *file;
    if (cwd) {
        *cwd = *file;
    }
    darwin_unfair_unlock(&vfd_lock);
    if (old.client != nullptr) {
        fs_client_close(old.client, old.ofd_id);
    }
    if (!cwd) {
        errno = ENOMEM;
        return -1;
    }
    return 0;
}

void darwin_vfd_clear_cwd(bool thread) {
    darwin_vfd_file old = {};
    darwin_unfair_lock(&vfd_lock);
    if (thread) {
        vfd_thread_cwd *tc = thread_cwd_active ? thread_cwd_find_locked(pthread_self(), false) : nullptr;
        if (tc) {
            old = tc->file;
            *tc = (vfd_thread_cwd){};
            --thread_cwd_active;
        }
    } else {
        old = cwd_file;
        cwd_file = (darwin_vfd_file){};
    }
    darwin_unfair_unlock(&vfd_lock);
    if (old.client != nullptr) {
        fs_client_close(old.client, old.ofd_id);
    }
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
    if (err == 0 && removed) {
        err = -ENOENT;
    }
    darwin_root_strip(guest);
    size_t length = strlen(guest) + 1;
    if (err != 0 || size < length) {
        errno = err != 0 ? ENOENT : ERANGE;
        return -1;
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

// Collects the open files that a program hands over, over all volumes. Returns false for a file that the kernel knows.
static bool transfer_add_locked(int fd, int target, uint8_t fd_flags, fs_transfer_item *item, fs_client **client) {
    vfd_slot *s = slot_virtual_locked(fd);
    vfd_local_ofd *ofd = s != nullptr ? ofd_get(s->local_idx) : nullptr;
    if (ofd == nullptr || !ofd->in_use) {
        return false;
    }
    *client = ofd->client;
    *item = (fs_transfer_item){
        .entry = {.fd = target, .ofd_id = ofd->ofd_id, .fd_flags = fd_flags},
        .local_offset = ofd->shared ? -1 : ofd->offset,
    };
    ofd->shared = true;
    return true;
}

static int transfer_prepare(fs_transfer_kind kind, const darwin_vfd_file *cwd, const fs_transfer_item *items,
                            fs_client *const *clients, uint32_t count, fs_transfer_ref *transfer) {
    fs_transfer_item *selected = count > 0 ? malloc(count * sizeof(*selected)) : nullptr;
    if (count > 0 && selected == nullptr) {
        return ENOMEM;
    }
    int err = 0;
    fs_client *client = nullptr;
    while (err == 0 && (client = fs_client_next(client)) != nullptr) {
        uint32_t used = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (clients[i] == client) {
                selected[used++] = items[i];
            }
        }
        uint32_t cwd_ofd = cwd->client == client ? cwd->ofd_id : 0;
        // A volume in use can have leases or locks to hand over.
        if (used > 0 || cwd_ofd != 0 || (kind != FS_TRANSFER_SPAWN && fs_client_ready(client))) {
            err = fs_client_transfer_prepare(client, kind, cwd_ofd, selected, used, transfer);
        }
    }
    free(selected);
    if (err != 0) {
        fs_transfer_abort(*transfer);
        *transfer = (fs_transfer_ref){};
    }
    return -err;
}

int darwin_vfd_export_transfer(bool for_fork, fs_transfer_ref *transfer) {
    *transfer = (fs_transfer_ref){};
    uint8_t excluded = for_fork ? FD_CLOFORK : FD_CLOEXEC;
    darwin_unfair_lock(&vfd_lock);
    const vfd_thread_cwd *thread =
        for_fork && thread_cwd_active ? thread_cwd_find_locked(pthread_self(), false) : nullptr;
    darwin_vfd_file cwd = thread ? thread->file : cwd_file;
    size_t capacity = (size_t)(vfd_high + 1);
    fs_transfer_item *items = capacity > 0 ? malloc(capacity * sizeof(*items)) : nullptr;
    fs_client **clients = capacity > 0 ? malloc(capacity * sizeof(*clients)) : nullptr;
    int err = capacity > 0 && (items == nullptr || clients == nullptr) ? ENOMEM : 0;
    uint32_t count = 0;
    for (int fd = 0; err == 0 && fd <= vfd_high; ++fd) {
        vfd_slot *s = slot_get(fd);
        uint8_t flags = s != nullptr ? s->flags & (FD_CLOEXEC | FD_CLOFORK) : 0;
        if ((flags & excluded) == 0 && transfer_add_locked(fd, fd, flags, &items[count], &clients[count])) {
            ++count;
        }
    }
    darwin_unfair_unlock(&vfd_lock);
    err = err
              ?: transfer_prepare(for_fork ? FS_TRANSFER_FORK : FS_TRANSFER_REPLACE, &cwd, items, clients, count,
                                  transfer);
    free(clients);
    free(items);
    return err;
}

int darwin_vfd_export_spawn(const darwin_spawn_files *files, short flags, fs_transfer_ref *transfer) {
    *transfer = (fs_transfer_ref){};
    darwin_vfd_file cwd = {};
    if (files->dirfd == AT_FDCWD) {
        darwin_vfd_get_cwd(&cwd);
    } else {
        darwin_vfd_get_file(files->dirfd, &cwd);
    }
    fs_transfer_item *items = files->file_count > 0 ? malloc(files->file_count * sizeof(*items)) : nullptr;
    fs_client **clients = files->file_count > 0 ? malloc(files->file_count * sizeof(*clients)) : nullptr;
    int err = files->file_count > 0 && (items == nullptr || clients == nullptr) ? ENOMEM : 0;
    uint32_t count = 0;
    darwin_unfair_lock(&vfd_lock);
    for (size_t i = 0; err == 0 && i < files->file_count; ++i) {
        const darwin_spawn_file *f = &files->files[i];
        if (darwin_spawn_file_passes(f, flags) &&
            transfer_add_locked(f->source, f->target, f->close_on_fork ? FD_CLOFORK : 0, &items[count],
                                &clients[count])) {
            ++count;
        }
    }
    darwin_unfair_unlock(&vfd_lock);
    err = err ?: transfer_prepare(FS_TRANSFER_SPAWN, &cwd, items, clients, count, transfer);
    free(clients);
    free(items);
    return err;
}

int darwin_vfd_import(pid_t pid, fs_transfer_ref transfer) {
    darwin_unfair_lock(&vfd_lock);
    path_cache_clear_locked();
    darwin_unfair_unlock(&vfd_lock);
    return -fs_clients_begin(
        pid, transfer, ^(fs_client *client, const fs_session_header *header, const fs_inherited_fd *fds) {
            if (header->locks) {
                process_locks = true;
            }
            darwin_vfd_file file = {.client = client, .ofd_id = header->cwd_ofd};
            if (file.ofd_id != 0 && fs_client_ofd_info(client, file.ofd_id, &file.ino, nullptr, nullptr)) {
                darwin_unfair_lock(&vfd_lock);
                cwd_file = file;
                darwin_unfair_unlock(&vfd_lock);
            }
            for (uint32_t i = 0; i < header->fd_count; ++i) {
                file = (darwin_vfd_file){.client = client, .ofd_id = fds[i].ofd_id};
                uint32_t status = 0;
                fs_client_ofd_info(client, file.ofd_id, &file.ino, &status, nullptr);
                darwin_fd_claim(fds[i].fd);
                darwin_vfd_install_at(fds[i].fd, &file, (int)status, (fds[i].fd_flags & FD_CLOEXEC) != 0,
                                      (fds[i].fd_flags & FD_CLOFORK) != 0);
            }
        });
}

struct darwin_vfd_saved {
    darwin_vfd_file cwd;
    bool process_locks;
    uint32_t count;

    struct {
        int fd;
        darwin_vfd_file file;
        uint16_t orig_local_idx;
        uint32_t status_flags;
        int64_t offset;
        uint64_t dir_cookie;
        bool shared;
        bool locked;
        uint8_t fd_flags;
    } items[];
};

darwin_vfd_saved *darwin_vfd_save_for_replace(void) {
    drain_all();
    null_close();
    darwin_unfair_lock(&vfd_lock);
    uint32_t count = 0;
    for (int fd = 0; fd <= vfd_high; ++fd) {
        const vfd_slot *s = slot_virtual_locked(fd);
        if (s != nullptr && (s->flags & FD_CLOEXEC) == 0) {
            ++count;
        }
    }
    darwin_vfd_saved *saved = host_calloc(1, sizeof(*saved) + count * sizeof(saved->items[0]));
    if (!saved) {
        darwin_unfair_unlock(&vfd_lock);
        return nullptr;
    }
    saved->process_locks = process_locks;
    saved->cwd = cwd_file;
    cwd_file = (darwin_vfd_file){};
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
                .status_flags = ofd ? ofd->status_flags : 0,
                .offset = ofd ? ofd->offset : 0,
                .dir_cookie = ofd ? ofd->dir_cookie : 0,
                .shared = ofd ? ofd->shared : false,
                .locked = ofd ? ofd->locked : false,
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
    darwin_unfair_unlock(&vfd_lock);
    return saved;
}

void darwin_vfd_restore_after_replace(darwin_vfd_saved *saved) {
    if (!saved) {
        return;
    }
    darwin_host_paths_reset();
    darwin_unfair_lock(&vfd_lock);
    path_cache_clear_locked();
    process_locks = saved->process_locks;
    cwd_file = saved->cwd;
    darwin_unfair_unlock(&vfd_lock);
    for (uint32_t i = 0; i < saved->count; ++i) {
        darwin_fd_claim(saved->items[i].fd);
        int dup_of = -1;
        for (uint32_t j = 0; j < i; ++j) {
            if (saved->items[j].orig_local_idx == saved->items[i].orig_local_idx) {
                dup_of = saved->items[j].fd;
                break;
            }
        }
        if (dup_of >= 0) {
            darwin_fd_copy(dup_of, saved->items[i].fd, saved->items[i].fd_flags & FD_CLOFORK);
            continue;
        }
        int fd = darwin_vfd_install_at(saved->items[i].fd, &saved->items[i].file, (int)saved->items[i].status_flags,
                                       false, (saved->items[i].fd_flags & FD_CLOFORK) != 0);
        if (fd >= 0) {
            darwin_unfair_lock(&vfd_lock);
            vfd_slot *s = slot_get(fd);
            vfd_local_ofd *ofd = s ? ofd_get(s->local_idx) : nullptr;
            if (ofd && ofd->in_use) {
                ofd->offset = saved->items[i].offset;
                ofd->dir_cookie = saved->items[i].dir_cookie;
                ofd->shared = saved->items[i].shared;
                ofd->locked = saved->items[i].locked;
            }
            darwin_unfair_unlock(&vfd_lock);
        }
    }
    host_free(saved);
}

// MARK: - Any descriptor

ssize_t darwin_fd_read(int fd, void *buffer, size_t size) {
    return darwin_vfd_is_virtual(fd) ? darwin_vfd_read(fd, buffer, size) : read(fd, buffer, size);
}

ssize_t darwin_fd_write(int fd, const void *buffer, size_t size) {
    return darwin_vfd_is_virtual(fd) ? darwin_vfd_write(fd, buffer, size) : write(fd, buffer, size);
}

ssize_t darwin_fd_pread(int fd, void *buffer, size_t size, off_t offset) {
    return darwin_vfd_is_virtual(fd) ? darwin_vfd_pread(fd, buffer, size, offset) : pread(fd, buffer, size, offset);
}

off_t darwin_fd_seek(int fd, off_t offset, int whence) {
    return darwin_vfd_is_virtual(fd) ? darwin_vfd_lseek(fd, offset, whence) : lseek(fd, offset, whence);
}

int darwin_fd_truncate(int fd, off_t size) {
    return darwin_vfd_is_virtual(fd) ? darwin_vfd_ftruncate(fd, size) : ftruncate(fd, size);
}

// MARK: - DARWIN_SHIM POSIX I/O, Locks (Worker overrides where needed via WORKER_SHIM)

static ssize_t shim_read(int fd, void *buffer, size_t size) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_read(fd, buffer, size);
    }
    return darwin_fd_visible(fd) ? (read)(fd, buffer, size) : -1;
}
DARWIN_SHIM(read)

static ssize_t shim_write(int fd, const void *buffer, size_t size) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_write(fd, buffer, size);
    }
    if (!darwin_fd_visible(fd)) {
        return -1;
    }
    return (write)(fd, buffer, size);
}
DARWIN_SHIM(write)

static ssize_t shim_pread(int fd, void *buffer, size_t size, off_t offset) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_pread(fd, buffer, size, offset);
    }
    return darwin_fd_visible(fd) ? (pread)(fd, buffer, size, offset) : -1;
}
DARWIN_SHIM(pread)

static ssize_t shim_pwrite(int fd, const void *buffer, size_t size, off_t offset) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_pwrite(fd, buffer, size, offset);
    }
    return darwin_fd_visible(fd) ? (pwrite)(fd, buffer, size, offset) : -1;
}
DARWIN_SHIM(pwrite)

static ssize_t shim_readv(int fd, const struct iovec *vectors, int count) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_readv(fd, vectors, count);
    }
    return darwin_fd_visible(fd) ? (readv)(fd, vectors, count) : -1;
}
DARWIN_SHIM(readv)

static ssize_t shim_writev(int fd, const struct iovec *vectors, int count) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_writev(fd, vectors, count);
    }
    if (!darwin_fd_visible(fd)) {
        return -1;
    }
    return (writev)(fd, vectors, count);
}
DARWIN_SHIM(writev)

// The guard is only a check.
static ssize_t shim_guarded_write_np(int fd, const void *, const void *buffer, size_t size) {
    return shim_write(fd, buffer, size);
}
DARWIN_SHIM(guarded_write_np)

static ssize_t shim_guarded_pwrite_np(int fd, const void *, const void *buffer, size_t size, off_t offset) {
    return shim_pwrite(fd, buffer, size, offset);
}
DARWIN_SHIM(guarded_pwrite_np)

static ssize_t shim_guarded_writev_np(int fd, const void *, const struct iovec *vectors, int count) {
    return shim_writev(fd, vectors, count);
}
DARWIN_SHIM(guarded_writev_np)

static ssize_t shim_preadv(int fd, const struct iovec *vectors, int count, off_t offset) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_preadv(fd, vectors, count, offset);
    }
    return darwin_fd_visible(fd) ? (preadv)(fd, vectors, count, offset) : -1;
}
DARWIN_SHIM(preadv)

static ssize_t shim_pwritev(int fd, const struct iovec *vectors, int count, off_t offset) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_pwritev(fd, vectors, count, offset);
    }
    return darwin_fd_visible(fd) ? (pwritev)(fd, vectors, count, offset) : -1;
}
DARWIN_SHIM(pwritev)

static off_t shim_lseek(int fd, off_t offset, int whence) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_lseek(fd, offset, whence);
    }
    return darwin_fd_visible(fd) ? (lseek)(fd, offset, whence) : -1;
}
DARWIN_SHIM(lseek)

static int shim_ftruncate(int fd, off_t length) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_ftruncate(fd, length);
    }
    return darwin_fd_visible(fd) ? (ftruncate)(fd, length) : -1;
}
DARWIN_SHIM(ftruncate)

static int shim_fsync(int fd) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_fsync(fd, false);
    }
    return darwin_fd_visible(fd) ? (fsync)(fd) : -1;
}
DARWIN_SHIM(fsync)

static int shim_fdatasync(int fd) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_fsync(fd, false);
    }
    return darwin_fd_visible(fd) ? (fdatasync)(fd) : -1;
}
DARWIN_SHIM(fdatasync)

static int shim_flock(int fd, int operation) {
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_flock(fd, operation);
    }
    if (!darwin_fd_visible(fd)) {
        return -1;
    }
    return (flock)(fd, operation);
}
DARWIN_SHIM(flock)

static int shim_lockf(int fd, int operation, off_t size) {
    if (!darwin_vfd_is_virtual(fd)) {
        return darwin_fd_visible(fd) ? lockf(fd, operation, size) : -1;
    }
    struct flock range = {.l_type = operation == F_ULOCK ? F_UNLCK : F_WRLCK, .l_whence = SEEK_CUR, .l_len = size};
    switch (operation) {
    case F_ULOCK:
    case F_TLOCK:
        return darwin_vfd_fcntl(fd, F_SETLK, (intptr_t)&range);
    case F_LOCK:
        return darwin_vfd_fcntl(fd, F_SETLKW, (intptr_t)&range);
    case F_TEST:
        if (darwin_vfd_fcntl(fd, F_GETLK, (intptr_t)&range) != 0) {
            return -1;
        }
        return range.l_type == F_UNLCK ? 0 : shim_fail(EAGAIN);
    default:
        return shim_fail(EINVAL);
    }
}
DARWIN_SHIM(lockf)

static long shim_fpathconf(int fd, int name) {
    DARWIN_NODE(node);
    return darwin_fd_find(fd, &node, false) ? darwin_node_ops(&node)->pathconf(&node, fd, name) : -1;
}
DARWIN_SHIM(fpathconf)

// MARK: - Runner-side poll / select / pselect shims (worker/events.c overrides in worker)

static int shim_poll(struct pollfd *files, nfds_t count, int timeout) {
    if (count == 0 || !files) {
        return (poll)(files, count, timeout);
    }
    bool any_virtual = false;
    bool any_ready = false;
    for (nfds_t i = 0; i < count; ++i) {
        if (files[i].fd >= 0 && darwin_vfd_is_virtual(files[i].fd)) {
            any_virtual = true;
            if (darwin_vfd_poll_events(files[i].fd, files[i].events) != 0) {
                any_ready = true;
            }
        }
    }
    if (!any_virtual) {
        return (poll)(files, count, timeout);
    }
    struct pollfd *host = host_calloc(count, sizeof(*host));
    if (!host) {
        errno = ENOMEM;
        return -1;
    }
    for (nfds_t i = 0; i < count; ++i) {
        host[i] = files[i];
        if (host[i].fd >= 0 && darwin_vfd_is_virtual(host[i].fd)) {
            host[i].fd = -1;
            host[i].revents = 0;
        }
    }
    int n = (poll)(host, count, any_ready ? 0 : timeout);
    if (n < 0) {
        int saved = errno;
        host_free(host);
        errno = saved;
        return -1;
    }
    int ready = 0;
    for (nfds_t i = 0; i < count; ++i) {
        if (files[i].fd >= 0 && darwin_vfd_is_virtual(files[i].fd)) {
            files[i].revents = darwin_vfd_poll_events(files[i].fd, files[i].events);
        } else {
            files[i].revents = host[i].revents;
        }
        if (files[i].revents != 0) {
            ++ready;
        }
    }
    host_free(host);
    return ready;
}
DARWIN_SHIM(poll)

static int runner_pselect(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds,
                          const struct timespec *timeout, const sigset_t *mask) {
    if (nfds <= 0 || nfds > (1 << 16)) {
        return (pselect)(nfds, readfds, writefds, exceptfds, timeout, mask);
    }
    size_t words = (size_t)howmany(nfds, NFDBITS);
    bool any_virtual = false;
    bool any_ready = false;
    for (int fd = 0; fd < nfds; ++fd) {
        if (!darwin_vfd_is_virtual(fd)) {
            continue;
        }
        bool r = readfds && FD_ISSET(fd, readfds);
        bool w = writefds && FD_ISSET(fd, writefds);
        bool e = exceptfds && FD_ISSET(fd, exceptfds);
        if (r || w || e) {
            any_virtual = true;
            if (r || w) {
                any_ready = true;
            }
        }
    }
    if (!any_virtual) {
        return (pselect)(nfds, readfds, writefds, exceptfds, timeout, mask);
    }
    fd_mask *ar = host_calloc(words, sizeof(fd_mask));
    fd_mask *aw = host_calloc(words, sizeof(fd_mask));
    if (!ar || !aw) {
        host_free(ar);
        host_free(aw);
        errno = ENOMEM;
        return -1;
    }
    int host_max = 0;
    for (int fd = 0; fd < nfds; ++fd) {
        if (darwin_vfd_is_virtual(fd)) {
            if (readfds && FD_ISSET(fd, readfds)) {
                FD_SET(fd, (fd_set *)ar);
                FD_CLR(fd, readfds);
            }
            if (writefds && FD_ISSET(fd, writefds)) {
                FD_SET(fd, (fd_set *)aw);
                FD_CLR(fd, writefds);
            }
            if (exceptfds && FD_ISSET(fd, exceptfds)) {
                FD_CLR(fd, exceptfds);
            }
        } else if ((readfds && FD_ISSET(fd, readfds)) || (writefds && FD_ISSET(fd, writefds)) ||
                   (exceptfds && FD_ISSET(fd, exceptfds))) {
            host_max = fd + 1;
        }
    }
    struct timespec zero = {};
    int total = 0;
    if (host_max > 0 || !any_ready) {
        total = (pselect)(host_max, readfds, writefds, exceptfds, any_ready ? &zero : timeout, mask);
        if (total < 0) {
            int saved = errno;
            host_free(ar);
            host_free(aw);
            errno = saved;
            return -1;
        }
    }
    for (int fd = 0; fd < nfds; ++fd) {
        if (readfds && FD_ISSET(fd, (fd_set *)ar)) {
            FD_SET(fd, readfds);
            ++total;
        }
        if (writefds && FD_ISSET(fd, (fd_set *)aw)) {
            FD_SET(fd, writefds);
            ++total;
        }
    }
    host_free(ar);
    host_free(aw);
    return total;
}

static int shim_select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, struct timeval *timeout) {
    struct timespec ts;
    if (timeout) {
        if (timeout->tv_sec < 0 || timeout->tv_usec < 0 || timeout->tv_usec >= 1000000) {
            errno = EINVAL;
            return -1;
        }
        TIMEVAL_TO_TIMESPEC(timeout, &ts);
    }
    return runner_pselect(nfds, readfds, writefds, exceptfds, timeout ? &ts : nullptr, nullptr);
}
DARWIN_SHIM(select)

static int shim_pselect(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, const struct timespec *timeout,
                        const sigset_t *mask) {
    return runner_pselect(nfds, readfds, writefds, exceptfds, timeout, mask);
}
DARWIN_SHIM(pselect)

#ifndef DARWIN_WORKER
int darwin_vfd_fork_prepare(fs_transfer_ref *transfer) {
    *transfer = (fs_transfer_ref){};
    darwin_unfair_lock(&vfd_lock);
    darwin_vfd_file cwd = cwd_file;
    size_t capacity = ofd_capacity_locked();
    bool *seen = calloc(capacity, sizeof(*seen));
    fs_transfer_item *items = malloc(capacity * sizeof(*items));
    fs_client **clients = malloc(capacity * sizeof(*clients));
    int err = seen == nullptr || items == nullptr || clients == nullptr ? ENOMEM : 0;
    uint32_t count = 0;
    // The child has the descriptors already, and closes a file that several of them share once.
    for (int fd = 0; err == 0 && fd <= vfd_high; ++fd) {
        vfd_slot *s = slot_get(fd);
        if (s == nullptr || s->kind != VFD_KIND_VIRTUAL || (s->flags & FD_CLOFORK) != 0 || s->local_idx == 0 ||
            seen[s->local_idx - 1]) {
            continue;
        }
        seen[s->local_idx - 1] = true;
        if (transfer_add_locked(fd, fd, s->flags & FD_CLOEXEC, &items[count], &clients[count])) {
            ++count;
        }
    }
    darwin_unfair_unlock(&vfd_lock);
    err = err ?: transfer_prepare(FS_TRANSFER_FORK, &cwd, items, clients, count, transfer);
    free(clients);
    free(items);
    free(seen);
    fs_clients_fork_prepare();
    return err;
}

void darwin_vfd_fork_child(void) {
    vfd_lock = OS_UNFAIR_LOCK_INIT;
    process_locks = false;
    size_t chunks = ofd_chunk_count ? ofd_chunk_count : 1;
    for (size_t c = 0; c < chunks; ++c) {
        vfd_local_ofd *chunk = c == 0 ? ofd_inline : ofd_chunks[c];
        if (chunk == nullptr) {
            continue;
        }
        for (size_t i = 0; i < VFD_OFD_CHUNK_SIZE; ++i) {
            chunk[i].io_lock = OS_UNFAIR_LOCK_INIT;
        }
    }
    for (int fd = 0; fd <= vfd_high; ++fd) {
        vfd_slot *s = slot_get(fd);
        if (s != nullptr && s->kind == VFD_KIND_VIRTUAL && (s->flags & FD_CLOFORK) != 0) {
            vfd_local_ofd *ofd = ofd_get(s->local_idx);
            if (ofd && ofd->in_use && ofd->refs > 0 && --ofd->refs == 0) {
                ofd->in_use = false;
            }
            *s = (vfd_slot){};
        }
    }
    memset(thread_cwds, 0, sizeof(thread_cwds));
    thread_cwd_active = 0;
    path_cache_clear_locked();
    darwin_host_paths_fork_child();
    darwin_vfd_post_fork_reset_mmaps();
    darwin_kqueue_fork_child();
    fs_clients_fork_child();
}
#endif
