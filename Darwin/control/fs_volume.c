#include "control/fs_volume.h"

#include "control/files.h"
#include "control/fs_locks.h"
#include "shared/descriptors.h"
#include "shared/files.h"
#include "shared/log.h"

#include <copyfile.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/clock_types.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/event.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/queue.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

enum : uint32_t {
    OFFLINE_CACHE_SLOTS = 2048u,
    READ_ONLY_CACHE_SLOTS = 256u,
};

enum : uint64_t {
    COMMIT_INTERVAL_NS = 2 * NSEC_PER_SEC,
    STORE_INTERVAL_NS = 2 * NSEC_PER_SEC,
};

// The limits for copies that nobody uses.
enum : uint64_t {
    UNUSED_COPIES_MAX = 64,
    UNUSED_COPIES_SIZE_MAX = 512ull << 20,
};

// The last place of a directory that was removed while it was open.
typedef struct {
    apfs_ino_t parent;
    char name[];
} removed_directory;

typedef struct {
    apfs_ino_t ino;
    uint32_t open_count;
    uint8_t state;
    removed_directory *removed;
} fs_open_inode;

typedef struct materialized {
    struct materialized *next;
    apfs_ino_t ino;
    int fd;
    // The content when it was last stored, while host code can write to the file. It shares the blocks that are the
    // same with the file, which is how changes are found. Otherwise -1, and the image has what the file has.
    int stored;
    uint32_t readers;
    uint32_t writers;
    off_t stored_size;
    struct timespec stored_mtime;
    bool filling;
    bool storing;
    int error;
    // Since when nobody uses the copy, which stays for the next one until the file changes, and what it takes up.
    uint64_t unused_since;
    uint64_t unused_size;
    char path[PATH_MAX];
} materialized;

// The host file that stands for a directory, or for a file that is only watched. What happens to the inode happens to
// it as well, but it does not have the content.
typedef struct stand_in {
    LIST_ENTRY(stand_in) entries;
    apfs_ino_t ino;
    uint32_t holders;
    int fd;
    bool directory;
    uint32_t links;
    // Empty after the directory was removed.
    char path[PATH_MAX];
} stand_in;

enum : size_t { WATCH_BUCKETS = 256 };

struct darwin_fs_watch {
    LIST_ENTRY(darwin_fs_watch) same_bucket;
    LIST_ENTRY(darwin_fs_watch) same_watcher;
    TAILQ_ENTRY(darwin_fs_watch) with_events;
    uint64_t id;
    apfs_ino_t ino;
    uint32_t wanted;
    // What the watcher does not know yet.
    uint32_t events;
    darwin_fs_watcher *watcher;
    // Only without a client.
    darwin_fs_watch_fn callback;
    void *context;
};

struct darwin_fs_volume {
    char run_path[PATH_MAX];
    dev_t device;
    int fd;
    bool read_only;
    bool stopping;
    bool suspended;
    bool draining;
    bool idle;
    bool failure_reported;
    darwin_fs_volume_events events;
    fs_shm_header *shm;
    apfs_volume *image;

    pthread_mutex_t lock;
    _Atomic uint32_t waiters;
    pthread_cond_t resume_cond;
    pthread_cond_t copy_cond;
    pthread_cond_t notified_cond;
    bool notifying;
    pthread_t notifying_thread;

    uint32_t inode_evict_clock;
    uint32_t dentry_evict_clock;
    uint64_t next_watch_id;
    uint64_t last_commit_ns;

    fs_open_inode *open_inodes;
    size_t open_inode_live;
    size_t open_inode_tomb;
    size_t open_inode_cap;

    materialized *copies;
    LIST_HEAD(, stand_in) stand_ins;
    LIST_HEAD(, darwin_fs_writer) writers;
    // Tells when host code writes to a copy, or -1.
    int host_events;
    // Whether the last writer of a copy is gone.
    bool copies_released;
    uint64_t last_store_ns;
    LIST_HEAD(, darwin_fs_watch) watches[WATCH_BUCKETS];
    // The app itself.
    darwin_fs_watcher host;
    fs_locks *locks;
};

static uint64_t now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static bool copy_leads(const materialized *copy) {
    return copy != nullptr && copy->stored >= 0;
}

static materialized *find_copy(const darwin_fs_volume *v, apfs_ino_t ino) {
    for (materialized *copy = v->copies; copy != nullptr; copy = copy->next) {
        if (copy->ino == ino) {
            return copy;
        }
    }
    return nullptr;
}

static inline fs_shm_inode *shm_inodes(darwin_fs_volume *v) {
    return (fs_shm_inode *)((uint8_t *)v->shm + v->shm->inode_offset);
}

static inline fs_shm_dentry *shm_dentries(darwin_fs_volume *v) {
    return (fs_shm_dentry *)((uint8_t *)v->shm + v->shm->dentry_offset);
}

// MARK: - Events

static stand_in *find_stand_in(const darwin_fs_volume *v, apfs_ino_t ino) {
    stand_in *item;
    LIST_FOREACH(item, &v->stand_ins, entries) {
        if (item->ino == ino) {
            return item;
        }
    }
    return nullptr;
}

static void other_path(const char *path, uint32_t number, char other[PATH_MAX]) {
    snprintf(other, PATH_MAX, "%s.%u", path, number);
}

// Makes the kernel report the events for a host file, which stays the same.
static void touch_file(int fd, const char *path, uint32_t *links, uint32_t events) {
    char other[PATH_MAX];
    if ((events & NOTE_ATTRIB) != 0) {
        fchmod(fd, S_IRUSR | S_IWUSR);
    }
    if ((events & NOTE_RENAME) != 0) {
        other_path(path, 0, other);
        rename(path, other);
        rename(other, path);
    }
    if ((events & NOTE_DELETE) != 0) {
        if (*links == 0) {
            other_path(path, ++*links, other);
            link(path, other);
        }
        other_path(path, (*links)--, other);
        unlink(other);
    } else if ((events & NOTE_LINK) != 0) {
        other_path(path, ++*links, other);
        link(path, other);
    }
}

static void touch_directory(stand_in *item, uint32_t events) {
    char other[PATH_MAX];
    snprintf(other, sizeof(other), "%s/entry", item->path);
    if ((events & NOTE_WRITE) != 0) {
        if ((events & NOTE_LINK) != 0) {
            mkdir(other, S_IRWXU);
            rmdir(other);
        } else {
            close(open(other, O_WRONLY | O_CREAT | O_CLOEXEC, S_IRUSR | S_IWUSR));
            unlink(other);
        }
    }
    if ((events & NOTE_ATTRIB) != 0) {
        fchmod(item->fd, S_IRWXU);
    }
    if ((events & NOTE_RENAME) != 0) {
        other_path(item->path, 0, other);
        rename(item->path, other);
        rename(other, item->path);
    }
    if ((events & NOTE_DELETE) != 0) {
        rmdir(item->path);
        item->path[0] = '\0';
    }
}

static void touch_host(darwin_fs_volume *v, apfs_ino_t ino, uint32_t events) {
    stand_in *item = find_stand_in(v, ino);
    if (item == nullptr || item->path[0] == '\0') {
        return;
    }
    if (item->directory) {
        touch_directory(item, events);
        return;
    }
    if ((events & (NOTE_WRITE | NOTE_EXTEND)) != 0) {
        pwrite(item->fd, "", 1, (events & NOTE_EXTEND) != 0 ? lseek(item->fd, 0, SEEK_END) : 0);
    }
    touch_file(item->fd, item->path, &item->links, events);
}

static void post(darwin_fs_volume *v, apfs_ino_t ino, uint32_t events) {
    touch_host(v, ino, events);
    darwin_fs_watch *watch;
    LIST_FOREACH(watch, &v->watches[fs_hash_u64(ino) % WATCH_BUCKETS], same_bucket) {
        if (watch->ino != ino || (watch->wanted & events) == 0) {
            continue;
        }
        // XNU tells all that an operation did to those who asked for a part of it (xnu-12377.1.9, bsd/vfs/vfs_vnops.c,
        // filt_vnode_common), and that a file grew apart from the rest.
        uint32_t told = watch->wanted & events & NOTE_EXTEND;
        if ((watch->wanted & events & ~NOTE_EXTEND) != 0) {
            told |= events & ~NOTE_EXTEND;
        }
        darwin_fs_watcher *watcher = watch->watcher;
        if (watch->events == 0) {
            if (TAILQ_EMPTY(&watcher->with_events) && watcher->fd >= 0) {
                send(watcher->fd, &(uint8_t){1}, 1, MSG_DONTWAIT);
            }
            TAILQ_INSERT_TAIL(&watcher->with_events, watch, with_events);
        }
        watch->events |= told;
    }
}

static bool watched(const darwin_fs_volume *v, apfs_ino_t ino) {
    const darwin_fs_watch *watch;
    LIST_FOREACH(watch, &v->watches[fs_hash_u64(ino) % WATCH_BUCKETS], same_bucket) {
        if (watch->ino == ino) {
            return true;
        }
    }
    return false;
}

static bool noticed(const darwin_fs_volume *v, apfs_ino_t ino) {
    return watched(v, ino) || find_stand_in(v, ino) != nullptr;
}

// Watches what host code writes to the copy as long as someone wants to know.
static void copy_watch(darwin_fs_volume *v, const materialized *copy) {
    if (v->host_events < 0 || !copy_leads(copy)) {
        return;
    }
    struct kevent change;
    EV_SET(&change, copy->fd, EVFILT_VNODE, noticed(v, copy->ino) ? EV_ADD | EV_CLEAR : EV_DELETE,
           NOTE_WRITE | NOTE_EXTEND, 0, (void *)(uintptr_t)copy->ino);
    kevent(v->host_events, &change, 1, nullptr, 0, nullptr);
}

// Posts what host code did, except to `known`, whose watchers know.
static void take_host_events(darwin_fs_volume *v, apfs_ino_t known) {
    struct kevent events[16];
    int count;
    while (v->host_events >= 0 &&
           (count = kevent(v->host_events, nullptr, 0, events, howmany(sizeof(events), sizeof(*events)),
                           &(struct timespec){})) > 0) {
        for (int i = 0; i < count; ++i) {
            apfs_ino_t ino = (apfs_ino_t)(uintptr_t)events[i].udata;
            if (noticed(v, ino) && ino != known) {
                post(v, ino, events[i].fflags);
            } else if (ino != known) {
                copy_watch(v, find_copy(v, ino));
            }
        }
    }
}

int darwin_fs_volume_host_events(const darwin_fs_volume *v) {
    return v->host_events;
}

void darwin_fs_volume_take_host_events(darwin_fs_volume *v) {
    take_host_events(v, 0);
}

static uint32_t take_events(darwin_fs_watch *watch) {
    uint32_t events = watch->events;
    watch->events = 0;
    TAILQ_REMOVE(&watch->watcher->with_events, watch, with_events);
    return events;
}

static void notify_host(darwin_fs_volume *v) {
    if (TAILQ_EMPTY(&v->host.with_events) || v->notifying) {
        return;
    }
    v->notifying = true;
    v->notifying_thread = pthread_self();
    darwin_fs_watch *watch;
    while ((watch = TAILQ_FIRST(&v->host.with_events)) != nullptr) {
        darwin_fs_watch copy = *watch;
        take_events(watch);
        pthread_mutex_unlock(&v->lock);
        copy.callback(copy.context, copy.ino, copy.events);
        pthread_mutex_lock(&v->lock);
    }
    v->notifying = false;
    pthread_cond_broadcast(&v->notified_cond);
}

void darwin_fs_watcher_init(darwin_fs_watcher *watcher, int fd) {
    watcher->fd = fd;
    LIST_INIT(&watcher->watches);
    TAILQ_INIT(&watcher->with_events);
}

static darwin_fs_watch *watch_add(darwin_fs_volume *v, darwin_fs_watcher *watcher, apfs_ino_t ino, uint32_t wanted,
                                  uint64_t id) {
    darwin_fs_watch *watch = calloc(1, sizeof(*watch));
    if (watch != nullptr) {
        watch->id = id;
        watch->ino = ino;
        watch->wanted = wanted;
        watch->watcher = watcher;
        LIST_INSERT_HEAD(&v->watches[fs_hash_u64(ino) % WATCH_BUCKETS], watch, same_bucket);
        LIST_INSERT_HEAD(&watcher->watches, watch, same_watcher);
        copy_watch(v, find_copy(v, ino));
    }
    return watch;
}

static void watch_remove(darwin_fs_watch *watch) {
    if (watch->events != 0) {
        take_events(watch);
    }
    LIST_REMOVE(watch, same_bucket);
    LIST_REMOVE(watch, same_watcher);
    free(watch);
}

static uint64_t timespec_ns(const struct timespec *time) {
    return (uint64_t)time->tv_sec * NSEC_PER_SEC + (uint64_t)time->tv_nsec;
}

// Host code can change the copy at any time, so what it says about itself is what holds.
static void copy_overlay(const materialized *copy, apfs_stat *stat) {
    struct stat host;
    if (fstat(copy->fd, &host) != 0) {
        return;
    }
    stat->size = (uint64_t)host.st_size;
    if (!darwin_same_time(host.st_mtimespec, copy->stored_mtime)) {
        stat->mod_ns = timespec_ns(&host.st_mtimespec);
    }
}

// MARK: - Caches of the clients

typedef enum {
    SHM_EXT_PRESERVE = 0,
    SHM_EXT_REFRESH = 1,
    SHM_EXT_CLEAR = 2,
} shm_ext_mode;

static void shm_publish_inode(darwin_fs_volume *v, apfs_ino_t ino, const apfs_stat *st_in, shm_ext_mode ext_mode) {
    if (v->shm == nullptr || ino == 0) {
        return;
    }
    apfs_stat st;
    if (st_in != nullptr) {
        st = *st_in;
    } else if (apfs_getattr(v->image, ino, &st) != 0) {
        return;
    }
    const materialized *copy = find_copy(v, ino);
    uint32_t flags = (st.flags & APFS_STAT_NO_XATTR) != 0 ? FS_INO_NO_XATTR : 0;
    if (copy_leads(copy)) {
        flags |= FS_INO_MATERIALIZED;
        copy_overlay(copy, &st);
    }
    fs_shm_inode *table = shm_inodes(v);
    uint32_t base = fs_inode_bucket(v->shm, ino) * FS_INODE_WAYS;
    fs_shm_inode *slot = nullptr;
    for (uint32_t w = 0; w < FS_INODE_WAYS; ++w) {
        if (table[base + w].ino == ino) {
            slot = &table[base + w];
            break;
        }
        if (slot == nullptr && table[base + w].ino == 0) {
            slot = &table[base + w];
        }
    }
    if (slot == nullptr) {
        slot = &table[base + (v->inode_evict_clock++ % FS_INODE_WAYS)];
    }
    bool existing = slot->ino == ino;
    apfs_extent exts[FS_INODE_EXTENTS_MAX + 1];
    size_t ext_count = 0;
    bool keep_extents = false;
    if (S_ISREG(st.mode) && !copy_leads(copy)) {
        if (st.size == 0 && st.alloced_size == 0) {
            flags |= FS_INO_EXTENTS_COMPLETE;
        } else if (ext_mode == SHM_EXT_PRESERVE) {
            if (existing) {
                keep_extents = true;
                flags |= slot->flags & FS_INO_EXTENTS_COMPLETE;
            }
        } else if (ext_mode == SHM_EXT_REFRESH) {
            if (existing && (slot->flags & FS_INO_EXTENTS_COMPLETE) != 0) {
                keep_extents = true;
                flags |= FS_INO_EXTENTS_COMPLETE;
            } else if (apfs_get_extents(v->image, ino, 0, exts, FS_INODE_EXTENTS_MAX + 1, &ext_count) == 0) {
                if (ext_count <= FS_INODE_EXTENTS_MAX) {
                    flags |= FS_INO_EXTENTS_COMPLETE;
                } else {
                    ext_count = FS_INODE_EXTENTS_MAX;
                }
            }
        }
    }
    uint64_t seq = atomic_load_explicit(&slot->seq, memory_order_relaxed);
    atomic_store_explicit(&slot->seq, seq + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
    slot->ino = ino;
    slot->flags = flags;
    slot->st = st;
    if (!keep_extents) {
        slot->extent_count = (uint32_t)ext_count;
        if (ext_count > 0) {
            memcpy(slot->extents, exts, ext_count * sizeof(apfs_extent));
        }
    }
    atomic_store_explicit(&slot->seq, seq + 2, memory_order_release);
}

static void shm_clear_inode_extents(darwin_fs_volume *v, apfs_ino_t ino) {
    if (v->shm == nullptr || ino == 0) {
        return;
    }
    fs_shm_inode *table = shm_inodes(v);
    uint32_t base = fs_inode_bucket(v->shm, ino) * FS_INODE_WAYS;
    for (uint32_t w = 0; w < FS_INODE_WAYS; ++w) {
        fs_shm_inode *slot = &table[base + w];
        if (slot->ino == ino) {
            if (slot->extent_count == 0 && (slot->flags & FS_INO_EXTENTS_COMPLETE) == 0) {
                return;
            }
            uint64_t seq = atomic_load_explicit(&slot->seq, memory_order_relaxed);
            atomic_store_explicit(&slot->seq, seq + 1, memory_order_relaxed);
            atomic_thread_fence(memory_order_seq_cst);
            slot->flags &= ~FS_INO_EXTENTS_COMPLETE;
            slot->extent_count = 0;
            atomic_store_explicit(&slot->seq, seq + 2, memory_order_release);
            return;
        }
    }
}

static void shm_set_inode_no_xattr(darwin_fs_volume *v, apfs_ino_t ino, bool no_xattr) {
    if (v->shm == nullptr || ino == 0) {
        return;
    }
    fs_shm_inode *table = shm_inodes(v);
    uint32_t base = fs_inode_bucket(v->shm, ino) * FS_INODE_WAYS;
    for (uint32_t w = 0; w < FS_INODE_WAYS; ++w) {
        fs_shm_inode *slot = &table[base + w];
        if (slot->ino == ino) {
            uint32_t next = no_xattr ? (slot->flags | FS_INO_NO_XATTR) : (slot->flags & ~FS_INO_NO_XATTR);
            if (next == slot->flags) {
                return;
            }
            uint64_t seq = atomic_load_explicit(&slot->seq, memory_order_relaxed);
            atomic_store_explicit(&slot->seq, seq + 1, memory_order_relaxed);
            atomic_thread_fence(memory_order_seq_cst);
            slot->flags = next;
            atomic_store_explicit(&slot->seq, seq + 2, memory_order_release);
            return;
        }
    }
}

static bool shm_lookup_dentry(darwin_fs_volume *v, apfs_ino_t dir_ino, const char *name, size_t len,
                              apfs_ino_t *target_out, uint8_t *dtype_out) {
    if (v->shm == nullptr || dir_ino == 0 || len == 0 || len > FS_DENTRY_NAME_MAX) {
        return false;
    }
    bool ci = v->shm->case_insensitive != 0;
    uint32_t hash22 = apfs_name_hash(name, len, ci);
    const fs_shm_dentry *table = shm_dentries(v);
    uint32_t base = fs_dentry_bucket(v->shm, dir_ino, hash22) * FS_DENTRY_WAYS;
    for (uint32_t w = 0; w < FS_DENTRY_WAYS; ++w) {
        const fs_shm_dentry *cand = &table[base + w];
        if (cand->valid && cand->dir_ino == dir_ino && cand->name_hash22 == hash22 &&
            apfs_name_cmp(cand->name, cand->name_len, name, len, ci) == 0) {
            *target_out = cand->target_ino;
            *dtype_out = cand->dtype;
            return true;
        }
    }
    return false;
}

static void shm_invalidate_inode(darwin_fs_volume *v, apfs_ino_t ino) {
    if (v->shm == nullptr || ino == 0) {
        return;
    }
    fs_shm_inode *table = shm_inodes(v);
    uint32_t base = fs_inode_bucket(v->shm, ino) * FS_INODE_WAYS;
    for (uint32_t w = 0; w < FS_INODE_WAYS; ++w) {
        fs_shm_inode *slot = &table[base + w];
        if (slot->ino == ino) {
            uint64_t seq = atomic_load_explicit(&slot->seq, memory_order_relaxed);
            atomic_store_explicit(&slot->seq, seq + 1, memory_order_relaxed);
            atomic_thread_fence(memory_order_seq_cst);
            slot->ino = 0;
            atomic_store_explicit(&slot->seq, seq + 2, memory_order_release);
        }
    }
}

static void shm_publish_dentry(darwin_fs_volume *v, apfs_ino_t dir_ino, const char *name, size_t len,
                               apfs_ino_t target_ino, uint8_t dtype) {
    if (v->shm == nullptr || dir_ino == 0 || len == 0 || len > FS_DENTRY_NAME_MAX) {
        return;
    }
    bool ci = v->shm->case_insensitive != 0;
    uint32_t hash22 = apfs_name_hash(name, len, ci);
    fs_shm_dentry *table = shm_dentries(v);
    uint32_t base = fs_dentry_bucket(v->shm, dir_ino, hash22) * FS_DENTRY_WAYS;
    fs_shm_dentry *slot = nullptr;
    for (uint32_t w = 0; w < FS_DENTRY_WAYS; ++w) {
        fs_shm_dentry *cand = &table[base + w];
        if (cand->valid && cand->dir_ino == dir_ino && cand->name_hash22 == hash22 &&
            apfs_name_cmp(cand->name, cand->name_len, name, len, ci) == 0) {
            slot = cand;
            break;
        }
        if (slot == nullptr && !cand->valid) {
            slot = cand;
        }
    }
    if (slot == nullptr) {
        slot = &table[base + (v->dentry_evict_clock++ % FS_DENTRY_WAYS)];
    }
    uint64_t seq = atomic_load_explicit(&slot->seq, memory_order_relaxed);
    atomic_store_explicit(&slot->seq, seq + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
    slot->dir_ino = dir_ino;
    slot->target_ino = target_ino;
    slot->name_hash22 = hash22;
    slot->name_len = (uint16_t)len;
    slot->dtype = dtype;
    slot->valid = 1;
    memcpy(slot->name, name, len);
    slot->name[len] = '\0';
    atomic_store_explicit(&slot->seq, seq + 2, memory_order_release);
}

static void shm_paths_changed(darwin_fs_volume *v, bool directories) {
    if (v->shm == nullptr) {
        return;
    }
    atomic_fetch_add_explicit(&v->shm->path_gen, 1, memory_order_release);
    if (directories) {
        atomic_fetch_add_explicit(&v->shm->dir_path_gen, 1, memory_order_release);
    }
}

// MARK: - Open inodes

static int open_inode_rehash(darwin_fs_volume *v, size_t new_cap) {
    fs_open_inode *nt = calloc(new_cap, sizeof(*nt));
    if (nt == nullptr) {
        return -ENOMEM;
    }
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < v->open_inode_cap; ++i) {
        if (v->open_inodes[i].state != 1) {
            continue;
        }
        size_t pos = (size_t)fs_hash_u64(v->open_inodes[i].ino) & mask;
        while (nt[pos].state == 1) {
            pos = (pos + 1) & mask;
        }
        nt[pos] = v->open_inodes[i];
    }
    free(v->open_inodes);
    v->open_inodes = nt;
    v->open_inode_cap = new_cap;
    v->open_inode_tomb = 0;
    return 0;
}

int darwin_fs_hold(darwin_fs_volume *v, apfs_ino_t ino) {
    if (v->open_inode_cap == 0 || (v->open_inode_live + v->open_inode_tomb + 1) * 10 >= v->open_inode_cap * 6) {
        size_t new_cap = v->open_inode_cap ? v->open_inode_cap : 128;
        if (v->open_inode_live * 10 >= new_cap * 5) {
            new_cap *= 2;
        }
        int err = open_inode_rehash(v, new_cap);
        if (err < 0) {
            return err;
        }
    }
    size_t mask = v->open_inode_cap - 1;
    size_t pos = (size_t)fs_hash_u64(ino) & mask;
    size_t first_tomb = SIZE_MAX;
    for (;;) {
        fs_open_inode *e = &v->open_inodes[pos];
        if (e->state == 0) {
            size_t dst = first_tomb != SIZE_MAX ? first_tomb : pos;
            if (first_tomb != SIZE_MAX) {
                --v->open_inode_tomb;
            }
            v->open_inodes[dst] = (fs_open_inode){.ino = ino, .open_count = 1, .state = 1};
            ++v->open_inode_live;
            return 0;
        }
        if (e->state == 1 && e->ino == ino) {
            ++e->open_count;
            return 0;
        }
        if (e->state == 2 && first_tomb == SIZE_MAX) {
            first_tomb = pos;
        }
        pos = (pos + 1) & mask;
    }
}

static fs_open_inode *open_inode_find(const darwin_fs_volume *v, apfs_ino_t ino) {
    if (v->open_inode_cap == 0) {
        return nullptr;
    }
    size_t mask = v->open_inode_cap - 1;
    for (size_t pos = (size_t)fs_hash_u64(ino) & mask;; pos = (pos + 1) & mask) {
        fs_open_inode *entry = &v->open_inodes[pos];
        if (entry->state == 0) {
            return nullptr;
        }
        if (entry->state == 1 && entry->ino == ino) {
            return entry;
        }
    }
}

static void open_inode_end(darwin_fs_volume *v, fs_open_inode *entry) {
    apfs_ino_t ino = entry->ino;
    free(entry->removed);
    *entry = (fs_open_inode){.state = 2};
    --v->open_inode_live;
    ++v->open_inode_tomb;
    apfs_stat stat;
    if (apfs_getattr(v->image, ino, &stat) == 0 && (stat.flags & APFS_STAT_ORPHAN) != 0) {
        apfs_reap_orphan(v->image, ino);
        shm_invalidate_inode(v, ino);
    }
}

void darwin_fs_unhold(darwin_fs_volume *v, apfs_ino_t ino) {
    fs_open_inode *entry = open_inode_find(v, ino);
    // The image may belong to another process while the volume is suspended.
    if (entry != nullptr && --entry->open_count == 0 && !v->suspended) {
        open_inode_end(v, entry);
    }
}

// MARK: - Engine hooks

static bool hook_is_inode_open(void *ctx, apfs_ino_t ino) {
    const fs_open_inode *entry = open_inode_find(ctx, ino);
    return entry != nullptr && entry->open_count > 0;
}

static void hook_on_extents_changed(void *ctx, apfs_ino_t ino) {
    shm_clear_inode_extents(ctx, ino);
}

static void hook_on_commit(void *ctx, apfs_xid_t committed_xid) {
    darwin_fs_volume *v = ctx;
    (void)committed_xid;
    v->last_commit_ns = now_ns();
    if (v->shm != nullptr) {
        atomic_fetch_add_explicit(&v->shm->global_gen, 1, memory_order_release);
    }
}

// MARK: - Materialized files

static void copy_free(materialized *copy) {
    close(copy->fd);
    if (copy->stored >= 0) {
        close(copy->stored);
    }
    unlink(copy->path);
    free(copy);
}

// Returns a file without a name that shares the blocks of `fd`.
static int snapshot(const darwin_fs_volume *v, apfs_ino_t ino, int fd) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/mmap/%llu.snapshot", v->run_path, (unsigned long long)ino);
    if (fclonefileat(fd, AT_FDCWD, path, 0) != 0) {
        return -errno;
    }
    int result = open(path, O_RDONLY | O_CLOEXEC);
    if (result < 0) {
        result = -errno;
    }
    unlink(path);
    return result;
}

// Whether an operation in the middle of `storing` a file, or of another one, can go on. The volume is only suspended
// once everything is stored.
static int wait_available(darwin_fs_volume *v, bool storing) {
    while ((v->suspended || (v->draining && !storing)) && !v->stopping) {
        pthread_cond_wait(&v->resume_cond, &v->lock);
    }
    return v->stopping && !v->draining ? -EIO : 0;
}

// Takes the lock back after darwin_fs_volume_unlock in the middle of an operation.
static int relock(darwin_fs_volume *v, bool storing) {
    darwin_fs_volume_lock_suspended(v);
    return wait_available(v, storing);
}

static bool has_failed(const darwin_fs_volume *v) {
    int err = apfs_error(v->image);
    return err != 0 && err != -ENOSPC;
}

static int copy_range(darwin_fs_volume *v, apfs_ino_t ino, int fd, uint8_t *buffer, off_t start, off_t end) {
    int err = 0;
    while (err == 0 && start < end) {
        size_t length = (size_t)MIN(end - start, (off_t)FS_RING_SLOT_DATA);
        if (fd < 0) {
            memset(buffer, 0, length);
        } else {
            ssize_t n = pread(fd, buffer, length, start);
            if (n <= 0) {
                return n < 0 ? -errno : -EIO;
            }
            length = (size_t)n;
        }
        err = relock(v, true);
        ssize_t written = err < 0 ? err : apfs_pwrite(v->image, ino, buffer, length, (uint64_t)start, nullptr);
        darwin_fs_volume_unlock(v);
        if (written <= 0) {
            return written < 0 ? (int)written : -EIO;
        }
        start += written;
    }
    return err;
}

// Finds the part of the file from `offset` on that has data, both of which are `size` at the end. lseek takes long for
// a fragmented file, which is why it only runs when `end` of the last part is behind.
static void next_data(int fd, off_t offset, off_t size, off_t *start, off_t *end) {
    if (offset >= *end) {
        *start = lseek(fd, offset, SEEK_DATA);
        *end = *start < 0 ? -1 : lseek(fd, *start, SEEK_HOLE);
        *start = *start < 0 ? size : MIN(*start, size);
        *end = *end < 0 ? size : MIN(*end, size);
    }
    *start = MAX(*start, offset);
}

// Returns how far `left` and `right` have the same blocks from `offset` on, or else how far they have different ones.
static off_t compare_blocks(int left, int right, off_t offset, off_t length, bool *same) {
    struct log2phys blocks[2] = {
        {.l2p_contigbytes = length, .l2p_devoffset = offset},
        {.l2p_contigbytes = length, .l2p_devoffset = offset},
    };
    if (fcntl(left, F_LOG2PHYS_EXT, &blocks[0]) != 0 || fcntl(right, F_LOG2PHYS_EXT, &blocks[1]) != 0 ||
        blocks[0].l2p_contigbytes <= 0 || blocks[1].l2p_contigbytes <= 0) {
        *same = false;
        return length;
    }
    *same = blocks[0].l2p_devoffset == blocks[1].l2p_devoffset;
    return MIN(length, MIN(blocks[0].l2p_contigbytes, blocks[1].l2p_contigbytes));
}

// Stores what changed in the file from `stored` to `current`. The caller does not have the lock.
static int store_changes(darwin_fs_volume *v, apfs_ino_t ino, int stored, int current, off_t size, bool *changed) {
    uint8_t *buffer = malloc(FS_RING_SLOT_DATA);
    if (buffer == nullptr) {
        return -ENOMEM;
    }
    int err = 0;
    off_t start = 0, end = 0, old_start = 0, old_end = 0;
    for (off_t offset = 0; err == 0 && offset < size;) {
        next_data(current, offset, size, &start, &end);
        next_data(stored, offset, size, &old_start, &old_end);
        if (offset < start) {
            // A hole.
            off_t stop = MIN(start, old_end);
            if (old_start < stop) {
                err = copy_range(v, ino, -1, buffer, old_start, stop);
                *changed = true;
            }
            offset = old_start < start ? stop : start;
            continue;
        }
        bool same = false;
        off_t length = offset < old_start ? MIN(end, old_start) - offset
                                          : compare_blocks(stored, current, offset, MIN(end, old_end) - offset, &same);
        if (!same) {
            err = copy_range(v, ino, current, buffer, offset, offset + length);
            *changed = true;
        }
        offset += length;
    }
    free(buffer);
    return err;
}

// Whether the file changed since it was stored. Writes through a mapping do not change the modification time, but once
// the kernel stores their pages, the file no longer shares all of its blocks with `stored`.
static int copy_changed(const materialized *copy, bool *changed) {
    struct {
        uint32_t length;
        off_t private_size;
    } __attribute__((aligned(4), packed)) attributes;
    struct attrlist request = {.bitmapcount = ATTR_BIT_MAP_COUNT, .forkattr = ATTR_CMNEXT_PRIVATESIZE};
    struct stat host;
    if (fsync(copy->fd) != 0 || fstat(copy->fd, &host) != 0 ||
        fgetattrlist(copy->fd, &request, &attributes, sizeof(attributes), FSOPT_ATTR_CMN_EXTENDED) != 0) {
        return -errno;
    }
    *changed = host.st_size != copy->stored_size || !darwin_same_time(host.st_mtimespec, copy->stored_mtime) ||
               attributes.private_size != 0;
    return 0;
}

// Whether nobody can read the file any more.
static bool copy_dead(darwin_fs_volume *v, const materialized *copy) {
    apfs_stat stat;
    return copy->readers + copy->writers == 0 && open_inode_find(v, copy->ino)->open_count == 1 &&
           apfs_getattr(v->image, copy->ino, &stat) == 0 && (stat.flags & APFS_STAT_ORPHAN) != 0;
}

// Stores what host code wrote. Lets go of the lock meanwhile.
static int copy_store(darwin_fs_volume *v, materialized *copy) {
    if (copy_dead(v, copy)) {
        return 0;
    }
    darwin_fs_volume_unlock(v);
    bool changed = false;
    struct stat host;
    int current = -1;
    int err = copy_changed(copy, &changed);
    if (changed) {
        current = snapshot(v, copy->ino, copy->fd);
        err = current < 0 ? current : fstat(current, &host) != 0 ? -errno : 0;
    }
    err = relock(v, true) ?: err;
    if (current < 0) {
        return err;
    }
    changed = false;
    apfs_stat stat;
    err = err ?: apfs_getattr(v->image, copy->ino, &stat);
    if (err == 0 && stat.size != (uint64_t)host.st_size) {
        err = apfs_setattr(v->image, copy->ino, APFS_SETATTR_SIZE, &(apfs_stat){.size = (uint64_t)host.st_size});
        changed = true;
    }
    if (err == 0) {
        darwin_fs_volume_unlock(v);
        err = store_changes(v, copy->ino, copy->stored, current, host.st_size, &changed);
        err = relock(v, true) ?: err;
    }
    changed = changed || !darwin_same_time(host.st_mtimespec, copy->stored_mtime);
    if (err == 0 && changed) {
        err = apfs_setattr(v->image, copy->ino, APFS_SETATTR_MTIME,
                           &(apfs_stat){.mod_ns = timespec_ns(&host.st_mtimespec)});
    }
    if (err < 0) {
        close(current);
        return err;
    }
    close(copy->stored);
    copy->stored = current;
    copy->stored_size = host.st_size;
    copy->stored_mtime = host.st_mtimespec;
    if (changed) {
        shm_publish_inode(v, copy->ino, nullptr, SHM_EXT_CLEAR);
    }
    return 0;
}

static void copy_stored(darwin_fs_volume *v, materialized *copy) {
    copy->storing = false;
    pthread_cond_broadcast(&v->copy_cond);
}

// Finds the copy of `ino` once no operation is in the middle of it.
static int copy_settled(darwin_fs_volume *v, apfs_ino_t ino, bool storing, materialized **out) {
    int err;
    while ((err = wait_available(v, storing)) == 0 && (*out = find_copy(v, ino)) != nullptr &&
           ((*out)->filling || (*out)->storing)) {
        pthread_cond_wait(&v->copy_cond, &v->lock);
    }
    return err;
}

static int copy_sync(darwin_fs_volume *v, apfs_ino_t ino, bool storing) {
    materialized *copy;
    int err = copy_settled(v, ino, storing, &copy);
    if (err < 0 || !copy_leads(copy)) {
        return err;
    }
    copy->storing = true;
    err = copy_store(v, copy);
    copy_stored(v, copy);
    return err;
}

// Lets host code write to the copy. Lets go of the lock meanwhile, when changes
// of others reach both the image and the copy.
static int copy_lead(darwin_fs_volume *v, materialized *copy) {
    copy->filling = true;
    darwin_fs_volume_unlock(v);
    struct stat host;
    int stored = snapshot(v, copy->ino, copy->fd);
    int err = stored < 0 ? stored : fstat(stored, &host) != 0 ? -errno : 0;
    err = relock(v, false) ?: err;
    copy->filling = false;
    pthread_cond_broadcast(&v->copy_cond);
    if (err < 0) {
        if (stored >= 0) {
            close(stored);
        }
        return err;
    }
    copy->stored = stored;
    copy->stored_size = host.st_size;
    copy->stored_mtime = host.st_mtimespec;
    copy_watch(v, copy);
    shm_publish_inode(v, copy->ino, nullptr, SHM_EXT_CLEAR);
    return 0;
}

static bool copy_idle(const materialized *copy) {
    return copy != nullptr && copy->readers + copy->writers == 0 && !copy->filling && !copy->storing;
}

static void copy_drop(darwin_fs_volume *v, materialized *copy) {
    materialized **link = &v->copies;
    while (*link != copy) {
        link = &(*link)->next;
    }
    *link = copy->next;
    apfs_ino_t ino = copy->ino;
    copy_free(copy);
    shm_publish_inode(v, ino, nullptr, SHM_EXT_CLEAR);
    darwin_fs_unhold(v, ino);
}

static void copies_trim(darwin_fs_volume *v) {
    for (;;) {
        uint64_t count = 0;
        uint64_t size = 0;
        materialized *oldest = nullptr;
        for (materialized *copy = v->copies; copy != nullptr; copy = copy->next) {
            if (copy->unused_since == 0) {
                continue;
            }
            ++count;
            size += copy->unused_size;
            if (oldest == nullptr || copy->unused_since < oldest->unused_since) {
                oldest = copy;
            }
        }
        if (count <= UNUSED_COPIES_MAX && size <= UNUSED_COPIES_SIZE_MAX) {
            return;
        }
        copy_drop(v, oldest);
    }
}

// Finds the copy that changes of the content have to reach as well.
static materialized *copy_to_change(darwin_fs_volume *v, apfs_ino_t ino) {
    materialized *copy = find_copy(v, ino);
    if (copy != nullptr && copy->unused_since != 0) {
        copy_drop(v, copy);
        return nullptr;
    }
    return copy;
}

// Lets go of the copy if nobody holds it, except for one with changes that the image may not have.
static void copy_reclaim(darwin_fs_volume *v, materialized *copy) {
    // The image may belong to another process now. darwin_fs_volume_resume makes up for it.
    if (v->suspended || copy_leads(copy)) {
        v->copies_released = true;
        return;
    }
    if (!copy_idle(copy)) {
        return;
    }
    apfs_stat stat;
    struct stat host;
    if (copy->error != 0 || apfs_getattr(v->image, copy->ino, &stat) != 0 || (stat.flags & APFS_STAT_ORPHAN) != 0 ||
        fstat(copy->fd, &host) != 0) {
        copy_drop(v, copy);
        return;
    }
    copy->unused_since = copy->unused_since ?: now_ns();
    copy->unused_size = (uint64_t)host.st_blocks * S_BLKSIZE;
    copies_trim(v);
}

static int copy_make(darwin_fs_volume *v, apfs_ino_t ino, const char *path, materialized **out) {
    materialized *copy = calloc(1, sizeof(*copy));
    if (copy == nullptr) {
        return -ENOMEM;
    }
    copy->fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    int err = copy->fd < 0 ? -errno : darwin_fs_hold(v, ino);
    if (err < 0) {
        if (copy->fd >= 0) {
            close(copy->fd);
        }
        free(copy);
        return err;
    }
    copy->ino = ino;
    copy->stored = -1;
    strlcpy(copy->path, path, sizeof(copy->path));
    copy->next = v->copies;
    v->copies = copy;
    *out = copy;
    return 0;
}

static int copy_set_times(const materialized *copy, const apfs_stat *stat) {
    const struct timespec times[2] = {
        {.tv_sec = (time_t)(stat->access_ns / NSEC_PER_SEC), .tv_nsec = (long)(stat->access_ns % NSEC_PER_SEC)},
        {.tv_sec = (time_t)(stat->mod_ns / NSEC_PER_SEC), .tv_nsec = (long)(stat->mod_ns % NSEC_PER_SEC)},
    };
    return futimens(copy->fd, times) == 0 ? 0 : -errno;
}

// Others can change the file meanwhile, which reaches both the image and the copy.
static int copy_fill(darwin_fs_volume *v, const materialized *copy) {
    uint8_t *buffer = malloc(FS_RING_SLOT_DATA);
    if (buffer == nullptr) {
        return -ENOMEM;
    }
    apfs_stat stat;
    int err;
    for (uint64_t offset = 0; (err = apfs_getattr(v->image, copy->ino, &stat)) == 0 && offset < stat.size;) {
        err = apfs_seek_data_hole(v->image, copy->ino, offset, false, &offset);
        if (err < 0) {
            err = err == -ENXIO ? 0 : err;
            break;
        }
        ssize_t n = apfs_pread(v->image, copy->ino, buffer, MIN(stat.size - offset, FS_RING_SLOT_DATA), offset);
        if (n <= 0) {
            err = n < 0 ? (int)n : -EIO;
            break;
        }
        if (pwrite(copy->fd, buffer, (size_t)n, (off_t)offset) != n) {
            err = -errno;
            break;
        }
        offset += (uint64_t)n;
        darwin_fs_volume_yield(v);
        if ((err = wait_available(v, false)) < 0) {
            break;
        }
    }
    free(buffer);
    if (err == 0 && ftruncate(copy->fd, (off_t)stat.size) != 0) {
        err = -errno;
    }
    return err < 0 ? err : copy_set_times(copy, &stat);
}

static int copies_list(const darwin_fs_volume *v, apfs_ino_t **inos, size_t *count) {
    *count = 0;
    for (const materialized *copy = v->copies; copy != nullptr; copy = copy->next) {
        ++*count;
    }
    *inos = *count > 0 ? malloc(*count * sizeof(**inos)) : nullptr;
    if (*count > 0 && *inos == nullptr) {
        return -ENOMEM;
    }
    apfs_ino_t *next = *inos;
    for (const materialized *copy = v->copies; copy != nullptr; copy = copy->next) {
        *next++ = copy->ino;
    }
    return 0;
}

bool darwin_fs_volume_copies_due(const darwin_fs_volume *v) {
    if (v->suspended) {
        return false;
    }
    bool due = v->copies_released;
    if (now_ns() - v->last_store_ns >= STORE_INTERVAL_NS) {
        for (const materialized *copy = v->copies; !due && copy != nullptr; copy = copy->next) {
            due = copy_leads(copy);
        }
    }
    return due;
}

void darwin_fs_volume_store_copies(darwin_fs_volume *v) {
    apfs_ino_t *inos;
    size_t count;
    v->copies_released = false;
    v->last_store_ns = now_ns();
    if (v->suspended || v->draining || copies_list(v, &inos, &count) < 0) {
        return;
    }
    for (size_t i = 0; i < count && !v->suspended && !v->draining; ++i) {
        bool idle = copy_idle(find_copy(v, inos[i]));
        int err = copy_sync(v, inos[i], false);
        materialized *copy = find_copy(v, inos[i]);
        if (err < 0 || !idle || !copy_idle(copy)) {
            continue;
        }
        if (copy_leads(copy)) {
            bool changed = true;
            if (!copy_dead(v, copy) && (copy_changed(copy, &changed) < 0 || changed)) {
                continue;
            }
            close(copy->stored);
            copy->stored = -1;
            shm_publish_inode(v, copy->ino, nullptr, SHM_EXT_CLEAR);
        }
        copy_reclaim(v, copy);
    }
    free(inos);
}

int darwin_fs_materialize(darwin_fs_volume *v, apfs_ino_t ino, bool writable, char path[PATH_MAX], uint64_t *size) {
    materialized *copy = find_copy(v, ino);
    uint32_t *holders;
    int err;
    if (copy != nullptr) {
        ++*(holders = writable ? &copy->writers : &copy->readers);
        bool unused = copy->unused_since != 0;
        copy->unused_since = 0;
        while ((err = wait_available(v, false)) == 0 && copy->filling) {
            pthread_cond_wait(&v->copy_cond, &v->lock);
        }
        err = err ?: copy->error;
        apfs_stat stat;
        if (err == 0 && unused) {
            err = apfs_getattr(v->image, ino, &stat) ?: copy_set_times(copy, &stat);
        }
    } else {
        apfs_stat stat;
        err = apfs_getattr(v->image, ino, &stat);
        if (err == 0 && !S_ISREG(stat.mode)) {
            err = S_ISDIR(stat.mode) ? -EISDIR : -EINVAL;
        }
        snprintf(path, PATH_MAX, "%s/mmap/%llu", v->run_path, (unsigned long long)ino);
        err = err ?: copy_make(v, ino, path, &copy);
        if (err < 0) {
            return err;
        }
        ++*(holders = writable ? &copy->writers : &copy->readers);
        copy->filling = true;
        err = copy_fill(v, copy);
        copy->filling = false;
        copy->error = err;
        pthread_cond_broadcast(&v->copy_cond);
    }
    if (err == 0 && writable && !copy_leads(copy)) {
        err = copy_lead(v, copy);
    }
    struct stat host;
    if (err == 0 && fstat(copy->fd, &host) != 0) {
        err = -errno;
    }
    if (err < 0) {
        --*holders;
        copy_reclaim(v, copy);
        return err;
    }
    *size = (uint64_t)host.st_size;
    strlcpy(path, copy->path, PATH_MAX);
    return 0;
}

static int stand_in_make(darwin_fs_volume *v, apfs_ino_t ino, bool directory, stand_in **out) {
    stand_in *item = calloc(1, sizeof(*item));
    if (item == nullptr) {
        return -ENOMEM;
    }
    snprintf(item->path, sizeof(item->path), "%s/mmap/%llu.watched", v->run_path, (unsigned long long)ino);
    if (directory && mkdir(item->path, S_IRWXU) != 0) {
        item->fd = -1;
    } else {
        item->fd =
            open(item->path, directory ? O_EVTONLY | O_CLOEXEC : O_RDWR | O_CREAT | O_CLOEXEC, S_IRUSR | S_IWUSR);
    }
    if (item->fd < 0) {
        int err = -errno;
        free(item);
        return err;
    }
    if (!directory) {
        write(item->fd, "", 1);
    }
    item->ino = ino;
    item->directory = directory;
    LIST_INSERT_HEAD(&v->stand_ins, item, entries);
    copy_watch(v, find_copy(v, ino));
    *out = item;
    return 0;
}

static void stand_in_free(stand_in *item) {
    LIST_REMOVE(item, entries);
    close(item->fd);
    if (item->path[0] != '\0') {
        if (item->directory) {
            rmdir(item->path);
        } else {
            unlink(item->path);
            for (char other[PATH_MAX]; item->links > 0; --item->links) {
                other_path(item->path, item->links, other);
                unlink(other);
            }
        }
    }
    free(item);
}

int darwin_fs_open_host(darwin_fs_volume *v, apfs_ino_t ino, uint32_t flags, darwin_fs_lease *lease) {
    apfs_stat stat;
    int err = apfs_getattr(v->image, ino, &stat);
    if (err < 0) {
        return err;
    }
    *lease = (darwin_fs_lease){.ino = ino};
    char path[PATH_MAX];
    if (S_ISREG(stat.mode) && (flags & O_EVTONLY) == 0) {
        bool writable = (flags & O_ACCMODE) != O_RDONLY;
        uint64_t size;
        err = darwin_fs_materialize(v, ino, writable, path, &size);
        *(writable ? &lease->writers : &lease->readers) = 1;
    } else {
        stand_in *item = find_stand_in(v, ino);
        err = item != nullptr ? 0 : stand_in_make(v, ino, S_ISDIR(stat.mode), &item);
        if (err == 0) {
            ++item->holders;
            lease->stand_ins = 1;
            strlcpy(path, item->path, sizeof(path));
        }
        flags = O_EVTONLY;
    }
    if (err < 0) {
        return err;
    }
    int fd = open(path, (int)flags | O_CLOEXEC);
    if (fd < 0) {
        err = -errno;
        darwin_fs_lease_release(v, lease);
        return err;
    }
    return fd;
}

void darwin_fs_lease_retain(darwin_fs_volume *v, const darwin_fs_lease *lease) {
    materialized *copy = find_copy(v, lease->ino);
    copy->readers += lease->readers;
    copy->writers += lease->writers;
}

void darwin_fs_lease_release(darwin_fs_volume *v, const darwin_fs_lease *lease) {
    if (lease->stand_ins != 0) {
        stand_in *item = find_stand_in(v, lease->ino);
        if ((item->holders -= lease->stand_ins) == 0) {
            stand_in_free(item);
        }
        return;
    }
    materialized *copy = find_copy(v, lease->ino);
    copy->readers -= lease->readers;
    copy->writers -= lease->writers;
    if (copy->readers + copy->writers == 0) {
        copy_reclaim(v, copy);
    }
}

int darwin_fs_materialized_sync(darwin_fs_volume *v, apfs_ino_t ino) {
    return copy_sync(v, ino, false);
}

bool darwin_fs_materialized(const darwin_fs_volume *v, apfs_ino_t ino, bool writable) {
    const materialized *copy = find_copy(v, ino);
    return writable ? copy_leads(copy) : copy != nullptr && !copy->filling;
}

// MARK: - Operations

static bool name_valid(size_t length) {
    return length > 0 && length <= APFS_NAME_MAX;
}

static void published_new(darwin_fs_volume *v, apfs_ino_t dir, const char *name, size_t length, const apfs_stat *made,
                          apfs_stat *stat) {
    shm_publish_dentry(v, dir, name, length, made->ino, IFTODT(made->mode));
    shm_publish_inode(v, made->ino, made, SHM_EXT_PRESERVE);
    shm_publish_inode(v, dir, nullptr, SHM_EXT_PRESERVE);
    post(v, dir, S_ISDIR(made->mode) ? NOTE_WRITE | NOTE_LINK : NOTE_WRITE);
    if (stat != nullptr) {
        *stat = *made;
    }
}

static int stat_effective(darwin_fs_volume *v, apfs_ino_t ino, apfs_stat *stat) {
    int err = apfs_getattr(v->image, ino, stat);
    const materialized *copy = find_copy(v, ino);
    if (err == 0 && copy_leads(copy)) {
        copy_overlay(copy, stat);
    }
    return err;
}

// The size to compare with after a change, or else UINT64_MAX when nobody would know the difference.
static uint64_t watched_size(darwin_fs_volume *v, apfs_ino_t ino) {
    apfs_stat stat;
    return noticed(v, ino) && stat_effective(v, ino, &stat) == 0 ? stat.size : UINT64_MAX;
}

// Keeps to the flags of a file as XNU does, for root as well. A file that can only grow lets itself be extended with
// `appending`, which for a directory means a new name.
static int check_flags(darwin_fs_volume *v, apfs_ino_t ino, bool appending) {
    apfs_stat stat;
    int err = apfs_getattr(v->image, ino, &stat);
    if (err < 0) {
        return err;
    }
    uint32_t fixed = UF_IMMUTABLE | SF_IMMUTABLE | (appending ? 0 : UF_APPEND | SF_APPEND);
    return (stat.bsd_flags & fixed) != 0 ? -EPERM : 0;
}

static int check_removable(darwin_fs_volume *v, apfs_ino_t dir, const apfs_stat *stat) {
    return (stat->bsd_flags & (UF_IMMUTABLE | SF_IMMUTABLE | UF_APPEND | SF_APPEND | SF_NOUNLINK)) != 0
               ? -EPERM
               : check_flags(v, dir, false);
}

static int find_entry(darwin_fs_volume *v, apfs_ino_t dir, const char *name, size_t length, apfs_ino_t *ino,
                      uint8_t *type) {
    if (shm_lookup_dentry(v, dir, name, length, ino, type) && *ino != 0) {
        return 0;
    }
    *ino = 0;
    *type = DT_UNKNOWN;
    return apfs_lookup(v->image, dir, name, length, ino, type);
}

int darwin_fs_lookup(darwin_fs_volume *v, apfs_ino_t dir, const char *name, size_t length, apfs_ino_t *ino,
                     uint8_t *type, apfs_stat *stat) {
    *ino = 0;
    *type = DT_UNKNOWN;
    if (!name_valid(length)) {
        return length == 0 ? -ENOENT : -ENAMETOOLONG;
    }
    int err = apfs_lookup(v->image, dir, name, length, ino, type);
    if (err == 0 || err == -ENOENT) {
        shm_publish_dentry(v, dir, name, length, *ino, *type);
    }
    return err == 0 && stat != nullptr ? darwin_fs_getattr(v, *ino, stat) : err;
}

int darwin_fs_getattr(darwin_fs_volume *v, apfs_ino_t ino, apfs_stat *stat) {
    int err = stat_effective(v, ino, stat);
    if (err == 0) {
        shm_publish_inode(v, ino, stat, SHM_EXT_PRESERVE);
    }
    return err;
}

int darwin_fs_setattr(darwin_fs_volume *v, apfs_ino_t ino, uint32_t mask, apfs_stat *stat) {
    uint64_t old_size = watched_size(v, ino);
    // The flags can change along with the rest.
    int err = (mask & APFS_SETATTR_BSD_FLAGS) != 0 ? 0 : check_flags(v, ino, false);
    // What the copy has to store must not change the time again afterwards.
    if (err == 0 && (mask & APFS_SETATTR_MTIME) != 0) {
        err = copy_sync(v, ino, false);
    }
    if (err == 0 && find_copy(v, ino) != nullptr && (mask & APFS_SETATTR_SIZE) != 0) {
        err = darwin_fs_truncate(v, ino, stat->size);
        mask &= ~(uint32_t)APFS_SETATTR_SIZE;
    }
    if (err == 0 && mask != 0) {
        err = apfs_setattr(v->image, ino, mask, stat);
    }
    if (err == 0) {
        err = stat_effective(v, ino, stat);
    }
    if (err == 0) {
        shm_publish_inode(v, ino, stat, (mask & APFS_SETATTR_SIZE) != 0 ? SHM_EXT_CLEAR : SHM_EXT_PRESERVE);
        post(v, ino, stat->size > old_size ? NOTE_ATTRIB | NOTE_EXTEND : NOTE_ATTRIB);
    }
    return err;
}

int darwin_fs_get_path(darwin_fs_volume *v, apfs_ino_t ino, char *path, size_t size, bool *removed) {
    *removed = false;
    char reversed[DARWIN_PATH_MAX];
    size_t start = sizeof(reversed) - 1;
    reversed[start] = '\0';
    for (apfs_ino_t current = ino; current != APFS_ROOT_INO && current != 0;) {
        char name[APFS_NAME_MAX + 1];
        apfs_ino_t parent = 0;
        const fs_open_inode *open = open_inode_find(v, current);
        if (open != nullptr && open->removed != nullptr) {
            strcpy(name, open->removed->name);
            parent = open->removed->parent;
            *removed = true;
        } else {
            int err = apfs_get_name(v->image, current, name, sizeof(name), &parent);
            if (err < 0) {
                return err;
            }
        }
        size_t length = strlen(name);
        size_t separator = reversed[start] != '\0' ? 1 : 0;
        if (length + separator > start) {
            return -ENAMETOOLONG;
        }
        if (separator != 0) {
            reversed[--start] = '/';
        }
        start -= length;
        memcpy(reversed + start, name, length);
        if (parent == current) {
            break;
        }
        current = parent;
    }
    return strlcpy(path, reversed + start, size) < size ? 0 : -ENAMETOOLONG;
}

int darwin_fs_readdir(darwin_fs_volume *v, apfs_ino_t dir, uint64_t *cookie, apfs_dirent *entries, size_t capacity,
                      size_t *count) {
    int err = apfs_readdir(v->image, dir, cookie, entries, capacity, count);
    for (size_t i = 0; err == 0 && i < *count; ++i) {
        shm_publish_dentry(v, dir, entries[i].name, entries[i].name_len, entries[i].ino, entries[i].dtype);
    }
    return err;
}

ssize_t darwin_fs_readlink(darwin_fs_volume *v, apfs_ino_t ino, char *target, size_t size) {
    return apfs_readlink(v->image, ino, target, size);
}

int darwin_fs_create(darwin_fs_volume *v, apfs_ino_t dir, const char *name, size_t length, mode_t mode, uid_t uid,
                     gid_t gid, apfs_stat *stat) {
    if (!name_valid(length)) {
        return length == 0 ? -EINVAL : -ENAMETOOLONG;
    }
    apfs_stat made = {};
    int err = check_flags(v, dir, true)
                  ?: apfs_create(v->image, dir, name, length, (uint16_t)(S_IFREG | (mode & ALLPERMS)), uid, gid, &made);
    if (err == 0) {
        published_new(v, dir, name, length, &made, stat);
    }
    return err;
}

int darwin_fs_mkdir(darwin_fs_volume *v, apfs_ino_t dir, const char *name, size_t length, mode_t mode, uid_t uid,
                    gid_t gid, apfs_stat *stat) {
    if (!name_valid(length)) {
        return length == 0 ? -EINVAL : -ENAMETOOLONG;
    }
    apfs_stat made = {};
    int err = check_flags(v, dir, true)
                  ?: apfs_mkdir(v->image, dir, name, length, (uint16_t)(S_IFDIR | (mode & ALLPERMS)), uid, gid, &made);
    if (err == 0) {
        published_new(v, dir, name, length, &made, stat);
    }
    return err;
}

int darwin_fs_endpoint_path(const darwin_fs_volume *v, apfs_ino_t ino, char path[PATH_MAX]) {
    return v->run_path[0] == '\0' ? -ENXIO : fs_endpoint_path(v->run_path, v->device, ino, path);
}

int darwin_fs_mknod(darwin_fs_volume *v, apfs_ino_t dir, const char *name, size_t length, mode_t mode, uid_t uid,
                    gid_t gid, dev_t device, apfs_stat *stat) {
    if (!name_valid(length)) {
        return length == 0 ? -EINVAL : -ENAMETOOLONG;
    }
    apfs_stat made = {};
    int err = check_flags(v, dir, true)
                  ?: apfs_mknod(v->image, dir, name, length, (uint16_t)mode, uid, gid, (uint32_t)device, &made);
    if (err == 0) {
        published_new(v, dir, name, length, &made, stat);
    }
    return err;
}

int darwin_fs_symlink(darwin_fs_volume *v, apfs_ino_t dir, const char *name, size_t length, const char *target,
                      size_t target_length, mode_t mode, uid_t uid, gid_t gid, apfs_stat *stat) {
    if (!name_valid(length)) {
        return length == 0 ? -EINVAL : -ENAMETOOLONG;
    }
    apfs_stat made = {};
    int err = check_flags(v, dir, true)
                  ?: apfs_symlink(v->image, dir, name, length, target, target_length,
                                  (uint16_t)(S_IFLNK | (mode & ALLPERMS)), uid, gid, &made);
    if (err == 0) {
        published_new(v, dir, name, length, &made, stat);
    }
    return err;
}

int darwin_fs_link(darwin_fs_volume *v, apfs_ino_t ino, apfs_ino_t dir, const char *name, size_t length) {
    if (!name_valid(length)) {
        return length == 0 ? -EINVAL : -ENAMETOOLONG;
    }
    int err = check_flags(v, ino, false) ?: check_flags(v, dir, true) ?: apfs_link(v->image, ino, dir, name, length);
    apfs_stat linked;
    if (err == 0 && stat_effective(v, ino, &linked) == 0) {
        published_new(v, dir, name, length, &linked, nullptr);
        post(v, ino, NOTE_LINK);
    }
    return err;
}

static int remove_tree(darwin_fs_volume *v, apfs_ino_t dir, const char *name, size_t length, apfs_ino_t ino,
                       bool directory) {
    apfs_dirent *entry = directory ? malloc(sizeof(*entry)) : nullptr;
    if (directory && entry == nullptr) {
        return -ENOMEM;
    }
    int err = 0;
    for (size_t count = 1; directory && err == 0 && count > 0;) {
        uint64_t cookie = 0;
        err = apfs_readdir(v->image, ino, &cookie, entry, 1, &count);
        if (err == 0 && count > 0) {
            err = remove_tree(v, ino, entry->name, entry->name_len, entry->ino, entry->dtype == DT_DIR);
        }
    }
    free(entry);
    return err
               ?: directory ? apfs_rmdir(v->image, dir, name, length)
                            : apfs_unlink(v->image, dir, name, length, nullptr);
}

// The caller stored the copies already, so that nobody sees a part of the clone.
static int clone_tree(darwin_fs_volume *v, apfs_ino_t ino, apfs_ino_t dir, const char *name, size_t length,
                      const apfs_clone_options *options, apfs_stat *made) {
    enum : size_t { BATCH = 16 };

    apfs_stat stat;
    int err = apfs_getattr(v->image, ino, &stat) ?: apfs_clone(v->image, ino, dir, name, length, options, made);
    if (err < 0 || !S_ISDIR(stat.mode)) {
        return err;
    }
    apfs_dirent *entries = malloc(BATCH * sizeof(*entries));
    err = entries == nullptr ? -ENOMEM : 0;
    uint64_t cookie = 0;
    for (size_t count = 1; err == 0 && count > 0;) {
        err = apfs_readdir(v->image, ino, &cookie, entries, BATCH, &count);
        for (size_t i = 0; err == 0 && i < count; ++i) {
            apfs_stat child;
            apfs_clone_options inner = *options;
            err = apfs_getattr(v->image, entries[i].ino, &child);
            inner.mode = (uint16_t)(child.mode & ~(S_ISUID | S_ISGID));
            err = err ?: clone_tree(v, entries[i].ino, made->ino, entries[i].name, entries[i].name_len, &inner, &child);
        }
    }
    free(entries);
    err = err ?: apfs_setattr(v->image, made->ino, APFS_SETATTR_MTIME, &(apfs_stat){.mod_ns = stat.mod_ns})
              ?: apfs_getattr(v->image, made->ino, made);
    if (err < 0) {
        remove_tree(v, dir, name, length, made->ino, true);
    }
    return err;
}

// Whether `ino` is `ancestor` or below it.
static int is_below(const darwin_fs_volume *v, apfs_ino_t ino, apfs_ino_t ancestor, bool *below) {
    *below = false;
    for (apfs_ino_t next; !*below && ino != 0; ino = next) {
        *below = ino == ancestor;
        apfs_stat stat;
        int err = apfs_getattr(v->image, ino, &stat);
        if (err < 0) {
            return err;
        }
        next = ino == APFS_ROOT_INO ? 0 : stat.parent_ino;
    }
    return 0;
}

int darwin_fs_clone(darwin_fs_volume *v, apfs_ino_t ino, apfs_ino_t dir, const char *name, size_t length,
                    const apfs_clone_options *options, apfs_stat *stat) {
    if (!name_valid(length)) {
        return length == 0 ? -EINVAL : -ENAMETOOLONG;
    }
    apfs_stat made = {};
    int err = apfs_getattr(v->image, ino, &made);
    if (err == 0 && !S_ISREG(made.mode) && !S_ISLNK(made.mode) && !S_ISDIR(made.mode)) {
        err = -EINVAL;
    }
    if (err == 0 && S_ISDIR(made.mode)) {
        apfs_ino_t *inos;
        size_t count = 0;
        err = copies_list(v, &inos, &count);
        for (size_t i = 0; err == 0 && i < count; ++i) {
            // The other names of a file can be below the directory too.
            apfs_stat copied;
            bool below;
            if (apfs_getattr(v->image, inos[i], &copied) == 0 &&
                (copied.nlink > 1 || (is_below(v, inos[i], ino, &below) == 0 && below))) {
                err = darwin_fs_materialized_sync(v, inos[i]);
            }
        }
        free(inos);
        bool below = false;
        err = err ?: is_below(v, dir, ino, &below) ?: below ? -EINVAL : 0;
    } else if (err == 0) {
        err = darwin_fs_materialized_sync(v, ino);
    }
    err = err ?: check_flags(v, dir, true) ?: clone_tree(v, ino, dir, name, length, options, &made);
    if (err == 0) {
        published_new(v, dir, name, length, &made, stat);
    }
    return err;
}

// What is left of a file that lost a name. `before` is from when it had it.
static void entry_removed(darwin_fs_volume *v, const apfs_stat *before) {
    apfs_stat stat;
    if (stat_effective(v, before->ino, &stat) == 0 && (stat.flags & APFS_STAT_ORPHAN) == 0) {
        shm_publish_inode(v, before->ino, &stat, SHM_EXT_PRESERVE);
    } else {
        copy_to_change(v, before->ino);
        shm_invalidate_inode(v, before->ino);
        char endpoint[PATH_MAX];
        if ((S_ISSOCK(before->mode) || S_ISFIFO(before->mode)) &&
            darwin_fs_endpoint_path(v, before->ino, endpoint) == 0) {
            unlink(endpoint);
        }
    }
}

int darwin_fs_unlink(darwin_fs_volume *v, apfs_ino_t dir, const char *name, size_t length) {
    if (!name_valid(length)) {
        return length == 0 ? -ENOENT : -ENAMETOOLONG;
    }
    apfs_stat before;
    uint8_t type;
    int err = find_entry(v, dir, name, length, &before.ino, &type)
                  ?: apfs_getattr(v->image, before.ino, &before)
                  ?: check_removable(v, dir, &before)
                  ?: apfs_unlink(v->image, dir, name, length, nullptr);
    if (err == 0) {
        shm_publish_dentry(v, dir, name, length, 0, 0);
        shm_publish_inode(v, dir, nullptr, SHM_EXT_PRESERVE);
        shm_paths_changed(v, false);
        entry_removed(v, &before);
        post(v, before.ino, NOTE_DELETE | NOTE_LINK);
        post(v, dir, NOTE_WRITE);
    }
    return err;
}

static void directory_removed(darwin_fs_volume *v, apfs_ino_t ino, apfs_ino_t parent, const char *name, size_t length) {
    fs_open_inode *open = open_inode_find(v, ino);
    if (open == nullptr) {
        return;
    }
    open->removed = malloc(sizeof(*open->removed) + length + 1);
    if (open->removed != nullptr) {
        open->removed->parent = parent;
        memcpy(open->removed->name, name, length);
        open->removed->name[length] = '\0';
    }
}

int darwin_fs_rmdir(darwin_fs_volume *v, apfs_ino_t dir, const char *name, size_t length) {
    if (!name_valid(length)) {
        return length == 0 ? -ENOENT : -ENAMETOOLONG;
    }
    apfs_ino_t ino;
    uint8_t type;
    apfs_stat stat;
    int err = find_entry(v, dir, name, length, &ino, &type)
                  ?: apfs_getattr(v->image, ino, &stat)
                  ?: check_removable(v, dir, &stat)
                  ?: apfs_rmdir(v->image, dir, name, length);
    if (err == 0) {
        shm_publish_dentry(v, dir, name, length, 0, 0);
        shm_publish_inode(v, dir, nullptr, SHM_EXT_PRESERVE);
        directory_removed(v, ino, dir, name, length);
        shm_paths_changed(v, true);
        shm_invalidate_inode(v, ino);
        post(v, ino, NOTE_DELETE | NOTE_LINK);
        post(v, dir, NOTE_WRITE | NOTE_LINK);
    }
    return err;
}

int darwin_fs_rename(darwin_fs_volume *v, apfs_ino_t from_dir, const char *from, size_t from_length, apfs_ino_t to_dir,
                     const char *to, size_t to_length, uint32_t flags) {
    if (!name_valid(from_length) || !name_valid(to_length)) {
        return from_length == 0 || to_length == 0 ? -ENOENT : -ENAMETOOLONG;
    }
    apfs_ino_t moved;
    uint8_t moved_type;
    int err = find_entry(v, from_dir, from, from_length, &moved, &moved_type);
    if (err < 0) {
        return err;
    }
    apfs_stat replaced = {};
    uint8_t replaced_type = DT_UNKNOWN;
    bool exists = find_entry(v, to_dir, to, to_length, &replaced.ino, &replaced_type) == 0 &&
                  apfs_getattr(v->image, replaced.ino, &replaced) == 0;
    apfs_stat moving;
    err = apfs_getattr(v->image, moved, &moving) ?: check_removable(v, from_dir, &moving);
    if (err == 0) {
        err = exists ? check_removable(v, to_dir, &replaced) : check_flags(v, to_dir, true);
    }
    if (err < 0) {
        return err;
    }
    err = apfs_rename(v->image, from_dir, from, from_length, to_dir, to, to_length, flags);
    if (err < 0) {
        return err;
    }
    bool swapped = exists && (flags & APFS_RENAME_SWAP) != 0;
    shm_publish_dentry(v, from_dir, from, from_length, swapped ? replaced.ino : 0, swapped ? replaced_type : 0);
    shm_publish_dentry(v, to_dir, to, to_length, moved, moved_type);
    shm_publish_inode(v, from_dir, nullptr, SHM_EXT_PRESERVE);
    shm_publish_inode(v, to_dir, nullptr, SHM_EXT_PRESERVE);
    shm_publish_inode(v, moved, nullptr, SHM_EXT_PRESERVE);
    if (exists && !swapped && replaced.ino != moved && replaced_type == DT_DIR) {
        directory_removed(v, replaced.ino, to_dir, to, to_length);
    }
    shm_paths_changed(v, moved_type == DT_DIR || replaced_type == DT_DIR);
    post(v, moved, NOTE_RENAME);
    if (swapped) {
        shm_publish_inode(v, replaced.ino, nullptr, SHM_EXT_PRESERVE);
        post(v, replaced.ino, NOTE_DELETE);
    } else if (exists && replaced.ino != moved) {
        entry_removed(v, &replaced);
        post(v, replaced.ino, NOTE_DELETE);
    }
    uint32_t parent_events = from_dir != to_dir && moved_type == DT_DIR ? NOTE_WRITE | NOTE_LINK : NOTE_WRITE;
    post(v, from_dir, parent_events);
    if (from_dir != to_dir) {
        post(v, to_dir, parent_events);
    }
    return 0;
}

ssize_t darwin_fs_read(darwin_fs_volume *v, apfs_ino_t ino, void *buffer, size_t size, uint64_t offset) {
    const materialized *copy = find_copy(v, ino);
    if (copy_leads(copy)) {
        ssize_t n = pread(copy->fd, buffer, size, (off_t)offset);
        return n < 0 ? -errno : n;
    }
    return apfs_pread(v->image, ino, buffer, size, offset);
}

// Without a descriptor the content goes to `offset`.
static ssize_t write_content(darwin_fs_volume *v, apfs_ino_t ino, int descriptor, const void *buffer, size_t size,
                             uint64_t offset, uint64_t *file_size) {
    const materialized *copy = copy_to_change(v, ino);
    uint64_t old_size = watched_size(v, ino);
    apfs_stat stat = {};
    ssize_t n;
    if (copy_leads(copy)) {
        n = descriptor >= 0 ? write(descriptor, buffer, size) : pwrite(copy->fd, buffer, size, (off_t)offset);
        int err = n < 0 ? -errno : stat_effective(v, ino, &stat);
        if (err < 0) {
            return err;
        }
        if (noticed(v, ino)) {
            take_host_events(v, ino);
        }
    } else {
        n = apfs_pwrite(v->image, ino, buffer, size, offset, &stat);
        if (n < 0) {
            return n;
        }
        if (copy != nullptr && pwrite(copy->fd, buffer, (size_t)n, (off_t)offset) != n) {
            return -errno;
        }
    }
    shm_publish_inode(v, ino, &stat, copy_leads(copy) ? SHM_EXT_CLEAR : SHM_EXT_PRESERVE);
    if (n > 0) {
        post(v, ino, stat.size > old_size ? NOTE_WRITE | NOTE_EXTEND : NOTE_WRITE);
    }
    if (file_size != nullptr) {
        *file_size = stat.size;
    }
    return n;
}

ssize_t darwin_fs_write(darwin_fs_volume *v, apfs_ino_t ino, const void *buffer, size_t size, uint64_t offset,
                        uint64_t *file_size) {
    return write_content(v, ino, -1, buffer, size, offset, file_size);
}

ssize_t darwin_fs_write_host(darwin_fs_volume *v, apfs_ino_t ino, int descriptor, const void *buffer, size_t size,
                             uint64_t *file_size) {
    return write_content(v, ino, descriptor, buffer, size, 0, file_size);
}

int darwin_fs_truncate(darwin_fs_volume *v, apfs_ino_t ino, uint64_t size) {
    const materialized *copy = copy_to_change(v, ino);
    uint64_t old_size = watched_size(v, ino);
    int err = copy_leads(copy) ? 0 : apfs_setattr(v->image, ino, APFS_SETATTR_SIZE, &(apfs_stat){.size = size});
    if (err == 0 && copy != nullptr && ftruncate(copy->fd, (off_t)size) != 0) {
        err = -errno;
    }
    if (err == 0) {
        if (copy_leads(copy) && noticed(v, ino)) {
            take_host_events(v, ino);
        }
        shm_publish_inode(v, ino, nullptr, SHM_EXT_CLEAR);
        post(v, ino, size > old_size ? NOTE_ATTRIB | NOTE_EXTEND : NOTE_ATTRIB);
    }
    return err;
}

void darwin_fs_writer_begin(darwin_fs_volume *v, darwin_fs_writer *writer, apfs_ino_t ino) {
    if (writer->ino == 0) {
        writer->ino = ino;
        LIST_INSERT_HEAD(&v->writers, writer, link);
    }
}

void darwin_fs_writer_end(darwin_fs_volume *v, darwin_fs_writer *writer) {
    if (writer->ino != 0) {
        writer->ino = 0;
        LIST_REMOVE(writer, link);
        pthread_cond_broadcast(&v->resume_cond);
    }
}

bool darwin_fs_writer_waits(const darwin_fs_volume *v, const darwin_fs_writer *writer, apfs_ino_t ino) {
    const darwin_fs_writer *other;
    LIST_FOREACH(other, &v->writers, link) {
        if (other != writer && other->ino == ino) {
            return true;
        }
    }
    return false;
}

int darwin_fs_wait_writable(darwin_fs_volume *v, apfs_ino_t ino) {
    while (!v->stopping && darwin_fs_writer_waits(v, nullptr, ino)) {
        pthread_cond_wait(&v->resume_cond, &v->lock);
        darwin_fs_volume_wait_resumed(v);
    }
    return v->stopping ? -EIO : 0;
}

int darwin_fs_punch_hole(darwin_fs_volume *v, apfs_ino_t ino, uint64_t start, uint64_t end) {
    const materialized *copy = copy_to_change(v, ino);
    int err = copy_leads(copy) ? 0 : apfs_punch_hole(v->image, ino, start, end);
    if (err == 0 && copy != nullptr &&
        fcntl(copy->fd, F_PUNCHHOLE, &(fpunchhole_t){.fp_offset = (off_t)start, .fp_length = (off_t)(end - start)}) !=
            0) {
        err = -errno;
    }
    if (err == 0) {
        if (copy_leads(copy) && noticed(v, ino)) {
            take_host_events(v, ino);
        }
        shm_publish_inode(v, ino, nullptr, SHM_EXT_CLEAR);
        post(v, ino, NOTE_WRITE);
    }
    return err;
}

int darwin_fs_seek(darwin_fs_volume *v, apfs_ino_t ino, uint64_t offset, bool hole, uint64_t *found) {
    return darwin_fs_materialized_sync(v, ino) ?: apfs_seek_data_hole(v->image, ino, offset, hole, found);
}

ssize_t darwin_fs_getxattr(darwin_fs_volume *v, apfs_ino_t ino, const char *name, void *value, size_t size,
                           uint64_t position) {
    bool partial = fs_xattr_partial(name);
    if (position != 0 && !partial) {
        return -EINVAL;
    }
    ssize_t length = apfs_getxattr(v->image, ino, name, nullptr, 0, 0);
    if (length < 0 || value == nullptr) {
        return length;
    }
    if (!partial && (size_t)length > size) {
        return -ERANGE;
    }
    return apfs_getxattr(v->image, ino, name, value, size, position);
}

static int set_finder_info(darwin_fs_volume *v, apfs_ino_t ino, const void *value, size_t size, uint32_t flags) {
    static const uint8_t none[32];
    if (size != sizeof(none)) {
        return -ERANGE;
    }
    if (memcmp(value, none, size) != 0) {
        return apfs_setxattr(v->image, ino, XATTR_FINDERINFO_NAME, value, size, 0, flags);
    }
    int err = apfs_removexattr(v->image, ino, XATTR_FINDERINFO_NAME);
    return err == -ENOATTR && (flags & APFS_XATTR_REPLACE) == 0 ? 0 : err;
}

int darwin_fs_setxattr(darwin_fs_volume *v, apfs_ino_t ino, const char *name, const void *value, size_t size,
                       uint64_t position, uint32_t flags) {
    int err = check_flags(v, ino, true);
    if (err < 0) {
        return err;
    }
    if (fs_xattr_partial(name)) {
        ssize_t length = size == 0 ? apfs_getxattr(v->image, ino, name, nullptr, 0, 0) : 0;
        if (length == -ENOATTR && (flags & APFS_XATTR_REPLACE) == 0) {
            return 0;
        }
        err = length < 0 ? (int)length
                         : apfs_setxattr(v->image, ino, name, value, size, position, flags | APFS_XATTR_PARTIAL);
    } else if (position != 0) {
        return -EINVAL;
    } else if (strcmp(name, XATTR_FINDERINFO_NAME) == 0) {
        err = set_finder_info(v, ino, value, size, flags);
    } else {
        err = apfs_setxattr(v->image, ino, name, value, size, 0, flags);
    }
    if (err == 0) {
        shm_set_inode_no_xattr(v, ino, false);
        shm_publish_inode(v, ino, nullptr, SHM_EXT_PRESERVE);
        post(v, ino, NOTE_ATTRIB);
    }
    return err;
}

int darwin_fs_removexattr(darwin_fs_volume *v, apfs_ino_t ino, const char *name) {
    int err = check_flags(v, ino, true) ?: apfs_removexattr(v->image, ino, name);
    if (err == 0) {
        shm_publish_inode(v, ino, nullptr, SHM_EXT_PRESERVE);
        post(v, ino, NOTE_ATTRIB);
    }
    return err;
}

ssize_t darwin_fs_listxattr(darwin_fs_volume *v, apfs_ino_t ino, char *names, size_t size) {
    ssize_t length = apfs_listxattr(v->image, ino, nullptr, 0);
    if (length == 0) {
        shm_set_inode_no_xattr(v, ino, true);
    }
    if (length <= 0) {
        return length;
    }
    char *all = malloc((size_t)length);
    if (all == nullptr) {
        return -ENOMEM;
    }
    length = apfs_listxattr(v->image, ino, all, (size_t)length);
    size_t used = 0;
    for (const char *name = all; length > 0 && name < all + length; name += strlen(name) + 1) {
        size_t name_size = strlen(name) + 1;
        if (fs_xattr_hidden(name)) {
            continue;
        }
        if (names != nullptr && name_size > size - used) {
            free(all);
            return -ERANGE;
        }
        if (names != nullptr) {
            memcpy(names + used, name, name_size);
        }
        used += name_size;
    }
    free(all);
    return length < 0 ? length : (ssize_t)used;
}

int darwin_fs_statfs(darwin_fs_volume *v, apfs_statfs_info *info) {
    int err = apfs_statfs(v->image, info);
    struct statfs host;
    if (err == 0 && fstatfs(v->fd, &host) == 0) {
        // The image takes its space from the volume of the host.
        info->free_blocks = MIN(info->free_blocks, host.f_bavail * host.f_bsize / info->block_size);
        info->total_blocks = info->used_blocks + info->free_blocks;
    }
    return err;
}

static bool needs_commit(const darwin_fs_volume *v) {
    return !has_failed(v) && (apfs_has_changes(v->image) || apfs_error(v->image) != 0);
}

static int commit(darwin_fs_volume *v, bool full_sync) {
    return apfs_commit(v->image, full_sync);
}

int darwin_fs_sync(darwin_fs_volume *v, apfs_ino_t ino, bool full_sync) {
    return v->read_only ? 0 : darwin_fs_materialized_sync(v, ino) ?: commit(v, full_sync);
}

// MARK: - For the server

void darwin_fs_publish_extents(darwin_fs_volume *v, apfs_ino_t ino) {
    shm_publish_inode(v, ino, nullptr, SHM_EXT_REFRESH);
}

int darwin_fs_map_extents(darwin_fs_volume *v, apfs_ino_t ino, uint64_t start, uint64_t end, apfs_extent *extents,
                          size_t capacity, size_t *count, uint64_t *unmapped) {
    apfs_cache_shm_header *cache = (apfs_cache_shm_header *)((uint8_t *)v->shm + v->shm->block_cache_offset);
    const uint64_t committed = atomic_load_explicit(&cache->committed_xid, memory_order_relaxed);
    *count = 0;
    *unmapped = 0;
    uint64_t offset = start;
    while (offset < end && *count < capacity) {
        apfs_extent found[32];
        size_t length = 0;
        int err = apfs_get_extents(v->image, ino, offset, found, 32, &length);
        for (size_t i = 0; i < length && err == 0 && *count < capacity; ++i) {
            const apfs_extent *extent = &found[i];
            const uint64_t physical = extent->phys_block * APFS_BLOCK_SIZE;
            offset = extent->logical_offset + extent->length;
            const uint64_t first = DARWIN_PAGE_ROUND(MAX(extent->logical_offset, start));
            const uint64_t last = MIN(offset, end) / DARWIN_PAGE_SIZE * DARWIN_PAGE_SIZE;
            if (extent->phys_block == 0) {
                continue;
            }
            *unmapped += MIN(offset, end) - MAX(extent->logical_offset, start);
            if (extent->xid > committed || first >= last ||
                (physical - extent->logical_offset) % DARWIN_PAGE_SIZE != 0) {
                continue;
            }
            const apfs_extent mapped = {
                .logical_offset = first,
                .phys_block = (physical + first - extent->logical_offset) / APFS_BLOCK_SIZE,
                .length = last - first,
                .xid = extent->xid,
            };
            err = darwin_fs_pin_extent(v, mapped.phys_block, mapped.length / APFS_BLOCK_SIZE);
            if (err == 0) {
                extents[(*count)++] = mapped;
                *unmapped -= mapped.length;
            }
        }
        if (err != 0) {
            while (*count > 0) {
                const apfs_extent *mapped = &extents[--*count];
                darwin_fs_unpin_extent(v, mapped->phys_block, mapped->length / APFS_BLOCK_SIZE);
            }
            return err;
        }
        if (length == 0) {
            break;
        }
    }
    return 0;
}

int darwin_fs_align(darwin_fs_volume *v, apfs_ino_t ino, uint64_t start, uint64_t end) {
    int err = 0;
    while (err == 0 && start < end && !v->read_only) {
        err = apfs_align(v->image, ino, &start, end);
        if (err == 0) {
            darwin_fs_volume_yield(v);
            err = wait_available(v, false);
        }
    }
    return err != 0 || !needs_commit(v) ? err : commit(v, false);
}

int darwin_fs_pin_extent(darwin_fs_volume *v, uint64_t block, uint64_t count) {
    return apfs_extent_pin(v->image, block, count);
}

int darwin_fs_unpin_extent(darwin_fs_volume *v, uint64_t block, uint64_t count) {
    return apfs_extent_unpin(v->image, block, count);
}

static darwin_fs_watch *watch_find(const darwin_fs_volume *v, const darwin_fs_watcher *watcher, apfs_ino_t ino,
                                   uint64_t id) {
    darwin_fs_watch *watch;
    LIST_FOREACH(watch, &v->watches[fs_hash_u64(ino) % WATCH_BUCKETS], same_bucket) {
        if (watch->watcher == watcher && watch->id == id && watch->ino == ino) {
            return watch;
        }
    }
    return nullptr;
}

int darwin_fs_watch_add(darwin_fs_volume *v, darwin_fs_watcher *watcher, apfs_ino_t ino, uint32_t events, uint64_t id) {
    darwin_fs_watch *watch = watch_find(v, watcher, ino, id);
    if (watch == nullptr) {
        return watch_add(v, watcher, ino, events, id) != nullptr ? 0 : -ENOMEM;
    }
    watch->wanted = events;
    return 0;
}

void darwin_fs_watch_remove(darwin_fs_volume *v, darwin_fs_watcher *watcher, apfs_ino_t ino, uint64_t id) {
    darwin_fs_watch *watch = watch_find(v, watcher, ino, id);
    if (watch != nullptr) {
        watch_remove(watch);
    }
}

void darwin_fs_watcher_clear(darwin_fs_watcher *watcher) {
    while (!LIST_EMPTY(&watcher->watches)) {
        watch_remove(LIST_FIRST(&watcher->watches));
    }
}

size_t darwin_fs_watcher_take(darwin_fs_watcher *watcher, fs_vnode_event *events, size_t capacity) {
    size_t count = 0;
    darwin_fs_watch *watch;
    while (count < capacity && (watch = TAILQ_FIRST(&watcher->with_events)) != nullptr) {
        events[count++] = (fs_vnode_event){.watch_id = watch->id, .events = take_events(watch)};
    }
    return count;
}

void darwin_fs_unlocked(darwin_fs_volume *v, apfs_ino_t ino) {
    post(v, ino, NOTE_FUNLOCK);
}

fs_locks *darwin_fs_volume_locks(const darwin_fs_volume *v) {
    return v->locks;
}

int darwin_fs_lock_file(darwin_fs_volume *v, apfs_ino_t ino, int64_t start, void (^locked)(void)) {
    fs_lock lock = {.ino = ino, .start = start, .end = INT64_MAX, .exclusive = true};
    lock.owner = (fs_lock_owner){.kind = FS_LOCK_APP, .id = (uintptr_t)&lock};
    uint64_t wait;
    int err = fs_locks_acquire(v->locks, &lock, nullptr, &wait);
    if (err == 0 && wait != 0) {
        err = fs_locks_await(v->locks, &v->lock, wait);
    }
    if (err != 0) {
        return err;
    }
    darwin_fs_volume_unlock(v);
    locked();
    darwin_fs_volume_lock_suspended(v);
    return fs_locks_release(v->locks, &lock);
}

bool darwin_fs_volume_suspended(const darwin_fs_volume *v) {
    return v->suspended || v->draining;
}

int darwin_fs_volume_error(const darwin_fs_volume *v) {
    return apfs_error(v->image);
}

static bool failure_unreported(const darwin_fs_volume *v) {
    return has_failed(v) && !v->failure_reported && v->events.failed != nullptr;
}

bool darwin_fs_volume_yield(darwin_fs_volume *v) {
    notify_host(v);
    if (failure_unreported(v)) {
        darwin_fs_volume_unlock(v);
        darwin_fs_volume_lock_suspended(v);
        return true;
    }
    bool waited_for = atomic_load_explicit(&v->waiters, memory_order_acquire) != 0;
    pthread_mutex_unlock(&v->lock);
    darwin_fs_volume_lock_suspended(v);
    return waited_for;
}

void darwin_fs_volume_wait_resumed(darwin_fs_volume *v) {
    wait_available(v, false);
}

void darwin_fs_volume_stop(darwin_fs_volume *v) {
    v->stopping = true;
    fs_locks_fail(v->locks, EIO);
    pthread_cond_broadcast(&v->resume_cond);
    if (v->events.wake != nullptr) {
        v->events.wake(v->events.context);
    }
}

bool darwin_fs_volume_stopped(const darwin_fs_volume *v) {
    return v->stopping;
}

static bool commit_interval_over(const darwin_fs_volume *v) {
    return now_ns() - v->last_commit_ns >= COMMIT_INTERVAL_NS;
}

bool darwin_fs_volume_commit_due(darwin_fs_volume *v) {
    if (v->suspended || v->read_only) {
        return false;
    }
    if (needs_commit(v)) {
        return commit_interval_over(v);
    }
    if (commit_interval_over(v)) {
        v->last_commit_ns = now_ns();
    }
    return false;
}

void darwin_fs_volume_commit(darwin_fs_volume *v) {
    v->last_commit_ns = now_ns();
    commit(v, false);
}

static bool has_work(const darwin_fs_volume *v) {
    if (v->suspended || has_failed(v)) {
        return false;
    }
    bool work = needs_commit(v) || apfs_reap_pending(v->image);
    for (const materialized *copy = v->copies; !work && copy != nullptr; copy = copy->next) {
        work = copy_leads(copy);
    }
    return work;
}

bool darwin_fs_volume_idle(darwin_fs_volume *v) {
    v->idle = !has_work(v);
    return v->idle;
}

bool darwin_fs_volume_reap(darwin_fs_volume *v) {
    return !v->suspended && apfs_reap_pending(v->image) && apfs_reap_step(v->image) == 0 && apfs_reap_pending(v->image);
}

// MARK: - Volume

// The image can take up all of the volume that it is on. darwin_fs_statfs tells programs how much is left of that.
static uint64_t maximum_size(int fd) {
    struct statfs host;
    return fstatfs(fd, &host) == 0 ? host.f_blocks * host.f_bsize : 0;
}

// Programs remember files by their device, which therefore stays the same for the image.
static dev_t device_of(const apfs_volume *image) {
    uint8_t uuid[16];
    apfs_get_volume_uuid(image, uuid);
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < sizeof(uuid); ++i) {
        hash = (hash ^ uuid[i]) * 1099511628211ULL;
    }
    return (dev_t)(0x40000000u | (uint32_t)((hash ^ (hash >> 30)) & 0x3FFFFFFFu));
}

// Another image of the container can be a copy of this one. The directory of a volume belongs to its device.
static int claim_directory(darwin_fs_volume *v, const char *run_path) {
    snprintf(v->run_path, sizeof(v->run_path), "%s/volumes", run_path);
    if (mkdir(v->run_path, 0700) != 0 && errno != EEXIST) {
        return -errno;
    }
    for (;; ++v->device) {
        fs_volume_directory(run_path, v->device, v->run_path);
        if (mkdir(v->run_path, 0700) == 0) {
            break;
        }
        if (errno != EEXIST) {
            return -errno;
        }
    }
    static const char *const directories[] = {"mmap", "endpoints", "scm", "waits"};
    for (size_t i = 0; i < sizeof(directories) / sizeof(directories[0]); ++i) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", v->run_path, directories[i]);
        if (mkdir(path, 0700) != 0) {
            return -errno;
        }
    }
    return 0;
}

int darwin_fs_volume_count_files(int fd, uint64_t *count) {
    apfs_volume *image;
    int err = apfs_open(fd, &(apfs_open_options){.read_only = true, .cache_slots = READ_ONLY_CACHE_SLOTS}, &image);
    if (err < 0) {
        return err;
    }
    apfs_statfs_info info;
    err = apfs_statfs(image, &info);
    *count = err < 0 ? 0 : info.num_files + info.num_dirs + info.num_symlinks + info.num_other;
    apfs_close(image);
    return err;
}

int darwin_fs_volume_open(int fd, const darwin_fs_volume_options *options, darwin_fs_volume **out) {
    darwin_fs_volume *v = calloc(1, sizeof(*v));
    if (v == nullptr) {
        return -ENOMEM;
    }
    v->read_only = options->read_only;
    v->events = options->events;
    v->shm = options->shm;
    apfs_open_options engine = {
        .read_only = options->read_only,
        .cache_slots = options->shm != nullptr ? FS_CACHE_DEFAULT_SLOTS
                       : options->read_only    ? READ_ONLY_CACHE_SLOTS
                                               : OFFLINE_CACHE_SLOTS,
        .max_size_bytes = options->read_only ? 0 : maximum_size(fd),
        .hooks =
            {
                .is_inode_open = hook_is_inode_open,
                .on_extents_changed = hook_on_extents_changed,
                .on_commit = hook_on_commit,
            },
        .hooks_ctx = v,
    };
    if (options->shm != nullptr) {
        engine.cache_shm = (uint8_t *)options->shm + options->shm->block_cache_offset;
        engine.cache_shm_size = options->shm->block_cache_size;
    }
    // Whoever waits for the lock gets it before the owner can have it again.
    pthread_mutexattr_t attributes;
    pthread_mutexattr_init(&attributes);
    pthread_mutexattr_setpolicy_np(&attributes, PTHREAD_MUTEX_POLICY_FAIRSHARE_NP);
    pthread_mutex_init(&v->lock, &attributes);
    pthread_mutexattr_destroy(&attributes);
    pthread_cond_init(&v->resume_cond, nullptr);
    pthread_cond_init(&v->copy_cond, nullptr);
    pthread_cond_init(&v->notified_cond, nullptr);
    darwin_fs_watcher_init(&v->host, -1);
    LIST_INIT(&v->stand_ins);
    LIST_INIT(&v->writers);
    v->host_events = !options->read_only && options->run_path != nullptr ? kqueue() : -1;
    int err = apfs_open(fd, &engine, &v->image);
    if (err == 0) {
        v->device = device_of(v->image);
        v->locks = fs_locks_create(v->run_path);
        err = v->locks == nullptr ? -ENOMEM : 0;
        if (err == 0 && options->run_path != nullptr) {
            err = claim_directory(v, options->run_path);
        }
        if (err < 0) {
            apfs_close(v->image);
        }
    }
    if (err < 0) {
        if (v->locks != nullptr) {
            fs_locks_destroy(v->locks);
        }
        if (v->host_events >= 0) {
            close(v->host_events);
        }
        pthread_cond_destroy(&v->notified_cond);
        pthread_cond_destroy(&v->copy_cond);
        pthread_cond_destroy(&v->resume_cond);
        pthread_mutex_destroy(&v->lock);
        free(v);
        return err;
    }
    v->fd = fd;
    if (v->shm != nullptr) {
        v->shm->case_insensitive = !apfs_is_case_sensitive(v->image);
        v->shm->read_only = v->read_only ? 1u : 0u;
    }
    v->last_commit_ns = v->last_store_ns = now_ns();
    *out = v;
    return 0;
}

static bool any_copy_storing(const darwin_fs_volume *v) {
    for (const materialized *copy = v->copies; copy != nullptr; copy = copy->next) {
        if (copy->storing) {
            return true;
        }
    }
    return false;
}

static int drain(darwin_fs_volume *v, uint64_t deadline) {
    v->draining = true;
    while (any_copy_storing(v)) {
        pthread_cond_wait(&v->copy_cond, &v->lock);
    }
    apfs_ino_t *inos;
    size_t count;
    int err = copies_list(v, &inos, &count);
    for (size_t i = 0; i < count && err == 0; ++i) {
        if (!copy_leads(find_copy(v, inos[i]))) {
            continue;
        }
        if (now_ns() >= deadline) {
            break;
        }
        int sync_err = copy_sync(v, inos[i], true);
        if (sync_err != 0) {
            err = sync_err;
        }
    }
    free(inos);
    while (any_copy_storing(v)) {
        pthread_cond_wait(&v->copy_cond, &v->lock);
    }
    return err;
}

int darwin_fs_volume_close(darwin_fs_volume *v) {
    pthread_mutex_lock(&v->lock);
    int err = v->suspended || v->read_only ? 0 : drain(v, UINT64_MAX);
    pthread_mutex_unlock(&v->lock);
    while (v->copies != nullptr) {
        materialized *copy = v->copies;
        v->copies = copy->next;
        copy_free(copy);
    }
    while (!LIST_EMPTY(&v->stand_ins)) {
        stand_in_free(LIST_FIRST(&v->stand_ins));
    }
    if (v->host_events >= 0) {
        close(v->host_events);
    }
    darwin_fs_watcher_clear(&v->host);
    fs_locks_destroy(v->locks);
    if (v->suspended) {
        apfs_abandon(v->image);
    } else {
        err = apfs_close(v->image) ?: err;
    }
    for (size_t i = 0; i < v->open_inode_cap; ++i) {
        free(v->open_inodes[i].removed);
    }
    free(v->open_inodes);
    if (v->run_path[0] != '\0') {
        darwin_remove_tree(v->run_path);
    }
    if (close(v->fd) != 0 && err == 0) {
        err = -errno;
    }
    pthread_cond_destroy(&v->notified_cond);
    pthread_cond_destroy(&v->copy_cond);
    pthread_cond_destroy(&v->resume_cond);
    pthread_mutex_destroy(&v->lock);
    free(v);
    return err;
}

dev_t darwin_fs_volume_device(const darwin_fs_volume *v) {
    return v->device;
}

void darwin_fs_volume_uuid(const darwin_fs_volume *v, uint8_t uuid[16]) {
    apfs_get_volume_uuid(v->image, uuid);
}

const char *darwin_fs_volume_directory(const darwin_fs_volume *v) {
    return v->run_path;
}

void darwin_fs_volume_lock_suspended(darwin_fs_volume *v) {
    atomic_fetch_add_explicit(&v->waiters, 1, memory_order_release);
    pthread_mutex_lock(&v->lock);
    atomic_fetch_sub_explicit(&v->waiters, 1, memory_order_relaxed);
}

bool darwin_fs_volume_lock(darwin_fs_volume *v) {
    darwin_fs_volume_lock_suspended(v);
    darwin_fs_volume_wait_resumed(v);
    if (v->stopping) {
        pthread_mutex_unlock(&v->lock);
        return false;
    }
    return true;
}

void darwin_fs_volume_unlock(darwin_fs_volume *v) {
    notify_host(v);
    bool failed = failure_unreported(v);
    v->failure_reported |= failed;
    int error = -apfs_error(v->image);
    if (v->idle && has_work(v)) {
        v->idle = false;
        v->events.wake(v->events.context);
    }
    pthread_mutex_unlock(&v->lock);
    if (failed) {
        v->events.failed(v->events.context, error);
    }
}

int darwin_fs_volume_suspend(darwin_fs_volume *v, uint64_t deadline) {
    darwin_fs_volume_lock_suspended(v);
    if (v->suspended) {
        darwin_fs_volume_unlock(v);
        return 0;
    }
    int err = 0;
    if (!v->read_only) {
        err = drain(v, deadline);
        err = apfs_commit(v->image, deadline != UINT64_MAX) ?: err;
    }
    v->suspended = true;
    v->draining = false;
    if (deadline != UINT64_MAX) {
        apfs_shrink_cache(v->image, 512);
    }
    darwin_fs_volume_unlock(v);
    return err;
}

int darwin_fs_volume_resume(darwin_fs_volume *v) {
    darwin_fs_volume_lock_suspended(v);
    int err = apfs_check_unchanged(v->image);
    if (err == 0) {
        v->suspended = false;
        v->stopping = false;
        for (size_t i = 0; i < v->open_inode_cap; ++i) {
            if (v->open_inodes[i].state == 1 && v->open_inodes[i].open_count == 0) {
                open_inode_end(v, &v->open_inodes[i]);
            }
        }
        pthread_cond_broadcast(&v->resume_cond);
    }
    darwin_fs_volume_unlock(v);
    return err;
}

void darwin_fs_volume_memory_pressure(darwin_fs_volume *v, bool critical) {
    darwin_fs_volume_lock_suspended(v);
    if (!v->suspended) {
        if (!v->read_only) {
            apfs_commit(v->image, false);
        }
        apfs_shrink_cache(v->image, critical ? 512 : 2048);
    }
    darwin_fs_volume_unlock(v);
}

uint64_t darwin_fs_volume_add_watch(darwin_fs_volume *v, apfs_ino_t ino, uint32_t events, darwin_fs_watch_fn callback,
                                    void *context) {
    darwin_fs_volume_lock_suspended(v);
    uint64_t id = ++v->next_watch_id;
    darwin_fs_watch *watch = watch_add(v, &v->host, ino, events, id);
    if (watch != nullptr) {
        watch->callback = callback;
        watch->context = context;
    } else {
        id = 0;
    }
    darwin_fs_volume_unlock(v);
    return id;
}

void darwin_fs_volume_remove_watch(darwin_fs_volume *v, uint64_t watch_id) {
    darwin_fs_volume_lock_suspended(v);
    darwin_fs_watch *watch;
    LIST_FOREACH(watch, &v->host.watches, same_watcher) {
        if (watch->id == watch_id) {
            watch_remove(watch);
            break;
        }
    }
    while (v->notifying && !pthread_equal(v->notifying_thread, pthread_self())) {
        pthread_cond_wait(&v->notified_cond, &v->lock);
    }
    pthread_mutex_unlock(&v->lock);
}
