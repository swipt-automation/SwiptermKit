#include "control/fs_server.h"

#include "control/fs_locks.h"
#include "shared/descriptors.h"
#include "shared/fs_protocol.h"
#include "shared/mach_vm_compat.h"
#include "shared/namespace.h"

#include <dirent.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

extern int pthread_chdir_np(const char *path);
extern int pthread_fchdir_np(int fd);

enum : uint32_t {
    FS_FLUSH_INTERVAL_SEC = 2u,
    FS_SCM_TOKEN_TTL_SEC = 60u,
    FS_TRANSFER_TTL_SEC = 60u,
    FS_WAKE_USER_IDENT = 1u,
    FS_ACCEPT_WAKE_IDENT = 2u,
};

typedef struct fs_client_session fs_client_session;

typedef struct {
    bool in_use;
    apfs_ino_t ino;
    uint32_t status_flags;
    uint32_t total_refs;
    // Whether it had locks of its own.
    bool locked;
    // What host code uses for the open file, or -1, and what that leases. Unless it is a stand-in, it has the offset.
    int descriptor;
    darwin_fs_lease lease;
} fs_ofd;

typedef struct {
    uint32_t ofd_id;
    uint32_t count;
} fs_owned_ofd;

typedef struct {
    uint64_t phys_block;
    uint64_t block_count;
} fs_owned_pin;

// See FS_OP_VALUE_PUT.
typedef struct {
    uint8_t *data;
    size_t size;
} fs_value;

struct fs_client_session {
    uint32_t id;
    uint64_t worker_id;
    pid_t pid;
    bool is_worker;
    bool dead;
    // How many programs used the connection before, one after another.
    uint32_t session;
    // The operations that dispatch_later has.
    uint32_t deferred;
    fs_ring_header *ring;
    size_t ring_size;
    int doorbell_fd;
    darwin_fs_watcher watcher;
    fs_owned_ofd *ofds;
    size_t ofd_live;
    size_t ofd_tomb;
    size_t ofd_cap;
    fs_owned_pin *pins;
    size_t pin_count;
    size_t pin_cap;
    darwin_fs_lease *leases;
    size_t lease_count;
    size_t lease_cap;
    fs_value values[FS_RING_SLOTS];
    // Those of FS_WRITE_MORE.
    darwin_fs_writer writers[FS_RING_SLOTS];
    // A bit for each slot whose operation waits for the writer of a file.
    uint32_t waiting;
};

typedef struct fs_transfer {
    struct fs_transfer *next;
    uint64_t token;
    fs_session_header header;
    fs_inherited_fd *fds;
    darwin_fs_lease *leases;
    size_t lease_count;
    fs_owned_pin *pins;
    size_t pin_count;
    uint64_t created_ns;
    // The process that is about to replace its program, which keeps its locks, or 0.
    pid_t replacing;
} fs_transfer;

typedef struct fs_scm_entry {
    struct fs_scm_entry *next;
    uint64_t token;
    uint32_t ofd_id;
    uint64_t created_ns;
} fs_scm_entry;

struct darwin_fs_server {
    bool worker_mode;
    bool stopping;
    bool storing;
    bool committing;
    void (*failed)(void *context, int error);
    void *context;

    int image_ro_fd;
    int listen_fd;
    int shm_ro_fd;
    int offsets_fd;
    int kq;
    int accept_kq;

    mach_port_t shm_ro_entry;
    fs_shm_header *shm;
    size_t shm_size;
    mach_port_t offsets_entry;
    // The offset of an open file is nowhere else.
    _Atomic int64_t *offsets;
    // Its lock is the one of the server as well.
    darwin_fs_volume *volume;

    pthread_t thread;
    bool thread_started;
    pthread_t accept_thread;
    bool accept_thread_started;
    // Runs what takes long, so that other programs do not wait for it.
    dispatch_queue_t queue;
    dispatch_group_t group;

    uint32_t next_client_id;
    uint32_t next_ofd_hint;
    uint64_t next_token;

    fs_ofd ofds[FS_OFD_SLOTS];

    fs_client_session **clients;
    size_t client_count;
    size_t client_cap;

    fs_transfer *transfers;
    fs_scm_entry *scm_entries;
    // Those of the volume.
    fs_locks *locks;
};

static inline uint64_t now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static inline void cpu_yield(void) {
#if defined(__aarch64__)
    __asm__ volatile("yield");
#else
    sched_yield();
#endif
}

static inline fs_shm_ofd *shm_ofds(darwin_fs_server *s) {
    return (fs_shm_ofd *)((uint8_t *)s->shm + s->shm->ofd_offset);
}

static int write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        if (n == 0) {
            return -ECONNRESET;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int send_with_descriptors(int sock, const void *data, size_t size, const int *fds, size_t fd_count) {
    struct iovec iov = {(void *)data, size};
    _Alignas(struct cmsghdr) char cbuf[CMSG_SPACE(5 * sizeof(int))] = {};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
    if (fd_count > 0) {
        size_t sz = fd_count * sizeof(int);
        msg.msg_control = cbuf;
        msg.msg_controllen = (socklen_t)CMSG_SPACE(sz);
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = (socklen_t)CMSG_LEN(sz);
        memcpy(CMSG_DATA(c), fds, sz);
    }
    ssize_t n;
    do {
        n = sendmsg(sock, &msg, 0);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) {
        return -errno;
    }
    return write_all(sock, (const uint8_t *)data + n, size - (size_t)n);
}

static inline void wake_accept_thread(darwin_fs_server *s) {
    if (s->accept_kq >= 0) {
        struct kevent ev;
        EV_SET(&ev, FS_ACCEPT_WAKE_IDENT, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
        kevent(s->accept_kq, &ev, 1, nullptr, 0, nullptr);
    }
}

static void wake_server(void *context) {
    const darwin_fs_server *s = context;
    struct kevent ev;
    EV_SET(&ev, FS_WAKE_USER_IDENT, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    kevent(s->kq, &ev, 1, nullptr, 0, nullptr);
}

static int create_anon_shm(size_t size, void **map_out, int *ro_fd_out, int *rw_fd_out) {
    char name[32];
    int rw = -1;
    for (int attempt = 0; attempt < 16; ++attempt) {
        uint64_t r = ((uint64_t)arc4random() << 32) | arc4random();
        snprintf(name, sizeof(name), "/swfs.%016llx", (unsigned long long)r);
        rw = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (rw >= 0 || errno != EEXIST) {
            break;
        }
    }
    if (rw < 0) {
        return -errno;
    }
    if (ftruncate(rw, (off_t)size) != 0) {
        int err = errno;
        shm_unlink(name);
        close(rw);
        return -err;
    }
    int ro = -1;
    if (ro_fd_out != nullptr) {
        ro = shm_open(name, O_RDONLY, 0);
        if (ro < 0) {
            int err = errno;
            shm_unlink(name);
            close(rw);
            return -err;
        }
        fcntl(ro, F_SETFD, FD_CLOEXEC);
    }
    shm_unlink(name);
    fcntl(rw, F_SETFD, FD_CLOEXEC);
    void *map = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, rw, 0);
    if (map == MAP_FAILED) {
        int err = errno;
        if (ro >= 0) {
            close(ro);
        }
        close(rw);
        return -err;
    }
    *map_out = map;
    if (ro_fd_out != nullptr) {
        *ro_fd_out = ro;
    }
    if (rw_fd_out != nullptr) {
        *rw_fd_out = rw;
    } else {
        close(rw);
    }
    return 0;
}

static int create_mach_shm(size_t size, vm_prot_t entry_prot, void **map_out, mach_port_t *entry_out) {
    mach_vm_address_t addr = 0;
    kern_return_t kr = mach_vm_allocate(mach_task_self(), &addr, size, VM_FLAGS_ANYWHERE);
    if (kr != KERN_SUCCESS) {
        return -ENOMEM;
    }
    memory_object_size_t len = size;
    mach_port_t entry = MACH_PORT_NULL;
    kr = mach_make_memory_entry_64(mach_task_self(), &len, addr, entry_prot, &entry, MACH_PORT_NULL);
    if (kr != KERN_SUCCESS || len < size) {
        if (MACH_PORT_VALID(entry)) {
            mach_port_deallocate(mach_task_self(), entry);
        }
        mach_vm_deallocate(mach_task_self(), addr, size);
        return -ENOMEM;
    }
    *map_out = (void *)addr;
    *entry_out = entry;
    return 0;
}

static void shm_publish_ofd(darwin_fs_server *s, uint32_t ofd_id) {
    const fs_ofd *src = &s->ofds[ofd_id];
    fs_shm_ofd *dst = &shm_ofds(s)[ofd_id];
    dst->ino = src->ino;
    atomic_store_explicit(&dst->status_flags, src->status_flags, memory_order_release);
    atomic_store_explicit(&dst->locked, src->locked, memory_order_release);
}

static void complete_slot(fs_client_session *client, uint32_t slot_idx, int err) {
    fs_ring_slot_hdr *slot = &client->ring->slots[slot_idx];
    slot->error = err < 0 ? -err : err;
    atomic_store_explicit(&slot->state, FS_SLOT_DONE, memory_order_seq_cst);
    if (!client->dead && client->doorbell_fd >= 0 &&
        atomic_load_explicit(&slot->client_sleeping, memory_order_seq_cst) != 0) {
        uint8_t b = 1;
        send(client->doorbell_fd, &b, 1, MSG_DONTWAIT);
    }
}

static void writer_end(darwin_fs_server *s, darwin_fs_writer *writer) {
    if (writer->ino == 0) {
        return;
    }
    darwin_fs_writer_end(s->volume, writer);
    bool any = false;
    for (size_t i = 0; i < s->client_count; ++i) {
        fs_client_session *c = s->clients[i];
        if (c->waiting != 0) {
            atomic_fetch_or_explicit(&c->ring->active_mask, c->waiting, memory_order_seq_cst);
            c->waiting = 0;
            any = true;
        }
    }
    if (any) {
        wake_server(s);
    }
}

// MARK: - OFD & Ownership Helpers

static uint32_t ofd_alloc(darwin_fs_server *s, apfs_ino_t ino, uint32_t open_flags) {
    for (uint32_t step = 0; step < FS_OFD_SLOTS - 1; ++step) {
        uint32_t id = 1 + ((s->next_ofd_hint + step) % (FS_OFD_SLOTS - 1));
        if (!s->ofds[id].in_use) {
            if (darwin_fs_hold(s->volume, ino) < 0) {
                return 0;
            }
            s->next_ofd_hint = id;
            s->ofds[id] = (fs_ofd){
                .in_use = true,
                .ino = ino,
                .status_flags = open_flags & (O_ACCMODE | O_APPEND | O_NONBLOCK | O_SYNC | O_DSYNC | O_EVTONLY),
                .total_refs = 1,
                .descriptor = -1,
            };
            atomic_store_explicit(&s->offsets[id], 0, memory_order_relaxed);
            shm_publish_ofd(s, id);
            return id;
        }
    }
    return 0;
}

static void ofd_drop(darwin_fs_server *s, uint32_t ofd_id, uint32_t count) {
    if (ofd_id == 0 || ofd_id >= FS_OFD_SLOTS || !s->ofds[ofd_id].in_use) {
        return;
    }
    fs_ofd *ofd = &s->ofds[ofd_id];
    if (ofd->total_refs > count) {
        ofd->total_refs -= count;
        return;
    }
    apfs_ino_t ino = ofd->ino;
    if (ofd->locked) {
        for (fs_lock_kind kind = FS_LOCK_FLOCK; kind <= FS_LOCK_OPEN_FILE; ++kind) {
            fs_locks_release(s->locks, &(fs_lock){.owner = {.kind = kind, .id = ofd_id}, .ino = ino, .end = INT64_MAX});
        }
        darwin_fs_unlocked(s->volume, ino);
    }
    if (ofd->descriptor >= 0) {
        close(ofd->descriptor);
        darwin_fs_lease_release(s->volume, &ofd->lease);
    }
    ofd->in_use = false;
    ofd->total_refs = 0;
    darwin_fs_unhold(s->volume, ino);
}

static int client_ofd_rehash(fs_client_session *c, size_t new_cap) {
    fs_owned_ofd *nt = calloc(new_cap, sizeof(*nt));
    if (nt == nullptr) {
        return -ENOMEM;
    }
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < c->ofd_cap; ++i) {
        uint32_t id = c->ofds[i].ofd_id;
        if (id == 0 || id == UINT32_MAX) {
            continue;
        }
        size_t pos = (size_t)fs_hash_u64(id) & mask;
        while (nt[pos].ofd_id != 0) {
            pos = (pos + 1) & mask;
        }
        nt[pos] = c->ofds[i];
    }
    free(c->ofds);
    c->ofds = nt;
    c->ofd_cap = new_cap;
    c->ofd_tomb = 0;
    return 0;
}

static int client_own_ofd(fs_client_session *c, uint32_t ofd_id, uint32_t delta) {
    if (c->ofd_cap == 0 || (c->ofd_live + c->ofd_tomb + 1) * 10 >= c->ofd_cap * 6) {
        size_t new_cap = c->ofd_cap ? c->ofd_cap : 32;
        if (c->ofd_live * 10 >= new_cap * 5) {
            new_cap *= 2;
        }
        int err = client_ofd_rehash(c, new_cap);
        if (err < 0) {
            return err;
        }
    }
    size_t mask = c->ofd_cap - 1;
    size_t pos = (size_t)fs_hash_u64(ofd_id) & mask;
    size_t first_tomb = SIZE_MAX;
    for (;;) {
        uint32_t cur = c->ofds[pos].ofd_id;
        if (cur == 0) {
            size_t dst = first_tomb != SIZE_MAX ? first_tomb : pos;
            if (first_tomb != SIZE_MAX) {
                --c->ofd_tomb;
            }
            c->ofds[dst] = (fs_owned_ofd){.ofd_id = ofd_id, .count = delta};
            ++c->ofd_live;
            return 0;
        }
        if (cur == ofd_id) {
            c->ofds[pos].count += delta;
            return 0;
        }
        if (cur == UINT32_MAX && first_tomb == SIZE_MAX) {
            first_tomb = pos;
        }
        pos = (pos + 1) & mask;
    }
}

static bool client_release_ofd(fs_client_session *c, uint32_t ofd_id) {
    if (c->ofd_cap == 0) {
        return false;
    }
    size_t mask = c->ofd_cap - 1;
    size_t pos = (size_t)fs_hash_u64(ofd_id) & mask;
    for (;;) {
        uint32_t cur = c->ofds[pos].ofd_id;
        if (cur == 0) {
            return false;
        }
        if (cur == ofd_id) {
            if (--c->ofds[pos].count == 0) {
                c->ofds[pos].ofd_id = UINT32_MAX;
                --c->ofd_live;
                ++c->ofd_tomb;
            }
            return true;
        }
        pos = (pos + 1) & mask;
    }
}

static int client_record_pin(fs_client_session *c, uint64_t phys_block, uint64_t block_count) {
    if (c->pin_count == c->pin_cap) {
        size_t cap = c->pin_cap ? c->pin_cap * 2 : 16;
        fs_owned_pin *grown = realloc(c->pins, cap * sizeof(*grown));
        if (grown == nullptr) {
            return -ENOMEM;
        }
        c->pins = grown;
        c->pin_cap = cap;
    }
    c->pins[c->pin_count++] = (fs_owned_pin){.phys_block = phys_block, .block_count = block_count};
    return 0;
}

static void client_remove_pin(fs_client_session *c, uint64_t phys_block, uint64_t block_count) {
    for (size_t i = 0; i < c->pin_count; ++i) {
        if (c->pins[i].phys_block == phys_block && c->pins[i].block_count == block_count) {
            c->pins[i] = c->pins[--c->pin_count];
            return;
        }
    }
}

static void client_own_lease(darwin_fs_server *s, fs_client_session *client, uint32_t session,
                             const darwin_fs_lease *lease) {
    if (client->dead || client->session != session) {
        darwin_fs_lease_release(s->volume, lease);
        return;
    }
    for (size_t i = 0; i < client->lease_count; ++i) {
        if (client->leases[i].ino == lease->ino) {
            client->leases[i].readers += lease->readers;
            client->leases[i].writers += lease->writers;
            return;
        }
    }
    if (client->lease_count == client->lease_cap) {
        client->lease_cap = client->lease_cap ? client->lease_cap * 2 : 8;
        client->leases = reallocf(client->leases, client->lease_cap * sizeof(*client->leases));
    }
    client->leases[client->lease_count++] = *lease;
}

static int client_release_lease(darwin_fs_server *s, fs_client_session *client, const darwin_fs_lease *lease) {
    for (size_t i = 0; i < client->lease_count; ++i) {
        darwin_fs_lease *owned = &client->leases[i];
        if (owned->ino != lease->ino) {
            continue;
        }
        if (owned->readers < lease->readers || owned->writers < lease->writers) {
            break;
        }
        owned->readers -= lease->readers;
        owned->writers -= lease->writers;
        if (owned->readers + owned->writers == 0) {
            *owned = client->leases[--client->lease_count];
        }
        darwin_fs_lease_release(s->volume, lease);
        return 0;
    }
    return -EINVAL;
}

static bool process_connected(const darwin_fs_server *s, pid_t pid, const fs_client_session *except) {
    for (size_t i = 0; i < s->client_count; ++i) {
        if (s->clients[i] != except && s->clients[i]->pid == pid) {
            return true;
        }
    }
    return false;
}

static void process_ended(darwin_fs_server *s, pid_t pid, const fs_client_session *client) {
    for (const fs_transfer *t = s->transfers; t != nullptr; t = t->next) {
        if (t->replacing == pid) {
            return;
        }
    }
    if (!process_connected(s, pid, client)) {
        fs_locks_release_all(s->locks, (fs_lock_owner){FS_LOCK_PROCESS, .id = (uint64_t)pid}, nullptr);
    }
}

static void client_drop_value(fs_client_session *c, uint32_t slot_idx) {
    free(c->values[slot_idx].data);
    c->values[slot_idx] = (fs_value){};
}

static void client_release_session_resources(darwin_fs_server *s, fs_client_session *c) {
    for (size_t i = 0; i < c->ofd_cap; ++i) {
        uint32_t id = c->ofds[i].ofd_id;
        if (id != 0 && id != UINT32_MAX) {
            uint32_t cnt = c->ofds[i].count;
            ofd_drop(s, id, cnt);
        }
        c->ofds[i] = (fs_owned_ofd){};
    }
    c->ofd_live = 0;
    c->ofd_tomb = 0;

    for (size_t i = 0; i < c->pin_count; ++i) {
        darwin_fs_unpin_extent(s->volume, c->pins[i].phys_block, c->pins[i].block_count);
    }
    c->pin_count = 0;

    for (size_t i = 0; i < c->lease_count; ++i) {
        darwin_fs_lease_release(s->volume, &c->leases[i]);
    }
    c->lease_count = 0;

    fs_locks_forget_client(s->locks, c);
    if (c->pid > 0) {
        process_ended(s, c->pid, c);
    }
    for (uint32_t i = 0; i < FS_RING_SLOTS; ++i) {
        client_drop_value(c, i);
        if ((c->waiting & (1u << i)) != 0) {
            c->waiting &= ~(1u << i);
            complete_slot(c, i, -EINTR);
        }
        writer_end(s, &c->writers[i]);
    }
    darwin_fs_watcher_clear(&c->watcher);
}

static void client_free(fs_client_session *c) {
    if (c->ring != nullptr) {
        if (c->is_worker) {
            mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)c->ring, c->ring_size);
        } else {
            munmap(c->ring, c->ring_size);
        }
    }
    free(c->ofds);
    free(c->pins);
    free(c->leases);
    free(c);
}

static void client_destroy(darwin_fs_server *s, fs_client_session *c) {
    c->dead = true;
    client_release_session_resources(s, c);
    if (c->doorbell_fd >= 0) {
        close(c->doorbell_fd);
    }
    if (c->watcher.fd >= 0) {
        close(c->watcher.fd);
    }
    if (c->deferred == 0) {
        client_free(c);
    }
}

static void transfer_free_entry(darwin_fs_server *s, fs_transfer *t, bool drop_refs) {
    if (drop_refs) {
        ofd_drop(s, t->header.cwd_ofd, 1);
        for (uint32_t i = 0; i < t->header.fd_count; ++i) {
            ofd_drop(s, t->fds[i].ofd_id, 1);
        }
        for (size_t i = 0; i < t->lease_count; ++i) {
            darwin_fs_lease_release(s->volume, &t->leases[i]);
        }
        for (size_t i = 0; i < t->pin_count; ++i) {
            darwin_fs_unpin_extent(s->volume, t->pins[i].phys_block, t->pins[i].block_count);
        }
        if (t->replacing != 0) {
            process_ended(s, t->replacing, nullptr);
        }
    }
    free(t->fds);
    free(t->leases);
    free(t->pins);
    free(t);
}

static fs_transfer *transfer_take(darwin_fs_server *s, uint64_t token) {
    if (token == 0) {
        return nullptr;
    }
    fs_transfer **link = &s->transfers;
    while (*link != nullptr) {
        if ((*link)->token == token) {
            fs_transfer *t = *link;
            *link = t->next;
            return t;
        }
        link = &(*link)->next;
    }
    return nullptr;
}

static void transfer_adopt(darwin_fs_server *s, fs_client_session *c, fs_transfer *t) {
    if (t->header.cwd_ofd != 0 && t->header.cwd_ofd < FS_OFD_SLOTS && s->ofds[t->header.cwd_ofd].in_use) {
        if (client_own_ofd(c, t->header.cwd_ofd, 1) < 0) {
            ofd_drop(s, t->header.cwd_ofd, 1);
        }
    }
    for (uint32_t i = 0; i < t->header.fd_count; ++i) {
        uint32_t id = t->fds[i].ofd_id;
        if (id != 0 && id < FS_OFD_SLOTS && s->ofds[id].in_use) {
            if (client_own_ofd(c, id, 1) < 0) {
                ofd_drop(s, id, 1);
            }
        }
    }
    for (size_t i = 0; i < t->lease_count; ++i) {
        client_own_lease(s, c, c->session, &t->leases[i]);
    }
    for (size_t i = 0; i < t->pin_count; ++i) {
        if (client_record_pin(c, t->pins[i].phys_block, t->pins[i].block_count) < 0) {
            darwin_fs_unpin_extent(s->volume, t->pins[i].phys_block, t->pins[i].block_count);
        }
    }
}

static void sweep_stale_leases(darwin_fs_server *s, uint64_t now) {
    uint64_t t_ttl = (uint64_t)FS_TRANSFER_TTL_SEC * NSEC_PER_SEC;
    fs_transfer **tlink = &s->transfers;
    while (*tlink != nullptr) {
        fs_transfer *t = *tlink;
        if (now > t->created_ns && now - t->created_ns > t_ttl) {
            *tlink = t->next;
            transfer_free_entry(s, t, true);
        } else {
            tlink = &t->next;
        }
    }
    uint64_t s_ttl = (uint64_t)FS_SCM_TOKEN_TTL_SEC * NSEC_PER_SEC;
    fs_scm_entry **slink = &s->scm_entries;
    while (*slink != nullptr) {
        fs_scm_entry *e = *slink;
        if (now > e->created_ns && now - e->created_ns > s_ttl) {
            *slink = e->next;
            ofd_drop(s, e->ofd_id, 1);
            free(e);
        } else {
            slink = &e->next;
        }
    }
}

// MARK: - RPC Dispatch

static int client_open(darwin_fs_server *s, fs_client_session *c, apfs_ino_t ino, uint32_t flags, uint64_t *ofd_out) {
    uint32_t ofd_id = ofd_alloc(s, ino, flags);
    if (ofd_id == 0) {
        return -ENFILE;
    }
    int err = client_own_ofd(c, ofd_id, 1);
    if (err < 0) {
        ofd_drop(s, ofd_id, 1);
        return err;
    }
    *ofd_out = ofd_id;
    return 0;
}

static bool ofd_writable(const fs_ofd *ofd) {
    return (ofd->status_flags & O_ACCMODE) != O_RDONLY;
}

// Answers with what `get` returns. Without a size the client only wants to know the length.
static int read_value(fs_client_session *c, uint32_t slot_idx, ssize_t (^get)(void *buffer, size_t size)) {
    fs_ring_slot_hdr *slot = &c->ring->slots[slot_idx];
    size_t size = (size_t)slot->arg2;
    uint8_t *data = fs_ring_slot_data(c->ring, slot_idx);
    ssize_t length = size > 0 && size <= FS_RING_SLOT_DATA ? get(data, size) : get(nullptr, 0);
    if (length < 0) {
        return (int)length;
    }
    slot->res0 = (uint64_t)length;
    if (size <= FS_RING_SLOT_DATA) {
        slot->out_len = size > 0 ? (uint32_t)length : 0;
        return 0;
    }
    if ((size_t)length > size) {
        return -ERANGE;
    }
    fs_value value = {.data = malloc((size_t)length + 1), .size = (size_t)length};
    if (value.data == nullptr) {
        return -ENOMEM;
    }
    length = get(value.data, value.size);
    if (length < 0) {
        free(value.data);
        return (int)length;
    }
    c->values[slot_idx] = value;
    slot->out_len = (uint32_t)MIN(value.size, FS_RING_SLOT_DATA);
    memcpy(data, value.data, slot->out_len);
    return 0;
}

// The descriptor with the offset of the open file, or -1 if that is in the shared memory.
static int ofd_descriptor(const fs_ofd *ofd) {
    return ofd->lease.stand_ins == 0 ? ofd->descriptor : -1;
}

static int ofd_open_host(darwin_fs_server *s, uint32_t ofd_id) {
    fs_ofd *ofd = &s->ofds[ofd_id];
    if (ofd->descriptor >= 0) {
        return 0;
    }
    ++ofd->total_refs;
    darwin_fs_lease lease;
    int fd = darwin_fs_open_host(s->volume, ofd->ino, ofd->status_flags, &lease);
    if (fd >= 0 && ofd->descriptor < 0) {
        ofd->descriptor = fd;
        ofd->lease = lease;
        if (ofd_descriptor(ofd) >= 0) {
            lseek(fd, atomic_exchange_explicit(&s->offsets[ofd_id], FS_OFFSET_HOST, memory_order_acq_rel), SEEK_SET);
        }
    } else if (fd >= 0) {
        close(fd);
        darwin_fs_lease_release(s->volume, &lease);
    }
    ofd_drop(s, ofd_id, 1);
    return fd < 0 ? fd : 0;
}

// Ends a write that returned `written`, unless there is more to come.
static int part_written(darwin_fs_server *s, darwin_fs_writer *writer, apfs_ino_t ino, uint32_t status_flags,
                        ssize_t written, bool more) {
    if (more) {
        darwin_fs_writer_begin(s->volume, writer, ino);
        return 0;
    }
    int err = (written > 0 || writer->ino != 0) && (status_flags & (O_SYNC | O_DSYNC)) != 0
                  ? darwin_fs_sync(s->volume, ino, (status_flags & O_SYNC) != 0)
                  : 0;
    return written < 0 ? (int)written : err;
}

// `session` is the one of the client that asked for the operation.
static void dispatch_slot(darwin_fs_server *s, fs_client_session *c, uint32_t slot_idx, uint32_t session) {
    fs_ring_slot_hdr *slot = &c->ring->slots[slot_idx];
    uint8_t *data = fs_ring_slot_data(c->ring, slot_idx);
    slot->out_len = 0;
    slot->res0 = 0;
    slot->res1 = 0;
    int err = 0;
    darwin_fs_volume *v = s->volume;
    const char *name = (const char *)data;
    size_t in_len = slot->in_len;
    darwin_fs_writer *writer = &c->writers[slot_idx];
    bool more = false;
    if (in_len > FS_RING_SLOT_DATA || darwin_fs_volume_stopped(v)) {
        writer_end(s, writer);
        complete_slot(c, slot_idx, in_len > FS_RING_SLOT_DATA ? -EINVAL : -EIO);
        return;
    }
    if (slot->op != FS_OP_VALUE_PUT && slot->op != FS_OP_VALUE_GET && slot->op != FS_OP_SETXATTR) {
        client_drop_value(c, slot_idx);
    }

    switch (slot->op) {
    case FS_OP_NOP:
        break;

    case FS_OP_SESSION_BEGIN: {
        c->pid = (pid_t)slot->arg0;
        fs_transfer *t = transfer_take(s, slot->arg1);
        // What the program before this one had, except for the locks on files that it does not hand over.
        fs_locks_release_all(s->locks, (fs_lock_owner){FS_LOCK_PROCESS, .id = slot->arg0}, ^(apfs_ino_t ino) {
            bool kept = false;
            for (uint32_t i = 0; t != nullptr && t->replacing == c->pid && !kept && i < t->header.fd_count; ++i) {
                kept = s->ofds[t->fds[i].ofd_id].ino == ino;
            }
            return kept;
        });
        if (t != nullptr) {
            t->header.locks = t->replacing != 0;
            transfer_adopt(s, c, t);
            size_t size = t->header.fd_count * sizeof(fs_inherited_fd);
            memcpy(data, &t->header, sizeof(t->header));
            memcpy(data + sizeof(t->header), t->fds, size);
            slot->out_len = (uint32_t)(sizeof(t->header) + size);
            transfer_free_entry(s, t, false);
        } else if (slot->arg1 != 0) {
            err = -ENOENT;
        }
        break;
    }

    case FS_OP_SESSION_END:
        client_release_session_resources(s, c);
        c->pid = 0;
        ++c->session;
        break;

    case FS_OP_TRANSFER_PREPARE: {
        fs_session_header request;
        memcpy(&request, data, sizeof(request));
        uint32_t cwd_ofd = request.cwd_ofd;
        uint32_t count = request.fd_count;
        if (in_len != sizeof(request) + count * sizeof(fs_inherited_fd)) {
            err = -EINVAL;
            break;
        }
        fs_transfer *t = calloc(1, sizeof(*t));
        if (t == nullptr) {
            err = -ENOMEM;
            break;
        }
        t->token = ++s->next_token;
        t->created_ns = now_ns();
        t->header.next = request.next;
        t->replacing = slot->flags == FS_TRANSFER_REPLACE ? c->pid : 0;
        if (cwd_ofd != 0 && cwd_ofd < FS_OFD_SLOTS && s->ofds[cwd_ofd].in_use) {
            t->header.cwd_ofd = cwd_ofd;
            ++s->ofds[cwd_ofd].total_refs;
        }
        if (count > 0) {
            t->fds = malloc(count * sizeof(*t->fds));
            if (t->fds == nullptr) {
                transfer_free_entry(s, t, true);
                err = -ENOMEM;
                break;
            }
            const fs_inherited_fd *files = (const fs_inherited_fd *)(data + sizeof(request));
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t id = files[i].ofd_id;
                if (id != 0 && id < FS_OFD_SLOTS && s->ofds[id].in_use) {
                    ++s->ofds[id].total_refs;
                    t->fds[t->header.fd_count++] = files[i];
                }
            }
        }
        if (slot->flags == FS_TRANSFER_FORK) {
            if (c->lease_count > 0) {
                t->leases = malloc(c->lease_count * sizeof(*t->leases));
                if (t->leases == nullptr) {
                    transfer_free_entry(s, t, true);
                    err = -ENOMEM;
                    break;
                }
                for (size_t i = 0; i < c->lease_count; ++i) {
                    darwin_fs_lease_retain(v, &c->leases[i]);
                    t->leases[t->lease_count++] = c->leases[i];
                }
            }
            if (c->pin_count > 0) {
                t->pins = malloc(c->pin_count * sizeof(*t->pins));
                if (t->pins == nullptr) {
                    transfer_free_entry(s, t, true);
                    err = -ENOMEM;
                    break;
                }
                for (size_t i = 0; i < c->pin_count; ++i) {
                    if (darwin_fs_pin_extent(v, c->pins[i].phys_block, c->pins[i].block_count) == 0) {
                        t->pins[t->pin_count++] = c->pins[i];
                    }
                }
            }
        }
        t->next = s->transfers;
        s->transfers = t;
        slot->res0 = t->token;
        break;
    }

    case FS_OP_TRANSFER_ABORT: {
        fs_transfer *t = transfer_take(s, slot->arg0);
        if (t != nullptr) {
            slot->res0 = t->header.next.token;
            slot->res1 = (uint64_t)t->header.next.device;
            transfer_free_entry(s, t, true);
        }
        break;
    }

    case FS_OP_LOOKUP: {
        apfs_ino_t ino;
        uint8_t type;
        err = darwin_fs_lookup(v, slot->arg0, name, in_len, &ino, &type,
                               (slot->flags & 1u) != 0 ? &slot->stat_buf : nullptr);
        slot->res0 = ino;
        slot->res1 = type;
        break;
    }

    case FS_OP_GETATTR:
        err = darwin_fs_getattr(v, slot->arg0, &slot->stat_buf);
        break;

    case FS_OP_SETATTR:
        err = darwin_fs_setattr(v, slot->arg0, (uint32_t)slot->arg2, &slot->stat_buf);
        break;

    case FS_OP_GET_PATH: {
        bool removed;
        err = darwin_fs_get_path(v, slot->arg0, (char *)data, FS_RING_SLOT_DATA, &removed);
        if (err == 0) {
            slot->out_len = (uint32_t)strlen(name);
            slot->res0 = removed;
        }
        break;
    }

    case FS_OP_OPEN: {
        apfs_ino_t ino = slot->arg0;
        err = darwin_fs_getattr(v, ino, &slot->stat_buf);
        if (err == 0 && ((slot->flags & O_ACCMODE) != O_RDONLY || (slot->flags & O_TRUNC) != 0)) {
            bool appending = (slot->flags & (O_APPEND | O_TRUNC)) == O_APPEND;
            uint32_t fixed = UF_IMMUTABLE | SF_IMMUTABLE | (appending ? 0 : UF_APPEND | SF_APPEND);
            err = (slot->stat_buf.bsd_flags & fixed) != 0 ? -EPERM : 0;
        }
        if (err == 0 && (slot->flags & O_TRUNC) != 0 && S_ISREG(slot->stat_buf.mode)) {
            err = darwin_fs_truncate(v, ino, 0) ?: darwin_fs_getattr(v, ino, &slot->stat_buf);
        }
        if (err == 0) {
            err = client_open(s, c, ino, slot->flags, &slot->res0);
        }
        if (err == 0) {
            darwin_fs_publish_extents(v, ino);
        }
        break;
    }

    case FS_OP_CREATE:
        err = darwin_fs_create(v, slot->arg0, name, in_len, (mode_t)slot->mode, slot->uid, slot->gid, &slot->stat_buf);
        if (err == 0) {
            err = client_open(s, c, slot->stat_buf.ino, slot->flags, &slot->res0);
        }
        break;

    case FS_OP_CLOSE: {
        uint32_t ofd_id = (uint32_t)slot->arg0;
        if (ofd_id == 0 || ofd_id >= FS_OFD_SLOTS || !s->ofds[ofd_id].in_use) {
            err = -EBADF;
            break;
        }
        fs_locks_release(s->locks, &(fs_lock){.owner = {FS_LOCK_PROCESS, .id = (uint64_t)c->pid},
                                              .ino = s->ofds[ofd_id].ino,
                                              .end = INT64_MAX});
        // What was written to the file may not be stored yet.
        err = ofd_writable(&s->ofds[ofd_id]) ? darwin_fs_volume_error(v) : 0;
        if (client_release_ofd(c, ofd_id)) {
            ofd_drop(s, ofd_id, 1);
        }
        break;
    }

    case FS_OP_DUP_OFD: {
        uint32_t ofd_id = (uint32_t)slot->arg0;
        if (ofd_id == 0 || ofd_id >= FS_OFD_SLOTS || !s->ofds[ofd_id].in_use) {
            err = -EBADF;
            break;
        }
        if (client_own_ofd(c, ofd_id, 1) < 0) {
            err = -ENOMEM;
            break;
        }
        ++s->ofds[ofd_id].total_refs;
        break;
    }

    case FS_OP_SETFL: {
        uint32_t ofd_id = (uint32_t)slot->arg0;
        if (ofd_id == 0 || ofd_id >= FS_OFD_SLOTS || !s->ofds[ofd_id].in_use) {
            err = -EBADF;
            break;
        }
        uint32_t changeable = O_APPEND | O_NONBLOCK | O_SYNC | O_DSYNC;
        s->ofds[ofd_id].status_flags = (s->ofds[ofd_id].status_flags & ~changeable) | (slot->flags & changeable);
        if (ofd_descriptor(&s->ofds[ofd_id]) >= 0) {
            fcntl(s->ofds[ofd_id].descriptor, F_SETFL, s->ofds[ofd_id].status_flags & changeable);
        }
        shm_publish_ofd(s, ofd_id);
        break;
    }

    case FS_OP_PREAD: {
        ssize_t n = darwin_fs_read(v, slot->arg0, data, MIN((size_t)slot->arg2, FS_RING_SLOT_DATA), slot->arg1);
        if (n < 0) {
            err = (int)n;
        } else {
            slot->out_len = (uint32_t)n;
            slot->res0 = (uint64_t)n;
            darwin_fs_publish_extents(v, slot->arg0);
        }
        break;
    }

    case FS_OP_PWRITE: {
        apfs_ino_t ino = slot->arg0;
        uint32_t ofd_id = (uint32_t)slot->arg3;
        uint32_t flags =
            ofd_id != 0 && ofd_id < FS_OFD_SLOTS && s->ofds[ofd_id].in_use ? s->ofds[ofd_id].status_flags : 0;
        ssize_t n = darwin_fs_write(v, ino, data, in_len, slot->arg1, nullptr);
        more = (slot->flags & FS_WRITE_MORE) != 0 && n == (ssize_t)in_len;
        err = part_written(s, writer, ino, flags, n, more);
        slot->res0 = (uint64_t)MAX(n, 0);
        break;
    }

    case FS_OP_READ_HOST: {
        uint32_t ofd_id = (uint32_t)slot->arg0;
        if (ofd_id == 0 || ofd_id >= FS_OFD_SLOTS || !s->ofds[ofd_id].in_use) {
            err = -EBADF;
            break;
        }
        ssize_t n = read(ofd_descriptor(&s->ofds[ofd_id]), data, MIN((size_t)slot->arg2, FS_RING_SLOT_DATA));
        if (n < 0) {
            err = -errno;
        } else {
            slot->out_len = (uint32_t)n;
        }
        break;
    }

    case FS_OP_SEEK_HOST: {
        uint32_t ofd_id = (uint32_t)slot->arg0;
        if (ofd_id == 0 || ofd_id >= FS_OFD_SLOTS || !s->ofds[ofd_id].in_use) {
            err = -EBADF;
            break;
        }
        const fs_ofd *ofd = &s->ofds[ofd_id];
        off_t offset = (off_t)slot->arg1;
        int whence = (int)slot->arg3;
        if (whence == SEEK_DATA || whence == SEEK_HOLE) {
            uint64_t found = 0;
            err = offset < 0 ? -EINVAL : darwin_fs_seek(v, ofd->ino, (uint64_t)offset, whence == SEEK_HOLE, &found);
            offset = (off_t)found;
            whence = SEEK_SET;
        }
        if (err == 0 && (offset = lseek(ofd_descriptor(ofd), offset, whence)) < 0) {
            err = -errno;
        }
        slot->res0 = (uint64_t)offset;
        break;
    }

    case FS_OP_WRITE: {
        uint32_t ofd_id = (uint32_t)slot->arg0;
        if (ofd_id == 0 || ofd_id >= FS_OFD_SLOTS || !s->ofds[ofd_id].in_use) {
            err = -EBADF;
            break;
        }
        apfs_ino_t ino = s->ofds[ofd_id].ino;
        uint32_t flags = s->ofds[ofd_id].status_flags;
        int descriptor = ofd_descriptor(&s->ofds[ofd_id]);
        apfs_stat stat = {};
        ssize_t n = descriptor >= 0 ? darwin_fs_write_host(v, ino, descriptor, data, in_len, nullptr)
                                    : darwin_fs_getattr(v, ino, &stat);
        if (descriptor < 0 && n == 0) {
            n = darwin_fs_write(v, ino, data, in_len, stat.size, nullptr);
        }
        more = (slot->flags & FS_WRITE_MORE) != 0 && n == (ssize_t)in_len;
        if (descriptor < 0 && !more && (n > 0 || writer->ino != 0)) {
            atomic_store_explicit(&s->offsets[ofd_id], (int64_t)stat.size + MAX(n, 0), memory_order_release);
        }
        err = part_written(s, writer, ino, flags, n, more);
        slot->res0 = (uint64_t)MAX(n, 0);
        break;
    }

    case FS_OP_TRUNCATE:
        err = darwin_fs_truncate(v, slot->arg0, slot->arg1);
        break;

    case FS_OP_PUNCH_HOLE:
        err = darwin_fs_punch_hole(v, slot->arg0, slot->arg1, slot->arg2);
        break;

    case FS_OP_SYNC:
        darwin_fs_volume_store_copies(v);
        err = darwin_fs_sync(v, APFS_ROOT_INO, (slot->flags & 1u) != 0);
        break;

    case FS_OP_FSYNC:
        err = darwin_fs_sync(v, slot->arg0, (slot->flags & 1u) != 0);
        break;

    case FS_OP_READDIR: {
        apfs_ino_t dir_ino = slot->arg0;
        uint64_t cookie = slot->arg1;
        if (cookie == UINT64_MAX) {
            slot->res0 = 0;
            slot->res1 = UINT64_MAX;
            slot->out_len = 0;
            break;
        }
        size_t max_entries = (size_t)slot->arg2;
        size_t total_count = 0;
        size_t out_off = 0;
        apfs_dirent batch[64];
        while (total_count < max_entries && out_off < FS_RING_SLOT_DATA) {
            size_t want = max_entries - total_count;
            if (want > 64) {
                want = 64;
            }
            uint64_t batch_start = cookie;
            size_t batch_count = 0;
            int rerr = darwin_fs_readdir(v, dir_ino, &cookie, batch, want, &batch_count);
            if (rerr < 0) {
                if (total_count == 0) {
                    err = rerr;
                } else {
                    cookie = batch_start;
                }
                break;
            }
            if (batch_count == 0) {
                cookie = UINT64_MAX;
                break;
            }
            bool full = false;
            for (size_t i = 0; i < batch_count; ++i) {
                size_t need = fs_wire_dirent_size(batch[i].name_len);
                if (out_off + need > FS_RING_SLOT_DATA) {
                    cookie = i == 0 ? batch_start : batch[i - 1].next_cookie;
                    full = true;
                    break;
                }
                fs_wire_dirent *wd = (fs_wire_dirent *)(data + out_off);
                wd->ino = batch[i].ino;
                wd->next_cookie = batch[i].next_cookie;
                wd->name_len = batch[i].name_len;
                wd->dtype = batch[i].dtype;
                wd->reserved = 0;
                memcpy(wd->name, batch[i].name, batch[i].name_len);
                size_t tail = need - (offsetof(fs_wire_dirent, name) + batch[i].name_len);
                memset(wd->name + batch[i].name_len, 0, tail);
                out_off += need;
                ++total_count;
            }
            if (full || cookie == UINT64_MAX) {
                break;
            }
        }
        if (err == 0) {
            slot->res0 = total_count;
            slot->res1 = cookie;
            slot->out_len = (uint32_t)out_off;
        }
        break;
    }

    case FS_OP_SEEK_DATA_HOLE:
        err = darwin_fs_seek(v, slot->arg0, slot->arg1, (slot->flags & 1u) != 0, &slot->res0);
        break;

    case FS_OP_MKDIR:
        err = darwin_fs_mkdir(v, slot->arg0, name, in_len, (mode_t)slot->mode, slot->uid, slot->gid, &slot->stat_buf);
        break;

    case FS_OP_MKNOD:
        err = darwin_fs_mknod(v, slot->arg0, name, in_len, (mode_t)slot->mode, slot->uid, slot->gid, (dev_t)slot->arg3,
                              &slot->stat_buf);
        break;

    case FS_OP_SYMLINK: {
        size_t length = (size_t)slot->arg2;
        size_t target_length = (size_t)slot->arg3;
        err = length > in_len || target_length > in_len - length
                  ? -EINVAL
                  : darwin_fs_symlink(v, slot->arg0, name, length, name + length, target_length, slot->mode, slot->uid,
                                      slot->gid, &slot->stat_buf);
        break;
    }

    case FS_OP_READLINK: {
        ssize_t n = darwin_fs_readlink(v, slot->arg0, (char *)data, MIN((size_t)slot->arg2, FS_RING_SLOT_DATA));
        if (n < 0) {
            err = (int)n;
        } else {
            slot->out_len = (uint32_t)n;
        }
        break;
    }

    case FS_OP_LINK:
        err = darwin_fs_link(v, slot->arg0, slot->arg1, name, in_len);
        break;

    case FS_OP_UNLINK:
        err = darwin_fs_unlink(v, slot->arg0, name, in_len);
        break;

    case FS_OP_RMDIR:
        err = darwin_fs_rmdir(v, slot->arg0, name, in_len);
        break;

    case FS_OP_RENAME: {
        size_t from_length = (size_t)slot->arg2;
        size_t to_length = (size_t)slot->arg3;
        err = from_length > in_len || to_length > in_len - from_length
                  ? -EINVAL
                  : darwin_fs_rename(v, slot->arg0, name, from_length, slot->arg1, name + from_length, to_length,
                                     slot->flags);
        break;
    }

    case FS_OP_CLONEFILE:
        err = darwin_fs_clone(v, slot->arg0, slot->arg1, name, in_len,
                              &(apfs_clone_options){.uid = slot->uid,
                                                    .gid = slot->gid,
                                                    .mode = (uint16_t)slot->mode,
                                                    .keep_owner = (slot->flags & FS_CLONE_KEEP_OWNER) != 0,
                                                    .security = (slot->flags & FS_CLONE_SECURITY) != 0},
                              &slot->stat_buf);
        break;

    case FS_OP_STATFS: {
        apfs_statfs_info info = {};
        err = darwin_fs_statfs(v, &info);
        if (err == 0) {
            memcpy(data, &info, sizeof(info));
            slot->out_len = (uint32_t)sizeof(info);
        }
        break;
    }

    case FS_OP_MAP_EXTENTS: {
        apfs_extent *extents = (apfs_extent *)data;
        size_t count = 0;
        err = (slot->flags & FS_MAP_ALIGN) != 0 ? darwin_fs_align(v, slot->arg0, slot->arg1, slot->arg2) : 0;
        if (err == 0) {
            err = darwin_fs_map_extents(v, slot->arg0, slot->arg1, slot->arg2, extents,
                                        MIN(slot->arg3, FS_RING_SLOT_DATA / sizeof(*extents)), &count, &slot->res1);
        }
        size_t recorded = 0;
        while (recorded < count &&
               client_record_pin(c, extents[recorded].phys_block, extents[recorded].length / APFS_BLOCK_SIZE) == 0) {
            ++recorded;
        }
        for (size_t i = recorded; i < count; ++i) {
            darwin_fs_unpin_extent(v, extents[i].phys_block, extents[i].length / APFS_BLOCK_SIZE);
        }
        if (err == 0) {
            slot->res0 = recorded;
            slot->out_len = (uint32_t)(recorded * sizeof(*extents));
        }
        break;
    }

    case FS_OP_UNMAP_EXTENT:
        err = darwin_fs_unpin_extent(v, slot->arg0, slot->arg1);
        if (err == 0) {
            client_remove_pin(c, slot->arg0, slot->arg1);
        }
        break;

    case FS_OP_VALUE_PUT: {
        fs_value *value = &c->values[slot_idx];
        if (slot->arg0 == 0) {
            client_drop_value(c, slot_idx);
            value->data = malloc(slot->arg1);
            value->size = value->data != nullptr ? slot->arg1 : 0;
        }
        if (value->data == nullptr || slot->arg0 > value->size || in_len > value->size - slot->arg0) {
            err = slot->arg0 == 0 ? -ENOMEM : -EINVAL;
            break;
        }
        memcpy(value->data + slot->arg0, data, in_len);
        break;
    }

    case FS_OP_VALUE_GET: {
        const fs_value *value = &c->values[slot_idx];
        if (slot->arg0 > value->size) {
            err = -EINVAL;
            break;
        }
        slot->out_len = (uint32_t)MIN(value->size - slot->arg0, FS_RING_SLOT_DATA);
        memcpy(data, value->data + slot->arg0, slot->out_len);
        break;
    }

    case FS_OP_GETXATTR: {
        if (in_len > APFS_XATTR_NAME_MAX) {
            err = -ENAMETOOLONG;
            break;
        }
        char attribute[APFS_XATTR_NAME_MAX + 1];
        memcpy(attribute, data, in_len);
        attribute[in_len] = '\0';
        const char *wanted = attribute;
        err = read_value(c, slot_idx, ^ssize_t(void *buffer, size_t size) {
            return darwin_fs_getxattr(v, slot->arg0, wanted, buffer, size, slot->arg1);
        });
        break;
    }

    case FS_OP_SETXATTR: {
        size_t nlen = (size_t)slot->arg2;
        if (nlen > APFS_XATTR_NAME_MAX || nlen >= in_len || name[nlen] != '\0') {
            err = -EINVAL;
            break;
        }
        const fs_value *value = &c->values[slot_idx];
        bool kept = value->data != nullptr;
        err = darwin_fs_setxattr(v, slot->arg0, name, kept ? value->data : data + nlen + 1,
                                 kept ? value->size : in_len - nlen - 1, slot->arg1, slot->flags);
        client_drop_value(c, slot_idx);
        break;
    }

    case FS_OP_REMOVEXATTR: {
        size_t nlen = slot->in_len;
        if (nlen > APFS_XATTR_NAME_MAX) {
            err = -ENAMETOOLONG;
            break;
        }
        char attribute[APFS_XATTR_NAME_MAX + 1];
        memcpy(attribute, data, nlen);
        attribute[nlen] = '\0';
        err = darwin_fs_removexattr(v, slot->arg0, attribute);
        break;
    }

    case FS_OP_LISTXATTR:
        err = read_value(c, slot_idx, ^ssize_t(void *buffer, size_t size) {
            return darwin_fs_listxattr(v, slot->arg0, buffer, size);
        });
        break;

    case FS_OP_LOCK:
    case FS_OP_UNLOCK:
    case FS_OP_LOCK_QUERY: {
        uint32_t ofd_id = (uint32_t)slot->arg0;
        if (ofd_id == 0 || ofd_id >= FS_OFD_SLOTS || !s->ofds[ofd_id].in_use) {
            err = -EBADF;
            break;
        }
        fs_ofd *ofd = &s->ofds[ofd_id];
        fs_lock_kind kind = (fs_lock_kind)(slot->flags & FS_LOCK_KIND_MASK);
        fs_lock lock = {
            .owner = {kind, .id = kind == FS_LOCK_PROCESS ? (uint64_t)c->pid : ofd_id},
            .ino = ofd->ino,
            .start = (int64_t)slot->arg1,
            .end = (int64_t)slot->arg2,
            .exclusive = (slot->flags & FS_LOCK_EXCLUSIVE) != 0,
        };
        if (slot->op == FS_OP_LOCK_QUERY) {
            if (fs_locks_conflict(s->locks, &lock, &lock)) {
                memcpy(data, &lock, sizeof(lock));
                slot->out_len = sizeof(lock);
            }
        } else if (slot->op == FS_OP_UNLOCK) {
            err = fs_locks_release(s->locks, &lock);
            if (err == 0 && kind != FS_LOCK_PROCESS) {
                darwin_fs_unlocked(v, ofd->ino);
            }
        } else {
            if (kind != FS_LOCK_PROCESS) {
                ofd->locked = true;
                shm_publish_ofd(s, ofd_id);
            }
            err = fs_locks_acquire(s->locks, &lock, c, slot->arg3 != FS_LOCK_NO_WAIT ? &slot->res0 : nullptr);
            if (err == 0 && slot->res0 != 0 && slot->arg3 != FS_LOCK_WAIT_FOREVER) {
                struct kevent timer;
                EV_SET(&timer, slot->res0, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_NSECONDS | NOTE_CRITICAL,
                       (intptr_t)MIN(slot->arg3, (uint64_t)INTPTR_MAX), nullptr);
                kevent(s->kq, &timer, 1, nullptr, 0, nullptr);
            }
        }
        break;
    }

    case FS_OP_LOCK_END_WAIT: {
        struct kevent timer;
        EV_SET(&timer, slot->arg0, EVFILT_TIMER, EV_DELETE, 0, 0, nullptr);
        kevent(s->kq, &timer, 1, nullptr, 0, nullptr);
        err = fs_locks_end_wait(s->locks, c, slot->arg0);
        break;
    }

    case FS_OP_MATERIALIZE: {
        bool writable = (slot->flags & 1u) != 0;
        err = darwin_fs_materialize(v, slot->arg0, writable, (char *)data, &slot->res0);
        if (err == 0) {
            client_own_lease(s, c, session,
                             &(darwin_fs_lease){.ino = slot->arg0, .readers = !writable, .writers = writable});
            slot->out_len = (uint32_t)strlen(name);
        }
        break;
    }

    case FS_OP_MATERIALIZED_SYNC:
        err = darwin_fs_materialized_sync(v, slot->arg0);
        break;

    case FS_OP_LEASE_RELEASE:
        err = client_release_lease(
            s, c,
            &(darwin_fs_lease){.ino = slot->arg0, .readers = (uint32_t)slot->arg1, .writers = (uint32_t)slot->arg2});
        break;

    case FS_OP_OPEN_HOST: {
        uint32_t ofd_id = (uint32_t)slot->arg0;
        if (ofd_id == 0 || ofd_id >= FS_OFD_SLOTS || !s->ofds[ofd_id].in_use) {
            err = -EBADF;
            break;
        }
        err = ofd_open_host(s, ofd_id);
        if (err == 0 && !c->dead) {
            uint8_t byte = (uint8_t)slot_idx;
            err = send_with_descriptors(c->doorbell_fd, &byte, sizeof(byte), &s->ofds[ofd_id].descriptor, 1);
        }
        break;
    }

    case FS_OP_SCM_EXPORT: {
        uint32_t ofd_id = (uint32_t)slot->arg0;
        if (ofd_id == 0 || ofd_id >= FS_OFD_SLOTS || !s->ofds[ofd_id].in_use) {
            err = -EBADF;
            break;
        }
        fs_scm_entry *e = calloc(1, sizeof(*e));
        if (e == nullptr) {
            err = -ENOMEM;
            break;
        }
        e->token = ++s->next_token;
        e->ofd_id = ofd_id;
        e->created_ns = now_ns();
        ++s->ofds[ofd_id].total_refs;
        e->next = s->scm_entries;
        s->scm_entries = e;
        slot->res0 = e->token;
        break;
    }

    case FS_OP_SCM_REDEEM: {
        uint64_t token = slot->arg0;
        fs_scm_entry **link = &s->scm_entries;
        while (*link != nullptr && (*link)->token != token) {
            link = &(*link)->next;
        }
        if (*link == nullptr) {
            err = -ENOENT;
            break;
        }
        fs_scm_entry *e = *link;
        *link = e->next;
        uint32_t ofd_id = e->ofd_id;
        free(e);
        if (!s->ofds[ofd_id].in_use) {
            err = -EBADF;
            break;
        }
        if (client_own_ofd(c, ofd_id, 1) < 0) {
            ofd_drop(s, ofd_id, 1);
            err = -ENOMEM;
            break;
        }
        slot->res0 = ofd_id;
        slot->stat_buf.ino = s->ofds[ofd_id].ino;
        break;
    }

    case FS_OP_SCM_ABORT: {
        uint64_t token = slot->arg0;
        fs_scm_entry **link = &s->scm_entries;
        while (*link != nullptr && (*link)->token != token) {
            link = &(*link)->next;
        }
        if (*link != nullptr) {
            fs_scm_entry *e = *link;
            *link = e->next;
            ofd_drop(s, e->ofd_id, 1);
            free(e);
        }
        break;
    }

    case FS_OP_VNODE_WATCH:
        err = darwin_fs_watch_add(v, &c->watcher, slot->arg0, slot->flags, slot->arg1);
        break;

    case FS_OP_VNODE_UNWATCH:
        darwin_fs_watch_remove(v, &c->watcher, slot->arg0, slot->arg1);
        break;

    case FS_OP_VNODE_EVENTS: {
        size_t count =
            darwin_fs_watcher_take(&c->watcher, (fs_vnode_event *)data, FS_RING_SLOT_DATA / sizeof(fs_vnode_event));
        slot->out_len = (uint32_t)(count * sizeof(fs_vnode_event));
        break;
    }
    }

    if (!more) {
        writer_end(s, writer);
    }
    complete_slot(c, slot_idx, err);
}

// MARK: - Long operations

typedef struct {
    darwin_fs_server *server;
    fs_client_session *client;
    uint32_t slot;
    uint32_t session;
} fs_deferred;

static const fs_ofd *slot_ofd(const darwin_fs_server *s, uint64_t ofd_id) {
    return ofd_id != 0 && ofd_id < FS_OFD_SLOTS && s->ofds[ofd_id].in_use ? &s->ofds[ofd_id] : nullptr;
}

// Whether the operation waits for the disk, or copies the content of a file between the image and the host.
static bool takes_long(const darwin_fs_server *s, const fs_ring_slot_hdr *slot) {
    enum : uint32_t { SYNCHRONOUS = O_SYNC | O_DSYNC };

    apfs_ino_t ino = slot->arg0;
    const fs_ofd *ofd = nullptr;
    switch (slot->op) {
    case FS_OP_MATERIALIZE:
        return !darwin_fs_materialized(s->volume, ino, (slot->flags & 1u) != 0);
    case FS_OP_MAP_EXTENTS:
        return (slot->flags & FS_MAP_ALIGN) != 0;
    case FS_OP_FSYNC:
    case FS_OP_SYNC:
        return true;
    case FS_OP_OPEN_HOST:
        ofd = slot_ofd(s, slot->arg0);
        return ofd != nullptr && ofd->descriptor < 0;
    case FS_OP_MATERIALIZED_SYNC:
    case FS_OP_SEEK_DATA_HOLE:
        break;
    case FS_OP_CLONEFILE:
        // A directory can have any number of files.
        if (slot->arg2 != 0) {
            return true;
        }
        break;
    case FS_OP_SETATTR:
        if ((slot->arg2 & APFS_SETATTR_MTIME) == 0) {
            return false;
        }
        break;
    case FS_OP_PWRITE:
    case FS_OP_WRITE:
        ofd = slot_ofd(s, slot->op == FS_OP_WRITE ? slot->arg0 : slot->arg3);
        return ofd != nullptr && (ofd->status_flags & SYNCHRONOUS) != 0 && (slot->flags & FS_WRITE_MORE) == 0;
    case FS_OP_SEEK_HOST:
        ofd = slot_ofd(s, slot->arg0);
        if (ofd == nullptr || ((int)slot->arg3 != SEEK_DATA && (int)slot->arg3 != SEEK_HOLE)) {
            return false;
        }
        break;
    default:
        return false;
    }
    return darwin_fs_materialized(s->volume, ofd != nullptr ? ofd->ino : ino, true);
}

// Returns true when the operation has to wait until another client wrote everything to the file.
static bool wait_writable(darwin_fs_server *s, fs_client_session *c, uint32_t slot_idx) {
    const fs_ring_slot_hdr *slot = &c->ring->slots[slot_idx];
    apfs_ino_t ino = 0;
    switch (slot->op) {
    case FS_OP_PWRITE:
    case FS_OP_TRUNCATE:
    case FS_OP_PUNCH_HOLE:
        ino = slot->arg0;
        break;
    case FS_OP_OPEN:
        ino = (slot->flags & O_TRUNC) != 0 ? slot->arg0 : 0;
        break;
    case FS_OP_SETATTR:
        ino = (slot->arg2 & APFS_SETATTR_SIZE) != 0 ? slot->arg0 : 0;
        break;
    case FS_OP_WRITE:
    case FS_OP_READ_HOST:
    case FS_OP_SEEK_HOST: {
        const fs_ofd *ofd = slot_ofd(s, slot->arg0);
        ino = ofd != nullptr ? ofd->ino : 0;
        break;
    }
    default:
        break;
    }
    darwin_fs_writer *writer = &c->writers[slot_idx];
    if (writer->ino != ino) {
        writer_end(s, writer);
    }
    if (ino == 0 || !darwin_fs_writer_waits(s->volume, writer, ino)) {
        return false;
    }
    c->waiting |= 1u << slot_idx;
    return true;
}

static void dispatch_deferred(void *context) {
    fs_deferred operation = *(fs_deferred *)context;
    free(context);
    darwin_fs_server *s = operation.server;
    fs_client_session *c = operation.client;
    darwin_fs_volume_lock_suspended(s->volume);
    darwin_fs_volume_wait_resumed(s->volume);
    if (c->dead || c->session != operation.session || !wait_writable(s, c, operation.slot)) {
        dispatch_slot(s, c, operation.slot, operation.session);
    }
    if (--c->deferred == 0 && c->dead) {
        client_free(c);
    }
    darwin_fs_volume_unlock(s->volume);
}

static bool dispatch_later(darwin_fs_server *s, fs_client_session *c, uint32_t slot_idx) {
    fs_deferred *operation = malloc(sizeof(*operation));
    if (operation == nullptr) {
        return false;
    }
    *operation = (fs_deferred){.server = s, .client = c, .slot = slot_idx, .session = c->session};
    ++c->deferred;
    dispatch_group_async_f(s->group, s->queue, operation, dispatch_deferred);
    return true;
}

static void store_copies(void *context) {
    darwin_fs_server *s = context;
    darwin_fs_volume_lock_suspended(s->volume);
    darwin_fs_volume_wait_resumed(s->volume);
    darwin_fs_volume_store_copies(s->volume);
    s->storing = false;
    darwin_fs_volume_unlock(s->volume);
}

static void commit(void *context) {
    darwin_fs_server *s = context;
    darwin_fs_volume_lock_suspended(s->volume);
    darwin_fs_volume_wait_resumed(s->volume);
    darwin_fs_volume_commit(s->volume);
    s->committing = false;
    darwin_fs_volume_unlock(s->volume);
}

// MARK: - Client Management & Server Event Loop

static int register_client(darwin_fs_server *s, fs_client_session *c) {
    if (s->client_count == s->client_cap) {
        size_t cap = s->client_cap ? s->client_cap * 2 : 16;
        fs_client_session **grown = realloc(s->clients, cap * sizeof(*grown));
        if (grown == nullptr) {
            return -ENOMEM;
        }
        s->clients = grown;
        s->client_cap = cap;
    }
    s->clients[s->client_count++] = c;
    struct kevent ev;
    EV_SET(&ev, (uintptr_t)c->doorbell_fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, (void *)(uintptr_t)c->id);
    kevent(s->kq, &ev, 1, nullptr, 0, nullptr);
    return 0;
}

static fs_client_session *find_client_by_event(darwin_fs_server *s, uint32_t client_id, int doorbell_fd) {
    for (size_t i = 0; i < s->client_count; ++i) {
        if (s->clients[i]->id == client_id && s->clients[i]->doorbell_fd == doorbell_fd) {
            return s->clients[i];
        }
    }
    return nullptr;
}

static void remove_client(darwin_fs_server *s, fs_client_session *c) {
    for (size_t i = 0; i < s->client_count; ++i) {
        if (s->clients[i] == c) {
            s->clients[i] = s->clients[--s->client_count];
            break;
        }
    }
    client_destroy(s, c);
}

static void accept_runner_client(darwin_fs_server *s) {
    for (;;) {
        int sock = accept(s->listen_fd, nullptr, nullptr);
        if (sock < 0) {
            return;
        }
        int one = 1;
        setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        struct timeval io_tv = {.tv_sec = 5, .tv_usec = 0};
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &io_tv, sizeof(io_tv));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &io_tv, sizeof(io_tv));
        fcntl(sock, F_SETFD, FD_CLOEXEC);
        fcntl(sock, F_SETFL, 0);

        fs_hello_req req = {};
        if (read_all(sock, &req, sizeof(req)) != 0 || req.magic != FS_RING_MAGIC || req.version != FS_RING_VERSION) {
            close(sock);
            continue;
        }

        void *ring_map = nullptr;
        int ring_rw_fd = -1;
        int vsp[2] = {-1, -1};
        fs_client_session *c = calloc(1, sizeof(*c));
        int err = c == nullptr ? -ENOMEM : create_anon_shm(FS_RING_TOTAL_SIZE, &ring_map, nullptr, &ring_rw_fd);
        if (err == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, vsp) != 0) {
            err = -errno;
        }
        if (err != 0) {
            fs_hello_rsp rsp = {.error = -err};
            send_with_descriptors(sock, &rsp, sizeof(rsp), nullptr, 0);
            if (ring_map != nullptr) {
                munmap(ring_map, FS_RING_TOTAL_SIZE);
            }
            if (ring_rw_fd >= 0) {
                close(ring_rw_fd);
            }
            free(c);
            close(sock);
            continue;
        }
        fcntl(vsp[0], F_SETFD, FD_CLOEXEC);
        fcntl(vsp[1], F_SETFD, FD_CLOEXEC);
        setsockopt(vsp[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        setsockopt(vsp[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        fcntl(vsp[0], F_SETFL, O_NONBLOCK);

        if (!darwin_fs_volume_lock(s->volume)) {
            munmap(ring_map, FS_RING_TOTAL_SIZE);
            close(ring_rw_fd);
            close(vsp[0]);
            close(vsp[1]);
            free(c);
            close(sock);
            return;
        }
        fs_ring_header *ring = ring_map;
        ring->magic = FS_RING_MAGIC;
        ring->version = FS_RING_VERSION;
        ring->client_id = ++s->next_client_id;
        ring->slot_count = FS_RING_SLOTS;

        c->id = ring->client_id;
        c->ring = ring;
        c->ring_size = FS_RING_TOTAL_SIZE;
        c->doorbell_fd = sock;
        darwin_fs_watcher_init(&c->watcher, vsp[0]);
        darwin_fs_volume_unlock(s->volume);

        fs_hello_rsp rsp = {.shm_size = s->shm_size, .ring_size = FS_RING_TOTAL_SIZE};
        // A process that forked shares the rest with its parent.
        int send_fds[] = {ring_rw_fd, vsp[1], s->shm_ro_fd, s->image_ro_fd, s->offsets_fd};
        int send_err = send_with_descriptors(sock, &rsp, sizeof(rsp), send_fds, req.kind == FS_HELLO_FORK ? 2 : 5);
        close(ring_rw_fd);
        close(vsp[1]);
        struct timeval zero_tv = {};
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &zero_tv, sizeof(zero_tv));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &zero_tv, sizeof(zero_tv));
        fcntl(sock, F_SETFL, O_NONBLOCK);

        darwin_fs_volume_lock_suspended(s->volume);
        darwin_fs_volume_wait_resumed(s->volume);
        if (send_err != 0 || s->stopping) {
            client_destroy(s, c);
            bool stopping = s->stopping;
            darwin_fs_volume_unlock(s->volume);
            if (stopping) {
                return;
            }
            continue;
        }
        if (register_client(s, c) != 0) {
            client_destroy(s, c);
        } else {
            wake_server(s);
        }
        darwin_fs_volume_unlock(s->volume);
    }
}

static void *accept_loop(void *arg) {
    pthread_setname_np("darwin-volume-accept");
    darwin_fs_server *s = arg;
    struct kevent events[8];
    for (;;) {
        int count = kevent(s->accept_kq, nullptr, 0, events, 8, nullptr);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        bool wake = false;
        for (int i = 0; i < count; ++i) {
            if (events[i].filter == EVFILT_USER) {
                wake = true;
            } else if ((int)events[i].ident == s->listen_fd) {
                accept_runner_client(s);
            }
        }
        if (wake) {
            darwin_fs_volume_lock_suspended(s->volume);
            bool stop = s->stopping;
            darwin_fs_volume_unlock(s->volume);
            if (stop) {
                break;
            }
        }
    }
    return nullptr;
}

static bool poll_all_rings(darwin_fs_server *s) {
    bool did_work = false;
    for (size_t i = 0; i < s->client_count; ++i) {
        fs_client_session *c = s->clients[i];
        if (c->dead || c->ring == nullptr) {
            continue;
        }
        uint32_t mask = atomic_load_explicit(&c->ring->active_mask, memory_order_acquire);
        if (mask == 0) {
            continue;
        }
        while (mask != 0) {
            uint32_t idx = (uint32_t)__builtin_ctz(mask);
            mask &= ~(1u << idx);
            if (idx >= FS_RING_SLOTS) {
                continue;
            }
            atomic_fetch_and_explicit(&c->ring->active_mask, ~(1u << idx), memory_order_relaxed);
            if (atomic_load_explicit(&c->ring->slots[idx].state, memory_order_acquire) == FS_SLOT_SUBMITTED) {
                if (!wait_writable(s, c, idx) && (!takes_long(s, &c->ring->slots[idx]) || !dispatch_later(s, c, idx))) {
                    dispatch_slot(s, c, idx, c->session);
                }
                did_work = true;
            }
        }
    }
    return did_work;
}

static bool any_ring_pending_seq_cst(darwin_fs_server *s) {
    for (size_t i = 0; i < s->client_count; ++i) {
        fs_client_session *c = s->clients[i];
        if (!c->dead && c->ring != nullptr && atomic_load_explicit(&c->ring->active_mask, memory_order_seq_cst) != 0) {
            return true;
        }
    }
    return false;
}

static void drain_kq_events(darwin_fs_server *s, const struct kevent *events, int count) {
    for (int i = 0; i < count; ++i) {
        if (events[i].filter == EVFILT_USER) {
            continue;
        }
        if (events[i].filter == EVFILT_TIMER) {
            fs_locks_time_out(s->locks, events[i].ident);
            continue;
        }
        if ((int)events[i].ident == darwin_fs_volume_host_events(s->volume)) {
            darwin_fs_volume_take_host_events(s->volume);
            continue;
        }
        fs_client_session *c = find_client_by_event(s, (uint32_t)(uintptr_t)events[i].udata, (int)events[i].ident);
        if (c == nullptr) {
            continue;
        }
        uint8_t drain[128];
        bool eof = (events[i].flags & EV_EOF) != 0;
        for (;;) {
            ssize_t n = read(c->doorbell_fd, drain, sizeof(drain));
            if (n > 0) {
                continue;
            }
            if (n == 0) {
                eof = true;
            }
            break;
        }
        if (eof) {
            remove_client(s, c);
        }
    }
}

static void *serve_loop(void *arg) {
    pthread_setname_np("darwin-volume");
    darwin_fs_server *s = arg;
    darwin_fs_volume *v = s->volume;
    struct kevent events[64];
    uint64_t last_active = now_ns();
    uint64_t last_sweep = last_active;
    uint64_t last_kq_poll = last_active;
    uint32_t spin_iters = 0;
    uint32_t busy_iters = 0;

    darwin_fs_volume_lock_suspended(v);
    while (!s->stopping) {
        if (darwin_fs_volume_suspended(v) && !darwin_fs_volume_stopped(v)) {
            darwin_fs_volume_wait_resumed(v);
            continue;
        }
        if (!s->committing && darwin_fs_volume_commit_due(v)) {
            s->committing = true;
            dispatch_group_async_f(s->group, s->queue, s, commit);
        }
        if (!s->storing && darwin_fs_volume_copies_due(v)) {
            s->storing = true;
            dispatch_group_async_f(s->group, s->queue, s, store_copies);
        }
        if (poll_all_rings(s)) {
            spin_iters = 0;
            last_active = now_ns();
            if (++busy_iters >= 64u) {
                busy_iters = 0;
                if (last_active - last_kq_poll >= 2000000ULL) {
                    last_kq_poll = last_active;
                    struct timespec zero = {};
                    int n = kevent(s->kq, nullptr, 0, events, 64, &zero);
                    if (n > 0) {
                        drain_kq_events(s, events, n);
                    }
                }
            }
            darwin_fs_volume_yield(v);
            continue;
        }
        busy_iters = 0;
        if (darwin_fs_volume_yield(v)) {
            continue;
        }

        if (++spin_iters < 64u) {
            cpu_yield();
            continue;
        }
        spin_iters = 0;

        uint64_t now = now_ns();
        if (darwin_fs_volume_reap(v)) {
            continue;
        }
        if (now - last_sweep > 5ULL * NSEC_PER_SEC) {
            sweep_stale_leases(s, now);
            last_sweep = now;
        }

        if (now - last_active < (uint64_t)FS_SERVER_SPIN_US * 1000ULL) {
            cpu_yield();
            continue;
        }

        atomic_store_explicit(&s->shm->server_sleeping, 1, memory_order_seq_cst);
        if (any_ring_pending_seq_cst(s)) {
            atomic_store_explicit(&s->shm->server_sleeping, 0, memory_order_relaxed);
            continue;
        }

        const struct timespec timeout = {.tv_sec = FS_FLUSH_INTERVAL_SEC};
        bool idle = darwin_fs_volume_idle(v);
        darwin_fs_volume_unlock(v);
        int count = kevent(s->kq, nullptr, 0, events, 64, idle ? nullptr : &timeout);
        darwin_fs_volume_lock_suspended(v);

        atomic_store_explicit(&s->shm->server_sleeping, 0, memory_order_relaxed);
        last_kq_poll = now_ns();
        if (count > 0) {
            drain_kq_events(s, events, count);
            last_active = last_kq_poll;
        }
    }
    darwin_fs_volume_unlock(v);
    return nullptr;
}

// MARK: - Public Server API

static int bind_fs_sock(const char *run_path) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strlcpy(addr.sun_path, "fs.sock", sizeof(addr.sun_path));
    addr.sun_len = (uint8_t)SUN_LEN(&addr);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -errno;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    if (pthread_chdir_np(run_path) != 0) {
        int err = errno;
        close(fd);
        return -err;
    }
    int rc = bind(fd, (struct sockaddr *)&addr, addr.sun_len);
    int err = errno;
    if (rc == 0 && listen(fd, SOMAXCONN) != 0) {
        rc = -1;
        err = errno;
    }
    pthread_fchdir_np(-1);
    if (rc != 0) {
        close(fd);
        return -err;
    }
    return fd;
}

static void volume_failed(void *context, int error) {
    const darwin_fs_server *s = context;
    s->failed(s->context, error);
}

int darwin_fs_server_create(const darwin_fs_server_options *options, int fd, darwin_fs_server **out) {
    darwin_fs_server *s = calloc(1, sizeof(*s));
    if (s == nullptr) {
        close(fd);
        return -ENOMEM;
    }
    s->image_ro_fd = -1;
    s->listen_fd = -1;
    s->shm_ro_fd = -1;
    s->offsets_fd = -1;
    s->kq = -1;
    s->accept_kq = -1;
    s->worker_mode = options->workers;
    s->failed = options->failed;
    s->context = options->context;
    s->queue = dispatch_queue_create("darwin-volume", DISPATCH_QUEUE_CONCURRENT);
    s->group = dispatch_group_create();

    int err = 0;
    uint64_t file_count = UINT64_MAX;
    if (options->read_only && (err = darwin_fs_volume_count_files(fd, &file_count)) < 0) {
        goto fail;
    }
    fs_shm_header layout = fs_shm_layout(FS_CACHE_DEFAULT_SLOTS, file_count);
    s->shm_size = layout.total_size;
    void *map = nullptr;
    err = s->worker_mode ? create_mach_shm(s->shm_size, VM_PROT_READ, &map, &s->shm_ro_entry)
                         : create_anon_shm(s->shm_size, &map, &s->shm_ro_fd, nullptr);
    if (err < 0) {
        goto fail;
    }
    s->shm = map;
    *s->shm = layout;
    err = s->worker_mode ? create_mach_shm(FS_OFFSETS_SIZE, VM_PROT_READ | VM_PROT_WRITE, &map, &s->offsets_entry)
                         : create_anon_shm(FS_OFFSETS_SIZE, &map, nullptr, &s->offsets_fd);
    if (err < 0) {
        goto fail;
    }
    s->offsets = map;

    // Programs read the image on their own, but never write to it.
    char image_path[PATH_MAX];
    if (fcntl(fd, F_GETPATH, image_path) != 0 || (s->image_ro_fd = open(image_path, O_RDONLY | O_CLOEXEC)) < 0) {
        err = -errno;
        goto fail;
    }
    s->kq = kqueue();
    struct kevent wake;
    EV_SET(&wake, FS_WAKE_USER_IDENT, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    if (s->kq < 0 || kevent(s->kq, &wake, 1, nullptr, 0, nullptr) < 0) {
        err = -errno;
        goto fail;
    }
    fcntl(s->kq, F_SETFD, FD_CLOEXEC);
    err = darwin_fs_volume_open(fd,
                                &(darwin_fs_volume_options){
                                    .read_only = options->read_only,
                                    .run_path = options->run_path,
                                    .shm = s->shm,
                                    .events = {.wake = wake_server, .failed = volume_failed, .context = s},
                                },
                                &s->volume);
    if (err < 0) {
        goto fail;
    }
    s->locks = darwin_fs_volume_locks(s->volume);
    int host_events_fd = darwin_fs_volume_host_events(s->volume);
    if (host_events_fd >= 0) {
        struct kevent host_events;
        EV_SET(&host_events, (uintptr_t)host_events_fd, EVFILT_READ, EV_ADD, 0, 0, nullptr);
        if (kevent(s->kq, &host_events, 1, nullptr, 0, nullptr) < 0) {
            err = -errno;
            goto fail;
        }
    }
    if (!s->worker_mode) {
        s->listen_fd = bind_fs_sock(darwin_fs_volume_directory(s->volume));
        if (s->listen_fd < 0) {
            err = s->listen_fd;
            goto fail;
        }
        struct kevent changes[2];
        EV_SET(&changes[0], FS_ACCEPT_WAKE_IDENT, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
        EV_SET(&changes[1], (uintptr_t)s->listen_fd, EVFILT_READ, EV_ADD, 0, 0, nullptr);
        s->accept_kq = kqueue();
        if (s->accept_kq < 0 || kevent(s->accept_kq, changes, 2, nullptr, 0, nullptr) < 0) {
            err = -errno;
            goto fail;
        }
        fcntl(s->accept_kq, F_SETFD, FD_CLOEXEC);
    }
    err = -pthread_create(&s->thread, nullptr, serve_loop, s);
    s->thread_started = err == 0;
    if (err == 0 && !s->worker_mode) {
        err = -pthread_create(&s->accept_thread, nullptr, accept_loop, s);
        s->accept_thread_started = err == 0;
    }
    if (err == 0) {
        *out = s;
        return 0;
    }

fail:
    if (s->volume == nullptr) {
        close(fd);
    }
    darwin_fs_server_destroy(s);
    return err;
}

int darwin_fs_server_destroy(darwin_fs_server *s) {
    if (s->thread_started || s->accept_thread_started) {
        darwin_fs_volume_lock_suspended(s->volume);
        s->stopping = true;
        darwin_fs_volume_stop(s->volume);
        wake_accept_thread(s);
        darwin_fs_volume_unlock(s->volume);
        if (s->accept_thread_started) {
            pthread_join(s->accept_thread, nullptr);
        }
        if (s->thread_started) {
            pthread_join(s->thread, nullptr);
        }
        dispatch_group_wait(s->group, DISPATCH_TIME_FOREVER);
    }
    dispatch_release(s->group);
    dispatch_release(s->queue);

    while (s->client_count > 0) {
        client_destroy(s, s->clients[--s->client_count]);
    }
    free(s->clients);

    while (s->transfers != nullptr) {
        fs_transfer *t = s->transfers;
        s->transfers = t->next;
        transfer_free_entry(s, t, true);
    }
    while (s->scm_entries != nullptr) {
        fs_scm_entry *e = s->scm_entries;
        s->scm_entries = e->next;
        ofd_drop(s, e->ofd_id, 1);
        free(e);
    }
    int err = s->volume != nullptr ? darwin_fs_volume_close(s->volume) : 0;
    if (s->accept_kq >= 0) {
        close(s->accept_kq);
    }
    if (s->kq >= 0) {
        close(s->kq);
    }
    if (s->listen_fd >= 0) {
        close(s->listen_fd);
    }
    if (s->shm_ro_fd >= 0) {
        close(s->shm_ro_fd);
    }
    if (s->offsets_fd >= 0) {
        close(s->offsets_fd);
    }
    if (MACH_PORT_VALID(s->shm_ro_entry)) {
        mach_port_deallocate(mach_task_self(), s->shm_ro_entry);
    }
    if (MACH_PORT_VALID(s->offsets_entry)) {
        mach_port_deallocate(mach_task_self(), s->offsets_entry);
    }
    if (s->offsets != nullptr) {
        if (s->worker_mode) {
            mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)s->offsets, FS_OFFSETS_SIZE);
        } else {
            munmap((void *)s->offsets, FS_OFFSETS_SIZE);
        }
    }
    if (s->shm != nullptr) {
        if (s->worker_mode) {
            mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)s->shm, s->shm_size);
        } else {
            munmap(s->shm, s->shm_size);
        }
    }
    if (s->image_ro_fd >= 0) {
        close(s->image_ro_fd);
    }
    free(s);
    return err;
}

darwin_fs_volume *darwin_fs_server_volume(const darwin_fs_server *s) {
    return s->volume;
}

int darwin_fs_server_hand_over(darwin_fs_server *s, apfs_ino_t ino, int flags, int fd, fs_transfer_ref *transfer) {
    if (!darwin_fs_volume_lock(s->volume)) {
        return -EIO;
    }
    int err = 0;
    fs_transfer *t = calloc(1, sizeof(*t));
    fs_inherited_fd *files = fd < 0 ? nullptr : malloc(sizeof(*files));
    if (t == nullptr || (fd >= 0 && files == nullptr)) {
        err = -ENOMEM;
    }
    uint32_t ofd_id = err == 0 ? ofd_alloc(s, ino, (uint32_t)flags) : 0;
    if (err == 0 && ofd_id == 0) {
        err = -ENFILE;
    }
    if (err == 0) {
        *t = (fs_transfer){.next = s->transfers,
                           .token = ++s->next_token,
                           .header.next = *transfer,
                           .fds = files,
                           .created_ns = now_ns()};
        if (fd < 0) {
            t->header.cwd_ofd = ofd_id;
        } else {
            files[t->header.fd_count++] = (fs_inherited_fd){.fd = fd, .ofd_id = ofd_id};
        }
        s->transfers = t;
        *transfer = (fs_transfer_ref){.token = t->token, .device = darwin_fs_volume_device(s->volume)};
    } else {
        free(files);
        free(t);
    }
    darwin_fs_volume_unlock(s->volume);
    return err;
}

fs_transfer_ref darwin_fs_server_abort_transfer(darwin_fs_server *s, fs_transfer_ref transfer) {
    fs_transfer_ref next = {};
    darwin_fs_volume_lock_suspended(s->volume);
    fs_transfer *t = transfer_take(s, transfer.token);
    if (t != nullptr) {
        next = t->header.next;
        transfer_free_entry(s, t, true);
    }
    darwin_fs_volume_unlock(s->volume);
    return next;
}

int darwin_fs_server_attach_worker(darwin_fs_server *s, uint64_t worker_id, darwin_fs_attachment *out) {
    *out = (darwin_fs_attachment){.doorbell_fd = -1, .vnode_fd = -1, .image_ro_fd = -1};
    void *ring_map = nullptr;
    mach_port_t ring_entry = MACH_PORT_NULL;
    int err = create_mach_shm(FS_RING_TOTAL_SIZE, VM_PROT_READ | VM_PROT_WRITE, &ring_map, &ring_entry);
    if (err < 0) {
        return err;
    }
    int dsp[2] = {-1, -1};
    int vsp[2] = {-1, -1};
    int img_dup = -1;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, dsp) != 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, vsp) != 0 ||
        (img_dup = fcntl(s->image_ro_fd, F_DUPFD_CLOEXEC, 0)) < 0) {
        err = -errno;
        if (dsp[0] >= 0) {
            close(dsp[0]);
            close(dsp[1]);
        }
        if (vsp[0] >= 0) {
            close(vsp[0]);
            close(vsp[1]);
        }
        if (img_dup >= 0) {
            close(img_dup);
        }
        mach_port_deallocate(mach_task_self(), ring_entry);
        mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)ring_map, FS_RING_TOTAL_SIZE);
        return err;
    }
    int one = 1;
    for (int i = 0; i < 2; ++i) {
        fcntl(dsp[i], F_SETFD, FD_CLOEXEC);
        fcntl(vsp[i], F_SETFD, FD_CLOEXEC);
        setsockopt(dsp[i], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        setsockopt(vsp[i], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
    fcntl(dsp[0], F_SETFL, O_NONBLOCK);
    fcntl(vsp[0], F_SETFL, O_NONBLOCK);

    bool shared = mach_port_mod_refs(mach_task_self(), s->shm_ro_entry, MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS;
    if (shared && mach_port_mod_refs(mach_task_self(), s->offsets_entry, MACH_PORT_RIGHT_SEND, 1) != KERN_SUCCESS) {
        mach_port_deallocate(mach_task_self(), s->shm_ro_entry);
        shared = false;
    }
    if (!shared) {
        close(dsp[0]);
        close(dsp[1]);
        close(vsp[0]);
        close(vsp[1]);
        close(img_dup);
        mach_port_deallocate(mach_task_self(), ring_entry);
        mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)ring_map, FS_RING_TOTAL_SIZE);
        return -ENOMEM;
    }

    fs_client_session *c = calloc(1, sizeof(*c));
    if (c == nullptr) {
        close(dsp[0]);
        close(dsp[1]);
        close(vsp[0]);
        close(vsp[1]);
        close(img_dup);
        mach_port_deallocate(mach_task_self(), s->shm_ro_entry);
        mach_port_deallocate(mach_task_self(), s->offsets_entry);
        mach_port_deallocate(mach_task_self(), ring_entry);
        mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)ring_map, FS_RING_TOTAL_SIZE);
        return -ENOMEM;
    }

    darwin_fs_volume_lock_suspended(s->volume);
    fs_ring_header *ring = ring_map;
    ring->magic = FS_RING_MAGIC;
    ring->version = FS_RING_VERSION;
    ring->client_id = ++s->next_client_id;
    ring->slot_count = FS_RING_SLOTS;

    c->id = ring->client_id;
    c->worker_id = worker_id;
    c->is_worker = true;
    c->ring = ring;
    c->ring_size = FS_RING_TOTAL_SIZE;
    c->doorbell_fd = dsp[0];
    darwin_fs_watcher_init(&c->watcher, vsp[0]);
    int rerr = register_client(s, c);
    wake_server(s);
    darwin_fs_volume_unlock(s->volume);

    if (rerr < 0) {
        darwin_fs_volume_lock_suspended(s->volume);
        client_destroy(s, c);
        darwin_fs_volume_unlock(s->volume);
        close(dsp[1]);
        close(vsp[1]);
        close(img_dup);
        mach_port_deallocate(mach_task_self(), s->shm_ro_entry);
        mach_port_deallocate(mach_task_self(), s->offsets_entry);
        mach_port_deallocate(mach_task_self(), ring_entry);
        return rerr;
    }

    *out = (darwin_fs_attachment){
        .shm_ro_entry = s->shm_ro_entry,
        .shm_size = s->shm_size,
        .offsets_entry = s->offsets_entry,
        .ring_rw_entry = ring_entry,
        .ring_size = FS_RING_TOTAL_SIZE,
        .doorbell_fd = dsp[1],
        .vnode_fd = vsp[1],
        .image_ro_fd = img_dup,
    };
    return 0;
}

void darwin_fs_server_worker_ended(darwin_fs_server *s, uint64_t worker_id) {
    darwin_fs_volume_lock_suspended(s->volume);
    for (size_t i = 0; i < s->client_count; ++i) {
        if (s->clients[i]->is_worker && s->clients[i]->worker_id == worker_id) {
            remove_client(s, s->clients[i]);
            break;
        }
    }
    darwin_fs_volume_unlock(s->volume);
}

static bool inode_within(darwin_fs_server *s, apfs_ino_t ino, const char *directory) {
    char path[DARWIN_PATH_MAX];
    bool removed;
    return darwin_fs_get_path(s->volume, ino, path, sizeof(path), &removed) == 0 &&
           path_within(path, directory, strlen(directory));
}

pid_t darwin_fs_server_user_of(darwin_fs_server *s, const char *directory) {
    pid_t user = 0;
    if (!darwin_fs_volume_lock(s->volume)) {
        return 0;
    }
    for (int pass = 0; pass < 4 && poll_all_rings(s); ++pass) {}
    for (size_t i = 0; user == 0 && i < s->client_count; ++i) {
        const fs_client_session *client = s->clients[i];
        if (client->dead) {
            continue;
        }
        bool uses = false;
        for (size_t j = 0; !uses && j < client->ofd_cap; ++j) {
            const fs_owned_ofd *owned = &client->ofds[j];
            uses = owned->count != 0 && inode_within(s, s->ofds[owned->ofd_id].ino, directory);
        }
        for (size_t j = 0; !uses && j < client->lease_count; ++j) {
            uses = inode_within(s, client->leases[j].ino, directory);
        }
        user = uses ? client->pid : 0;
    }
    darwin_fs_volume_unlock(s->volume);
    return user;
}
