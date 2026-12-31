#include "shared/fs_client.h"

#include "shared/descriptors.h"
#include "shared/hold.h"
#include "shared/mach_vm_compat.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

extern int pthread_chdir_np(const char *path);
extern int pthread_fchdir_np(int fd);

struct fs_client {
    fs_client *next;
    dev_t device;
    char run_path[PATH_MAX];
    // Whether the server knows this program, and everything below is in place.
    _Atomic bool ready;
    bool disconnected;
    fs_link link;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    uint32_t used_slots;
    _Atomic uint32_t async_slots;
    _Atomic uint32_t async_inflight;
    bool doorbell_reading;
    // What came through the doorbell for a slot, -1 before that, or -2 if there was no room for it.
    int passed_fds[FS_RING_SLOTS];
};

static struct {
    // Held to add a client or to connect it.
    pthread_mutex_t lock;
    _Atomic(fs_client *) clients;
    const char *run_path;
    fs_client_connect_fn connect;
    pid_t pid;
} program = {.lock = PTHREAD_MUTEX_INITIALIZER};

bool fs_client_ready(const fs_client *client) {
    return atomic_load_explicit(&client->ready, memory_order_acquire);
}

static int client_start(fs_client *client, uint64_t token, fs_session_header *header, fs_inherited_fd **fds);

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

static int private_fd(int fd) {
    if (fd < 0) {
        return -1;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    return darwin_fd_private(fd);
}

static int configure_socket(int fd) {
    if (fd < 0) {
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    return private_fd(fd);
}

static int write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = (write)(fd, p, len);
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
        ssize_t n = (read)(fd, p, len);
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

static int connect_fs_sock(const char *run_path) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strlcpy(addr.sun_path, "fs.sock", sizeof(addr.sun_path));
    addr.sun_len = (uint8_t)SUN_LEN(&addr);
    int fd = configure_socket(socket(AF_UNIX, SOCK_STREAM, 0));
    if (fd < 0) {
        return -errno;
    }
    if (pthread_chdir_np(run_path) != 0) {
        int err = errno;
        (close)(fd);
        return -err;
    }
    int rc = connect(fd, (struct sockaddr *)&addr, addr.sun_len);
    int err = errno;
    pthread_fchdir_np(-1);
    if (rc != 0) {
        (close)(fd);
        return -err;
    }
    return fd;
}

static int recv_hello(int sock, fs_hello_rsp *rsp, int *fds, size_t expected_fds) {
    struct iovec iov = {rsp, sizeof(*rsp)};
    _Alignas(struct cmsghdr) char cbuf[CMSG_SPACE(8 * sizeof(int))];
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf)};
    ssize_t n;
    do {
        n = recvmsg(sock, &msg, 0);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) {
        return n == 0 ? -ECONNRESET : -errno;
    }
    size_t got_fds = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
            continue;
        }
        size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        const int *in = (const int *)CMSG_DATA(c);
        for (size_t i = 0; i < count; ++i) {
            if (got_fds < expected_fds) {
                fds[got_fds++] = in[i];
            } else {
                (close)(in[i]);
            }
        }
    }
    if ((size_t)n < sizeof(*rsp)) {
        int err = read_all(sock, (uint8_t *)rsp + n, sizeof(*rsp) - (size_t)n);
        if (err < 0) {
            for (size_t i = 0; i < got_fds; ++i) {
                (close)(fds[i]);
            }
            return err;
        }
    }
    if (rsp->error != 0) {
        for (size_t i = 0; i < got_fds; ++i) {
            (close)(fds[i]);
        }
        return -rsp->error;
    }
    if (got_fds != expected_fds) {
        for (size_t i = 0; i < got_fds; ++i) {
            (close)(fds[i]);
        }
        return -EPROTO;
    }
    return 0;
}

static void close_fd_if(int *fd) {
    if (*fd >= 0) {
        (close)(*fd);
        *fd = -1;
    }
}

// MARK: - SHM Lock-Free Readers

static inline const apfs_cache_shm_header *shm_block_cache(const fs_client *client) {
    return (const apfs_cache_shm_header *)((const uint8_t *)client->link.shm + client->link.shm->block_cache_offset);
}

static inline const fs_shm_inode *shm_inodes(const fs_client *client) {
    return (const fs_shm_inode *)((const uint8_t *)client->link.shm + client->link.shm->inode_offset);
}

static inline const fs_shm_dentry *shm_dentries(const fs_client *client) {
    return (const fs_shm_dentry *)((const uint8_t *)client->link.shm + client->link.shm->dentry_offset);
}

static inline const fs_shm_ofd *shm_ofds(const fs_client *client) {
    return (const fs_shm_ofd *)((const uint8_t *)client->link.shm + client->link.shm->ofd_offset);
}

static bool shm_read_inode(const fs_client *client, apfs_ino_t ino, fs_shm_inode *out, uint64_t *seq_out) {
    if (!fs_client_ready(client) || ino == 0) {
        return false;
    }
    const fs_shm_inode *table = shm_inodes(client);
    uint32_t base = fs_inode_bucket(client->link.shm, ino) * FS_INODE_WAYS;
    for (uint32_t w = 0; w < FS_INODE_WAYS; ++w) {
        const fs_shm_inode *slot = &table[base + w];
        for (int tries = 0; tries < 8; ++tries) {
            uint64_t s1 = atomic_load_explicit(&slot->seq, memory_order_acquire);
            if (s1 & 1u) {
                cpu_yield();
                continue;
            }
            if (slot->ino != ino) {
                break;
            }
            fs_shm_inode snap;
            memcpy(&snap, slot, sizeof(snap));
            atomic_thread_fence(memory_order_acquire);
            if (atomic_load_explicit(&slot->seq, memory_order_relaxed) == s1) {
                if (snap.ino != ino) {
                    break;
                }
                *out = snap;
                if (seq_out != nullptr) {
                    *seq_out = s1;
                }
                return true;
            }
        }
    }
    return false;
}

static bool shm_verify_inode_seq(const fs_client *client, apfs_ino_t ino, uint64_t expected_seq) {
    const fs_shm_inode *table = shm_inodes(client);
    uint32_t base = fs_inode_bucket(client->link.shm, ino) * FS_INODE_WAYS;
    atomic_thread_fence(memory_order_acquire);
    for (uint32_t w = 0; w < FS_INODE_WAYS; ++w) {
        const fs_shm_inode *slot = &table[base + w];
        if (slot->ino == ino && atomic_load_explicit(&slot->seq, memory_order_relaxed) == expected_seq) {
            return true;
        }
    }
    return false;
}

static bool shm_lookup_dentry(const fs_client *client, apfs_ino_t dir_ino, const char *name, size_t len,
                              apfs_ino_t *target_out, uint8_t *dtype_out) {
    if (!fs_client_ready(client) || dir_ino == 0 || len == 0 || len > FS_DENTRY_NAME_MAX) {
        return false;
    }
    bool ci = client->link.shm->case_insensitive != 0;
    uint32_t hash22 = apfs_name_hash(name, len, ci);
    const fs_shm_dentry *table = shm_dentries(client);
    uint32_t base = fs_dentry_bucket(client->link.shm, dir_ino, hash22) * FS_DENTRY_WAYS;
    for (uint32_t w = 0; w < FS_DENTRY_WAYS; ++w) {
        const fs_shm_dentry *slot = &table[base + w];
        for (int tries = 0; tries < 8; ++tries) {
            uint64_t s1 = atomic_load_explicit(&slot->seq, memory_order_acquire);
            if (s1 & 1u) {
                cpu_yield();
                continue;
            }
            if (!slot->valid || slot->dir_ino != dir_ino || slot->name_hash22 != hash22) {
                break;
            }
            fs_shm_dentry snap;
            memcpy(&snap, slot, sizeof(snap));
            atomic_thread_fence(memory_order_acquire);
            if (atomic_load_explicit(&slot->seq, memory_order_relaxed) == s1) {
                if (!snap.valid || snap.dir_ino != dir_ino || snap.name_hash22 != hash22) {
                    break;
                }
                if (apfs_name_cmp(snap.name, snap.name_len, name, len, ci) == 0) {
                    *target_out = snap.target_ino;
                    *dtype_out = snap.dtype;
                    return true;
                }
                break;
            }
        }
    }
    return false;
}

// MARK: - Ring RPC Transport

static int wait_slot(fs_client *client, uint32_t idx);

static void reap_async_slots_locked(fs_client *client) {
    uint32_t async = atomic_load_explicit(&client->async_slots, memory_order_relaxed);
    if (async == 0) {
        return;
    }
    uint32_t rem = async;
    while (async != 0) {
        uint32_t idx = (uint32_t)__builtin_ctz(async);
        async &= ~(1u << idx);
        if (atomic_load_explicit(&client->link.ring->slots[idx].state, memory_order_acquire) == FS_SLOT_DONE) {
            atomic_store_explicit(&client->link.ring->slots[idx].state, FS_SLOT_FREE, memory_order_release);
            rem &= ~(1u << idx);
            client->used_slots &= ~(1u << idx);
        }
    }
    if (rem != atomic_load_explicit(&client->async_slots, memory_order_relaxed)) {
        atomic_store_explicit(&client->async_slots, rem, memory_order_release);
    }
}

// The caller holds the slot until release_slot.
static int take_slot(fs_client *client, uint32_t *slot_out) {
    darwin_hold();
    darwin_mutex_lock(&client->lock);
    for (;;) {
        if (client->disconnected) {
            darwin_mutex_unlock(&client->lock);
            darwin_unhold();
            return -EIO;
        }
        reap_async_slots_locked(client);
        uint32_t free_mask = ((1u << FS_RING_SLOTS) - 1u) & ~client->used_slots;
        if (free_mask != 0) {
            uint32_t idx = (uint32_t)__builtin_ctz(free_mask);
            client->used_slots |= 1u << idx;
            darwin_mutex_unlock(&client->lock);
            *slot_out = idx;
            return 0;
        }
        uint32_t async = atomic_load_explicit(&client->async_slots, memory_order_relaxed);
        if (async != 0) {
            uint32_t idx = (uint32_t)__builtin_ctz(async);
            atomic_store_explicit(&client->async_slots, async & ~(1u << idx), memory_order_release);
            atomic_fetch_add_explicit(&client->async_inflight, 1, memory_order_release);
            darwin_mutex_unlock(&client->lock);
            wait_slot(client, idx);
            atomic_store_explicit(&client->link.ring->slots[idx].state, FS_SLOT_FREE, memory_order_release);
            darwin_mutex_lock(&client->lock);
            if (atomic_fetch_sub_explicit(&client->async_inflight, 1, memory_order_acq_rel) == 1) {
                pthread_cond_broadcast(&client->cond);
            }
            darwin_mutex_unlock(&client->lock);
            *slot_out = idx;
            return 0;
        }
        pthread_cond_wait(&client->cond, &client->lock);
    }
}

static int acquire_slot(fs_client *client, uint32_t *slot_out) {
    int err = fs_client_ready(client) ? 0 : client_start(client, 0, nullptr, nullptr);
    return err != 0 ? err : take_slot(client, slot_out);
}

static void release_slot(fs_client *client, uint32_t idx) {
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    atomic_store_explicit(&slot->state, FS_SLOT_FREE, memory_order_release);
    darwin_mutex_lock(&client->lock);
    client->used_slots &= ~(1u << idx);
    pthread_cond_broadcast(&client->cond);
    darwin_mutex_unlock(&client->lock);
    darwin_unhold();
}

static void kick_slot(fs_client *client, uint32_t idx) {
    fs_ring_header *ring = client->link.ring;
    fs_ring_slot_hdr *slot = &ring->slots[idx];

    atomic_store_explicit(&slot->client_sleeping, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->state, FS_SLOT_SUBMITTED, memory_order_release);
    atomic_fetch_or_explicit(&ring->active_mask, 1u << idx, memory_order_seq_cst);

    if (atomic_load_explicit(&client->link.shm->server_sleeping, memory_order_seq_cst) != 0) {
        uint8_t byte = 1;
        send(client->link.doorbell_fd, &byte, 1, MSG_DONTWAIT);
    }
}

// Waits until something comes through the doorbell. The caller has the lock, which is free meanwhile.
static void wait_doorbell_locked(fs_client *client) {
    if (client->doorbell_reading) {
        pthread_cond_wait(&client->cond, &client->lock);
        return;
    }
    client->doorbell_reading = true;
    darwin_mutex_unlock(&client->lock);
    uint8_t bytes[64];
    struct iovec vector = {bytes, sizeof(bytes)};
    _Alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int))];
    struct msghdr message = {
        .msg_iov = &vector, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    ssize_t n = recvmsg(client->link.doorbell_fd, &message, 0);
    int error = errno;
    const struct cmsghdr *rights = n > 0 ? CMSG_FIRSTHDR(&message) : nullptr;
    int fd = -1;
    if (rights != nullptr) {
        memcpy(&fd, CMSG_DATA(rights), sizeof(fd));
        fd = private_fd(fd);
    }
    darwin_mutex_lock(&client->lock);
    // A descriptor comes with the first byte of what is read together.
    if (rights != nullptr) {
        client->passed_fds[bytes[0]] = fd < 0 ? -2 : fd;
    }
    client->doorbell_reading = false;
    if (n == 0 || (n < 0 && error != EINTR && error != EAGAIN)) {
        client->disconnected = true;
    }
    pthread_cond_broadcast(&client->cond);
}

static int wait_slot(fs_client *client, uint32_t idx) {
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];

    for (int i = 0; i < 128; ++i) {
        if (atomic_load_explicit(&slot->state, memory_order_acquire) == FS_SLOT_DONE) {
            return -slot->error;
        }
        cpu_yield();
    }

    uint64_t deadline = now_ns() + (uint64_t)FS_CLIENT_SPIN_US * 1000ULL;
    for (;;) {
        for (int i = 0; i < 64; ++i) {
            if (atomic_load_explicit(&slot->state, memory_order_acquire) == FS_SLOT_DONE) {
                return -slot->error;
            }
            cpu_yield();
        }
        if (now_ns() >= deadline) {
            break;
        }
    }

    for (;;) {
        darwin_mutex_lock(&client->lock);
        atomic_store_explicit(&slot->client_sleeping, 1, memory_order_seq_cst);
        if (atomic_load_explicit(&slot->state, memory_order_seq_cst) == FS_SLOT_DONE) {
            atomic_store_explicit(&slot->client_sleeping, 0, memory_order_relaxed);
            darwin_mutex_unlock(&client->lock);
            return -slot->error;
        }
        if (client->disconnected) {
            atomic_store_explicit(&slot->client_sleeping, 0, memory_order_relaxed);
            darwin_mutex_unlock(&client->lock);
            return -EIO;
        }
        wait_doorbell_locked(client);
        darwin_mutex_unlock(&client->lock);
    }
}

static int submit_slot(fs_client *client, uint32_t idx) {
    kick_slot(client, idx);
    return wait_slot(client, idx);
}

void fs_client_drain_async(fs_client *client) {
    if (!fs_client_ready(client) || (atomic_load_explicit(&client->async_slots, memory_order_acquire) == 0 &&
                                     atomic_load_explicit(&client->async_inflight, memory_order_acquire) == 0)) {
        return;
    }
    darwin_hold();
    for (;;) {
        darwin_mutex_lock(&client->lock);
        if (client->disconnected) {
            atomic_store_explicit(&client->async_slots, 0, memory_order_release);
            while (atomic_load_explicit(&client->async_inflight, memory_order_acquire) != 0) {
                pthread_cond_wait(&client->cond, &client->lock);
            }
            darwin_mutex_unlock(&client->lock);
            break;
        }
        reap_async_slots_locked(client);
        uint32_t async = atomic_load_explicit(&client->async_slots, memory_order_relaxed);
        if (async == 0) {
            if (atomic_load_explicit(&client->async_inflight, memory_order_acquire) != 0) {
                pthread_cond_wait(&client->cond, &client->lock);
                darwin_mutex_unlock(&client->lock);
                continue;
            }
            pthread_cond_broadcast(&client->cond);
            darwin_mutex_unlock(&client->lock);
            break;
        }
        uint32_t idx = (uint32_t)__builtin_ctz(async);
        atomic_store_explicit(&client->async_slots, async & ~(1u << idx), memory_order_release);
        atomic_fetch_add_explicit(&client->async_inflight, 1, memory_order_release);
        darwin_mutex_unlock(&client->lock);
        wait_slot(client, idx);
        atomic_store_explicit(&client->link.ring->slots[idx].state, FS_SLOT_FREE, memory_order_release);
        darwin_mutex_lock(&client->lock);
        client->used_slots &= ~(1u << idx);
        atomic_fetch_sub_explicit(&client->async_inflight, 1, memory_order_acq_rel);
        pthread_cond_broadcast(&client->cond);
        darwin_mutex_unlock(&client->lock);
    }
    darwin_unhold();
}

// MARK: - Lifecycle

static int connect_socket(const fs_client *client, fs_link *link) {
    int sock = connect_fs_sock(client->run_path);
    if (sock < 0) {
        return sock;
    }
    bool mapped = link->shm != nullptr;
    fs_hello_req req = {
        .magic = FS_RING_MAGIC,
        .version = FS_RING_VERSION,
        .kind = mapped ? FS_HELLO_FORK : FS_HELLO_NEW,
    };
    int err = write_all(sock, &req, sizeof(req));
    fs_hello_rsp rsp = {};
    int fds[4] = {-1, -1, -1, -1};
    if (err == 0) {
        err = recv_hello(sock, &rsp, fds, mapped ? 2 : 4);
    }
    if (err != 0) {
        (close)(sock);
        return err;
    }
    link->doorbell_fd = sock;
    link->vnode_fd = fds[1];
    link->ring_size = rsp.ring_size;
    void *ring = mmap(nullptr, rsp.ring_size, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], 0);
    err = ring == MAP_FAILED ? -errno : 0;
    link->ring = err == 0 ? ring : nullptr;
    (close)(fds[0]);
    if (!mapped) {
        link->image_fd = fds[3];
        link->shm_size = rsp.shm_size;
        void *shm = mmap(nullptr, rsp.shm_size, PROT_READ, MAP_SHARED, fds[2], 0);
        if (shm == MAP_FAILED) {
            err = err ?: -errno;
        } else {
            link->shm = shm;
        }
        (close)(fds[2]);
    }
    return err;
}

static void disconnect(fs_client *client) {
    atomic_store_explicit(&client->ready, false, memory_order_relaxed);
    if (client->link.ring != nullptr) {
        munmap(client->link.ring, client->link.ring_size);
        client->link.ring = nullptr;
    }
    close_fd_if(&client->link.doorbell_fd);
    close_fd_if(&client->link.vnode_fd);
}

// Leaves the link of a client that was connected before a fork incomplete, except for what both processes can share.
static int connect_client(fs_client *client) {
    fs_link *link = &client->link;
    bool shared = link->shm != nullptr;
    int err = program.connect != nullptr ? program.connect(client->device, link) : connect_socket(client, link);
    if (err == 0) {
        link->doorbell_fd = configure_socket(link->doorbell_fd);
        link->vnode_fd = configure_socket(link->vnode_fd);
        if (!shared) {
            link->image_fd = private_fd(link->image_fd);
        }
        if (link->doorbell_fd < 0 || link->vnode_fd < 0 || link->image_fd < 0) {
            err = -EMFILE;
        } else if (link->shm->magic != FS_SHM_MAGIC || link->ring->magic != FS_RING_MAGIC) {
            err = -EPROTO;
        }
    }
    if (err != 0) {
        disconnect(client);
        return err;
    }
    fcntl(link->vnode_fd, F_SETFL, O_NONBLOCK);
    return 0;
}

static int client_start(fs_client *client, uint64_t token, fs_session_header *header, fs_inherited_fd **fds) {
    darwin_mutex_lock(&program.lock);
    if (token == 0 && fs_client_ready(client)) {
        darwin_mutex_unlock(&program.lock);
        return 0;
    }
    int err = client->link.ring == nullptr ? connect_client(client) : 0;
    uint32_t idx;
    if (err == 0 && (err = take_slot(client, &idx)) == 0) {
        fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
        *slot = (fs_ring_slot_hdr){.op = FS_OP_SESSION_BEGIN, .arg0 = (uint64_t)program.pid, .arg1 = token};
        err = submit_slot(client, idx);
        if (err == 0 && header != nullptr) {
            const uint8_t *data = fs_ring_slot_data(client->link.ring, idx);
            memcpy(header, data, sizeof(*header));
            size_t size = header->fd_count * sizeof(fs_inherited_fd);
            *fds = malloc(size);
            if (*fds == nullptr) {
                err = -ENOMEM;
            } else {
                memcpy(*fds, data + sizeof(*header), size);
            }
        }
        release_slot(client, idx);
    }
    atomic_store_explicit(&client->ready, err == 0, memory_order_release);
    darwin_mutex_unlock(&program.lock);
    return err;
}

void fs_clients_init(const char *run_path, fs_client_connect_fn connect) {
    program.run_path = run_path;
    program.connect = connect;
}

fs_client *fs_client_next(const fs_client *client) {
    return client == nullptr ? atomic_load_explicit(&program.clients, memory_order_acquire) : client->next;
}

static fs_client *find_client(dev_t device) {
    fs_client *client = nullptr;
    while ((client = fs_client_next(client)) != nullptr && client->device != device) {}
    return client;
}

fs_client *fs_client_of(dev_t device) {
    fs_client *client = find_client(device);
    if (client != nullptr) {
        return client;
    }
    darwin_mutex_lock(&program.lock);
    client = find_client(device);
    if (client == nullptr && (client = calloc(1, sizeof(*client))) != nullptr) {
        client->device = device;
        client->link = (fs_link){.doorbell_fd = -1, .vnode_fd = -1, .image_fd = -1};
        for (uint32_t i = 0; i < FS_RING_SLOTS; ++i) {
            client->passed_fds[i] = -1;
        }
        pthread_mutex_init(&client->lock, nullptr);
        pthread_cond_init(&client->cond, nullptr);
        fs_volume_directory(program.run_path, device, client->run_path);
        client->next = atomic_load_explicit(&program.clients, memory_order_relaxed);
        atomic_store_explicit(&program.clients, client, memory_order_release);
    }
    darwin_mutex_unlock(&program.lock);
    return client;
}

int fs_clients_begin(pid_t pid, fs_transfer_ref transfer, fs_client_inherit_block inherit) {
    program.pid = pid;
    while (transfer.token != 0) {
        fs_client *client = fs_client_of(transfer.device);
        fs_session_header header = {};
        fs_inherited_fd *fds = nullptr;
        int err = client == nullptr ? -ENOMEM : client_start(client, transfer.token, &header, &fds);
        if (err != 0) {
            fs_transfer_abort(transfer);
            return err;
        }
        inherit(client, &header, fds);
        free(fds);
        transfer = header.next;
    }
    return 0;
}

static void drain_vnode_fd(const fs_client *client) {
    uint8_t bytes[64];
    while ((read)(client->link.vnode_fd, bytes, sizeof(bytes)) > 0) {}
}

void fs_clients_end(void) {
    fs_client *client = nullptr;
    while ((client = fs_client_next(client)) != nullptr) {
        if (!fs_client_ready(client)) {
            continue;
        }
        fs_client_drain_async(client);
        uint32_t idx;
        if (acquire_slot(client, &idx) == 0) {
            client->link.ring->slots[idx] = (fs_ring_slot_hdr){.op = FS_OP_SESSION_END};
            submit_slot(client, idx);
            release_slot(client, idx);
        }
        drain_vnode_fd(client);
        atomic_store_explicit(&client->ready, false, memory_order_release);
    }
}

dev_t fs_client_device(const fs_client *client) {
    return client->device;
}

bool fs_client_case_insensitive(fs_client *client) {
    return fs_client_ready(client) && client->link.shm->case_insensitive != 0;
}

uint64_t fs_client_path_gen(fs_client *client) {
    if (!fs_client_ready(client)) {
        return 0;
    }
    return atomic_load_explicit(&client->link.shm->path_gen, memory_order_acquire);
}

uint64_t fs_client_dir_path_gen(fs_client *client) {
    if (!fs_client_ready(client)) {
        return 0;
    }
    return atomic_load_explicit(&client->link.shm->dir_path_gen, memory_order_acquire);
}

int fs_client_image_ro_fd(fs_client *client) {
    return client->link.image_fd;
}

int fs_client_vnode_fd(const fs_client *client) {
    return client->link.vnode_fd;
}

fs_client *fs_client_of_vnode_fd(int fd) {
    fs_client *client = nullptr;
    while ((client = fs_client_next(client)) != nullptr && client->link.vnode_fd != fd) {}
    return client;
}

int fs_client_vnode_events(fs_client *client, void (^event)(const fs_vnode_event *event)) {
    enum : size_t { CAPACITY = FS_RING_SLOT_DATA / sizeof(fs_vnode_event) };

    drain_vnode_fd(client);
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    size_t count;
    do {
        *slot = (fs_ring_slot_hdr){.op = FS_OP_VNODE_EVENTS};
        err = submit_slot(client, idx);
        count = err == 0 ? slot->out_len / sizeof(fs_vnode_event) : 0;
        const fs_vnode_event *events = (const fs_vnode_event *)fs_ring_slot_data(client->link.ring, idx);
        for (size_t i = 0; i < count; ++i) {
            event(&events[i]);
        }
    } while (count == CAPACITY);
    release_slot(client, idx);
    return err;
}

int fs_client_endpoint_path(const fs_client *client, apfs_ino_t ino, char out[PATH_MAX]) {
    return fs_endpoint_path(client->run_path, client->device, ino, out);
}

bool fs_client_ofd_info(fs_client *client, uint32_t ofd_id, apfs_ino_t *ino_out, uint32_t *status_flags_out,
                        bool *shared_out) {
    if (!fs_client_ready(client) || ofd_id == 0 || ofd_id >= FS_OFD_SLOTS) {
        return false;
    }
    const fs_shm_ofd *slot = &shm_ofds(client)[ofd_id];
    for (int tries = 0; tries < 8; ++tries) {
        uint64_t s1 = atomic_load_explicit(&slot->seq, memory_order_acquire);
        if (s1 & 1u) {
            cpu_yield();
            continue;
        }
        uint32_t in_use = slot->in_use;
        apfs_ino_t ino = slot->ino;
        uint32_t flags = slot->status_flags;
        uint32_t shared = slot->shared;
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&slot->seq, memory_order_relaxed) == s1) {
            if (!in_use) {
                return false;
            }
            if (ino_out != nullptr) {
                *ino_out = ino;
            }
            if (status_flags_out != nullptr) {
                *status_flags_out = flags;
            }
            if (shared_out != nullptr) {
                *shared_out = shared != 0;
            }
            return true;
        }
    }
    return false;
}

bool fs_client_get_dir_cookie(fs_client *client, uint32_t ofd_id, uint64_t *cookie_out) {
    if (!fs_client_ready(client) || ofd_id == 0 || ofd_id >= FS_OFD_SLOTS) {
        return false;
    }
    const fs_shm_ofd *slot = &shm_ofds(client)[ofd_id];
    for (int tries = 0; tries < 8; ++tries) {
        uint64_t s1 = atomic_load_explicit(&slot->seq, memory_order_acquire);
        if (s1 & 1u) {
            cpu_yield();
            continue;
        }
        uint32_t in_use = slot->in_use;
        uint64_t cookie = slot->dir_cookie;
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&slot->seq, memory_order_relaxed) == s1) {
            if (!in_use) {
                return false;
            }
            if (cookie_out != nullptr) {
                *cookie_out = cookie;
            }
            return true;
        }
    }
    return false;
}

int fs_client_set_dir_cookie(fs_client *client, uint32_t ofd_id, uint64_t cookie) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    client->link.ring->slots[idx] = (fs_ring_slot_hdr){.op = FS_OP_SET_DIR_COOKIE, .arg0 = ofd_id, .arg1 = cookie};
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

bool fs_client_materialized(fs_client *client, apfs_ino_t ino) {
    fs_shm_inode snap;
    return shm_read_inode(client, ino, &snap, nullptr) && (snap.flags & FS_INO_MATERIALIZED) != 0;
}

bool fs_client_read_only(fs_client *client) {
    return fs_client_ready(client) && client->link.shm->read_only != 0;
}

bool fs_client_single_extent(fs_client *client, apfs_ino_t ino, uint64_t size, int *image_fd_out, off_t *offset_out) {
    if (size <= APFS_BLOCK_SIZE || !fs_client_read_only(client) || client->link.image_fd < 0) {
        return false;
    }
    fs_shm_inode snap;
    bool found = shm_read_inode(client, ino, &snap, nullptr);
    if (!found || (snap.flags & FS_INO_EXTENTS_COMPLETE) == 0) {
        uint8_t byte;
        if (fs_client_pread(client, ino, 0, &byte, 1, 0) < 0) {
            return false;
        }
        found = shm_read_inode(client, ino, &snap, nullptr);
    }
    if (!found || (snap.flags & FS_INO_MATERIALIZED) != 0 || (snap.flags & FS_INO_EXTENTS_COMPLETE) == 0 ||
        snap.extent_count != 1) {
        return false;
    }
    const apfs_extent *ext = &snap.extents[0];
    uint64_t physical = ext->phys_block * APFS_BLOCK_SIZE;
    const apfs_cache_shm_header *cache = shm_block_cache(client);
    uint64_t committed = atomic_load_explicit(&cache->committed_xid, memory_order_acquire);
    if (ext->logical_offset != 0 || ext->length < size || ext->xid > committed || (physical % DARWIN_PAGE_SIZE) != 0) {
        return false;
    }
    *image_fd_out = client->link.image_fd;
    *offset_out = (off_t)physical;
    return true;
}

// MARK: - Transfer & Fork

int fs_client_transfer_prepare(fs_client *client, fs_transfer_kind kind, uint32_t cwd_ofd,
                               const fs_transfer_item *items, uint32_t count, fs_transfer_ref *transfer) {
    fs_client_drain_async(client);
    if (count > (FS_RING_SLOT_DATA - sizeof(fs_session_header)) / sizeof(fs_transfer_item)) {
        return -EMFILE;
    }
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){
        .op = FS_OP_TRANSFER_PREPARE,
        .flags = kind,
        .in_len = (uint32_t)(sizeof(fs_session_header) + count * sizeof(*items)),
    };
    uint8_t *data = fs_ring_slot_data(client->link.ring, idx);
    memcpy(data, &(fs_session_header){.next = *transfer, .cwd_ofd = cwd_ofd, .fd_count = count},
           sizeof(fs_session_header));
    memcpy(data + sizeof(fs_session_header), items, count * sizeof(*items));
    err = submit_slot(client, idx);
    if (err == 0) {
        *transfer = (fs_transfer_ref){.device = client->device, .token = slot->res0};
    }
    release_slot(client, idx);
    return err;
}

void fs_transfer_abort(fs_transfer_ref transfer) {
    while (transfer.token != 0) {
        fs_client *client = fs_client_of(transfer.device);
        uint32_t idx;
        if (client == nullptr || acquire_slot(client, &idx) != 0) {
            return;
        }
        fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
        *slot = (fs_ring_slot_hdr){.op = FS_OP_TRANSFER_ABORT, .arg0 = transfer.token};
        transfer = (fs_transfer_ref){};
        if (submit_slot(client, idx) == 0) {
            transfer = (fs_transfer_ref){.device = (dev_t)slot->res1, .token = slot->res0};
        }
        release_slot(client, idx);
    }
}

void fs_clients_fork_prepare(void) {
    darwin_mutex_lock(&program.lock);
    fs_client *client = nullptr;
    while ((client = fs_client_next(client)) != nullptr) {
        darwin_mutex_lock(&client->lock);
        while (client->link.ring != nullptr) {
            reap_async_slots_locked(client);
            if (client->used_slots == 0 && !client->doorbell_reading) {
                break;
            }
            pthread_cond_wait(&client->cond, &client->lock);
        }
    }
}

void fs_clients_fork_parent(void) {
    fs_client *client = nullptr;
    while ((client = fs_client_next(client)) != nullptr) {
        darwin_mutex_unlock(&client->lock);
    }
    darwin_mutex_unlock(&program.lock);
}

void fs_clients_fork_child(void) {
    pthread_mutex_init(&program.lock, nullptr);
    fs_client *client = nullptr;
    while ((client = fs_client_next(client)) != nullptr) {
        pthread_mutex_init(&client->lock, nullptr);
        pthread_cond_init(&client->cond, nullptr);
        client->disconnected = false;
        disconnect(client);
    }
}

// MARK: - VFS Operations

int fs_client_lookup(fs_client *client, apfs_ino_t dir_ino, const char *name, size_t len, apfs_ino_t *out_ino,
                     uint8_t *out_dtype, apfs_stat *out_stat) {
    apfs_ino_t target = 0;
    uint8_t dtype = 0;
    if (shm_lookup_dentry(client, dir_ino, name, len, &target, &dtype)) {
        if (target == 0) {
            return -ENOENT;
        }
        if (out_stat != nullptr) {
            fs_shm_inode snap;
            if (!shm_read_inode(client, target, &snap, nullptr) || (snap.flags & FS_INO_MATERIALIZED) != 0) {
                goto rpc;
            }
            *out_stat = snap.st;
        }
        if (out_ino != nullptr) {
            *out_ino = target;
        }
        if (out_dtype != nullptr) {
            *out_dtype = dtype;
        }
        return 0;
    }
rpc:
    if (len > APFS_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){
        .op = FS_OP_LOOKUP,
        .flags = out_stat != nullptr ? 1u : 0u,
        .arg0 = dir_ino,
        .in_len = (uint32_t)len,
    };
    memcpy(fs_ring_slot_data(client->link.ring, idx), name, len);
    err = submit_slot(client, idx);
    if (err == 0) {
        if (out_ino != nullptr) {
            *out_ino = slot->res0;
        }
        if (out_dtype != nullptr) {
            *out_dtype = (uint8_t)slot->res1;
        }
        if (out_stat != nullptr) {
            *out_stat = slot->stat_buf;
        }
    }
    release_slot(client, idx);
    return err;
}

int fs_client_getattr(fs_client *client, apfs_ino_t ino, apfs_stat *out) {
    fs_shm_inode snap;
    if (shm_read_inode(client, ino, &snap, nullptr) && (snap.flags & FS_INO_MATERIALIZED) == 0) {
        *out = snap.st;
        return 0;
    }
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){.op = FS_OP_GETATTR, .arg0 = ino};
    err = submit_slot(client, idx);
    if (err == 0) {
        *out = slot->stat_buf;
    }
    release_slot(client, idx);
    return err;
}

int fs_client_setattr(fs_client *client, apfs_ino_t ino, uint32_t mask, const apfs_stat *attr, apfs_stat *out) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){
        .op = FS_OP_SETATTR,
        .arg0 = ino,
        .arg2 = mask,
        .stat_buf = *attr,
    };
    err = submit_slot(client, idx);
    if (err == 0 && out != nullptr) {
        *out = slot->stat_buf;
    }
    release_slot(client, idx);
    return err;
}

int fs_client_get_path(fs_client *client, apfs_ino_t ino, char *buf, size_t size, bool *removed) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){.op = FS_OP_GET_PATH, .arg0 = ino, .arg2 = size};
    err = submit_slot(client, idx);
    if (err == 0) {
        if (slot->out_len >= size) {
            err = -ERANGE;
        } else {
            memcpy(buf, fs_ring_slot_data(client->link.ring, idx), slot->out_len);
            buf[slot->out_len] = '\0';
            *removed = slot->res0 != 0;
        }
    }
    release_slot(client, idx);
    return err;
}

int fs_client_open(fs_client *client, apfs_ino_t ino, uint32_t open_flags, uint32_t *out_ofd_id, apfs_stat *out_stat) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){.op = FS_OP_OPEN, .flags = open_flags, .arg0 = ino};
    err = submit_slot(client, idx);
    if (err == 0) {
        *out_ofd_id = (uint32_t)slot->res0;
        if (out_stat != nullptr) {
            *out_stat = slot->stat_buf;
        }
    }
    release_slot(client, idx);
    return err;
}

int fs_client_create(fs_client *client, apfs_ino_t dir_ino, const char *name, size_t len, uint16_t mode,
                     uint32_t open_flags, uint32_t uid, uint32_t gid, uint32_t *out_ofd_id, apfs_stat *out_stat) {
    if (len > APFS_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){
        .op = FS_OP_CREATE,
        .flags = open_flags,
        .uid = uid,
        .gid = gid,
        .mode = mode,
        .arg0 = dir_ino,
        .in_len = (uint32_t)len,
    };
    memcpy(fs_ring_slot_data(client->link.ring, idx), name, len);
    err = submit_slot(client, idx);
    if (err == 0) {
        *out_ofd_id = (uint32_t)slot->res0;
        if (out_stat != nullptr) {
            *out_stat = slot->stat_buf;
        }
    }
    release_slot(client, idx);
    return err;
}

int fs_client_close(fs_client *client, uint32_t ofd_id) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    client->link.ring->slots[idx] = (fs_ring_slot_hdr){.op = FS_OP_CLOSE, .arg0 = ofd_id};
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

void fs_client_close_async(fs_client *client, uint32_t ofd_id) {
    darwin_mutex_lock(&client->lock);
    if (!fs_client_ready(client) || client->disconnected) {
        darwin_mutex_unlock(&client->lock);
        return;
    }
    reap_async_slots_locked(client);
    uint32_t free_mask = ((1u << FS_RING_SLOTS) - 1u) & ~client->used_slots;
    if (free_mask != 0 && __builtin_popcount(free_mask) >= 2) {
        uint32_t idx = (uint32_t)__builtin_ctz(free_mask);
        client->used_slots |= 1u << idx;
        uint32_t async = atomic_load_explicit(&client->async_slots, memory_order_relaxed) | (1u << idx);
        atomic_store_explicit(&client->async_slots, async, memory_order_release);
        client->link.ring->slots[idx] = (fs_ring_slot_hdr){.op = FS_OP_CLOSE, .arg0 = ofd_id};
        kick_slot(client, idx);
        darwin_mutex_unlock(&client->lock);
        return;
    }
    darwin_mutex_unlock(&client->lock);
    fs_client_close(client, ofd_id);
}

int fs_client_dup_ofd(fs_client *client, uint32_t ofd_id) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    client->link.ring->slots[idx] = (fs_ring_slot_hdr){.op = FS_OP_DUP_OFD, .arg0 = ofd_id};
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

int fs_client_promote_ofd(fs_client *client, uint32_t ofd_id, int64_t local_offset) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    client->link.ring->slots[idx] =
        (fs_ring_slot_hdr){.op = FS_OP_PROMOTE_OFD, .arg0 = ofd_id, .arg1 = (uint64_t)local_offset};
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

int fs_client_setfl(fs_client *client, uint32_t ofd_id, uint32_t status_flags) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    client->link.ring->slots[idx] = (fs_ring_slot_hdr){.op = FS_OP_SETFL, .flags = status_flags, .arg0 = ofd_id};
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

static ssize_t pread_fast(const fs_client *client, apfs_ino_t ino, void *buf, size_t count, uint64_t offset) {
    if (!fs_client_ready(client)) {
        return -1;
    }
    const apfs_cache_shm_header *cache = shm_block_cache(client);
    uint64_t x0 = atomic_load_explicit(&cache->committed_xid, memory_order_acquire);
    fs_shm_inode snap;
    uint64_t seq = 0;
    if (!shm_read_inode(client, ino, &snap, &seq)) {
        return -1;
    }
    if ((snap.flags & FS_INO_MATERIALIZED) != 0) {
        return -1;
    }
    if (offset >= snap.st.size) {
        return 0;
    }
    if ((snap.flags & FS_INO_EXTENTS_COMPLETE) == 0) {
        return -1;
    }
    size_t want = count;
    if (want > snap.st.size - offset) {
        want = (size_t)(snap.st.size - offset);
    }
    uint8_t *dst = buf;
    size_t done = 0;
    while (done < want) {
        uint64_t cur = offset + done;
        const apfs_extent *ext = nullptr;
        uint64_t next_ext_start = UINT64_MAX;
        for (uint32_t i = 0; i < snap.extent_count; ++i) {
            const apfs_extent *e = &snap.extents[i];
            if (cur >= e->logical_offset && cur < e->logical_offset + e->length) {
                ext = e;
                break;
            }
            if (e->logical_offset > cur && e->logical_offset < next_ext_start) {
                next_ext_start = e->logical_offset;
            }
        }
        if (ext == nullptr) {
            size_t hole = want - done;
            if (next_ext_start != UINT64_MAX && next_ext_start - cur < hole) {
                hole = (size_t)(next_ext_start - cur);
            }
            memset(dst + done, 0, hole);
            done += hole;
            continue;
        }
        uint64_t rel = cur - ext->logical_offset;
        uint64_t paddr = ext->phys_block + rel / APFS_BLOCK_SIZE;
        uint32_t boff = (uint32_t)(rel % APFS_BLOCK_SIZE);
        uint32_t blen = APFS_BLOCK_SIZE - boff;
        if (blen > want - done) {
            blen = (uint32_t)(want - done);
        }
        if (apfs_cache_shm_read(cache, paddr, boff, dst + done, blen)) {
            done += blen;
            continue;
        }
        if (ext->xid <= x0 && client->link.image_fd >= 0) {
            size_t ext_rem = (size_t)(ext->length - rel);
            size_t run = want - done < ext_rem ? want - done : ext_rem;
            ssize_t n = (pread)(client->link.image_fd, dst + done, run, (off_t)(paddr * APFS_BLOCK_SIZE + boff));
            if (n != (ssize_t)run) {
                return -1;
            }
            if (atomic_load_explicit(&cache->committed_xid, memory_order_acquire) > x0 + 1) {
                return -1;
            }
            done += run;
            continue;
        }
        return -1;
    }
    if (!shm_verify_inode_seq(client, ino, seq)) {
        return -1;
    }
    return (ssize_t)done;
}

ssize_t fs_client_pread(fs_client *client, apfs_ino_t ino, uint32_t ofd_id, void *buf, size_t count, uint64_t offset) {
    if (count == 0) {
        return 0;
    }
    ssize_t fast = pread_fast(client, ino, buf, count, offset);
    if (fast >= 0) {
        return fast;
    }
    uint8_t *dst = buf;
    size_t done = 0;
    while (done < count) {
        size_t chunk = count - done > FS_RING_SLOT_DATA ? FS_RING_SLOT_DATA : count - done;
        uint32_t idx;
        int err = acquire_slot(client, &idx);
        if (err < 0) {
            return done > 0 ? (ssize_t)done : err;
        }
        fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
        *slot = (fs_ring_slot_hdr){
            .op = FS_OP_PREAD,
            .arg0 = ino,
            .arg1 = offset + done,
            .arg2 = chunk,
            .arg3 = ofd_id,
        };
        err = submit_slot(client, idx);
        size_t got = slot->out_len;
        if (err == 0 && got > 0) {
            memcpy(dst + done, fs_ring_slot_data(client->link.ring, idx), got);
        }
        release_slot(client, idx);
        if (err < 0) {
            return done > 0 ? (ssize_t)done : err;
        }
        done += got;
        if (got < chunk) {
            break;
        }
    }
    return (ssize_t)done;
}

ssize_t fs_client_pwrite(fs_client *client, apfs_ino_t ino, uint32_t ofd_id, const void *buf, size_t count,
                         uint64_t offset, uint64_t *out_new_size) {
    if (count == 0) {
        return 0;
    }
    const uint8_t *src = buf;
    size_t done = 0;
    uint64_t new_size = 0;
    while (done < count) {
        size_t chunk = count - done > FS_RING_SLOT_DATA ? FS_RING_SLOT_DATA : count - done;
        uint32_t idx;
        int err = acquire_slot(client, &idx);
        if (err < 0) {
            return done > 0 ? (ssize_t)done : err;
        }
        fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
        *slot = (fs_ring_slot_hdr){
            .op = FS_OP_PWRITE,
            .arg0 = ino,
            .arg1 = offset + done,
            .arg2 = chunk,
            .arg3 = ofd_id,
            .in_len = (uint32_t)chunk,
        };
        memcpy(fs_ring_slot_data(client->link.ring, idx), src + done, chunk);
        err = submit_slot(client, idx);
        size_t wrote = (size_t)slot->res0;
        new_size = slot->res1;
        release_slot(client, idx);
        if (err < 0) {
            return done > 0 ? (ssize_t)done : err;
        }
        done += wrote;
        if (wrote < chunk) {
            break;
        }
    }
    if (out_new_size != nullptr) {
        *out_new_size = new_size;
    }
    return (ssize_t)done;
}

ssize_t fs_client_read_shared(fs_client *client, uint32_t ofd_id, void *buf, size_t count) {
    if (count == 0) {
        return 0;
    }
    uint8_t *dst = buf;
    size_t done = 0;
    while (done < count) {
        size_t chunk = count - done > FS_RING_SLOT_DATA ? FS_RING_SLOT_DATA : count - done;
        uint32_t idx;
        int err = acquire_slot(client, &idx);
        if (err < 0) {
            return done > 0 ? (ssize_t)done : err;
        }
        fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
        *slot = (fs_ring_slot_hdr){.op = FS_OP_READ_SHARED, .arg0 = ofd_id, .arg2 = chunk};
        err = submit_slot(client, idx);
        size_t got = slot->out_len;
        if (err == 0 && got > 0) {
            memcpy(dst + done, fs_ring_slot_data(client->link.ring, idx), got);
        }
        release_slot(client, idx);
        if (err < 0) {
            return done > 0 ? (ssize_t)done : err;
        }
        done += got;
        if (got < chunk) {
            break;
        }
    }
    return (ssize_t)done;
}

ssize_t fs_client_write_shared(fs_client *client, uint32_t ofd_id, const void *buf, size_t count) {
    if (count == 0) {
        return 0;
    }
    const uint8_t *src = buf;
    size_t done = 0;
    while (done < count) {
        size_t chunk = count - done > FS_RING_SLOT_DATA ? FS_RING_SLOT_DATA : count - done;
        uint32_t idx;
        int err = acquire_slot(client, &idx);
        if (err < 0) {
            return done > 0 ? (ssize_t)done : err;
        }
        fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
        *slot = (fs_ring_slot_hdr){
            .op = FS_OP_WRITE_SHARED,
            .arg0 = ofd_id,
            .arg2 = chunk,
            .in_len = (uint32_t)chunk,
        };
        memcpy(fs_ring_slot_data(client->link.ring, idx), src + done, chunk);
        err = submit_slot(client, idx);
        size_t wrote = (size_t)slot->res0;
        release_slot(client, idx);
        if (err < 0) {
            return done > 0 ? (ssize_t)done : err;
        }
        done += wrote;
        if (wrote < chunk) {
            break;
        }
    }
    return (ssize_t)done;
}

int fs_client_lseek_shared(fs_client *client, uint32_t ofd_id, int64_t offset, int whence, int64_t *out_pos) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){
        .op = FS_OP_LSEEK_SHARED,
        .arg0 = ofd_id,
        .arg1 = (uint64_t)offset,
        .arg3 = (uint64_t)whence,
    };
    err = submit_slot(client, idx);
    if (err == 0 && out_pos != nullptr) {
        *out_pos = (int64_t)slot->res0;
    }
    release_slot(client, idx);
    return err;
}

int fs_client_truncate(fs_client *client, apfs_ino_t ino, uint64_t new_size) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    client->link.ring->slots[idx] = (fs_ring_slot_hdr){.op = FS_OP_TRUNCATE, .arg0 = ino, .arg1 = new_size};
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

int fs_client_punch_hole(fs_client *client, apfs_ino_t ino, uint64_t start, uint64_t end) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    client->link.ring->slots[idx] = (fs_ring_slot_hdr){.op = FS_OP_PUNCH_HOLE, .arg0 = ino, .arg1 = start, .arg2 = end};
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

int fs_client_sync(fs_client *client, bool full_sync) {
    fs_client_drain_async(client);
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    client->link.ring->slots[idx] = (fs_ring_slot_hdr){.op = FS_OP_SYNC, .flags = full_sync ? 1u : 0u};
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

int fs_client_fsync(fs_client *client, apfs_ino_t ino, bool full_sync) {
    fs_client_drain_async(client);
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    client->link.ring->slots[idx] = (fs_ring_slot_hdr){.op = FS_OP_FSYNC, .flags = full_sync ? 1u : 0u, .arg0 = ino};
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

int fs_client_seek_data_hole(fs_client *client, apfs_ino_t ino, uint64_t offset, bool find_hole, uint64_t *out_offset) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){
        .op = FS_OP_SEEK_DATA_HOLE,
        .flags = find_hole ? 1u : 0u,
        .arg0 = ino,
        .arg1 = offset,
    };
    err = submit_slot(client, idx);
    if (err == 0 && out_offset != nullptr) {
        *out_offset = slot->res0;
    }
    release_slot(client, idx);
    return err;
}

int fs_client_readdir_iter(fs_client *client, apfs_ino_t dir_ino, uint32_t ofd_id, uint64_t *io_cookie,
                           size_t max_entries, fs_dirent_emit_fn emit, void *ctx, bool *eof_out) {
    if (eof_out != nullptr) {
        *eof_out = false;
    }
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    uint64_t start_cookie = io_cookie != nullptr ? *io_cookie : 0;
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){
        .op = FS_OP_READDIR,
        .arg0 = dir_ino,
        .arg1 = ofd_id,
        .arg2 = start_cookie,
        .arg3 = max_entries,
    };
    err = submit_slot(client, idx);
    if (err == 0) {
        const uint8_t *data = fs_ring_slot_data(client->link.ring, idx);
        size_t out_len = slot->out_len;
        if (out_len > FS_RING_SLOT_DATA) {
            out_len = FS_RING_SLOT_DATA;
        }
        size_t off = 0;
        uint64_t prev_cookie = start_cookie;
        bool stopped = false;
        while (off + sizeof(fs_wire_dirent) <= out_len) {
            const fs_wire_dirent *wd = (const fs_wire_dirent *)(data + off);
            size_t rec = fs_wire_dirent_size(wd->name_len);
            if (wd->name_len > APFS_NAME_MAX || off + rec > out_len) {
                break;
            }
            if (!emit(ctx, wd->ino, wd->next_cookie, wd->dtype, wd->name, wd->name_len)) {
                stopped = true;
                break;
            }
            prev_cookie = wd->next_cookie;
            off += rec;
        }
        if (stopped) {
            if (io_cookie != nullptr) {
                *io_cookie = prev_cookie;
            }
            if (eof_out != nullptr) {
                *eof_out = false;
            }
        } else {
            if (io_cookie != nullptr) {
                *io_cookie = slot->res1;
            }
            if (eof_out != nullptr) {
                *eof_out = slot->res1 == UINT64_MAX;
            }
        }
    }
    release_slot(client, idx);
    return err;
}

typedef struct {
    apfs_dirent *out;
    size_t max_entries;
    size_t count;
} readdir_array_ctx;

static bool readdir_array_emit(void *vctx, apfs_ino_t ino, uint64_t next_cookie, uint8_t dtype, const char *name,
                               uint16_t name_len) {
    readdir_array_ctx *c = vctx;
    if (c->count >= c->max_entries) {
        return false;
    }
    apfs_dirent *d = &c->out[c->count++];
    d->ino = ino;
    d->next_cookie = next_cookie;
    d->dtype = dtype;
    d->name_len = name_len;
    memcpy(d->name, name, name_len);
    d->name[name_len] = '\0';
    return true;
}

int fs_client_readdir(fs_client *client, apfs_ino_t dir_ino, uint32_t ofd_id, uint64_t *io_cookie, apfs_dirent *out,
                      size_t max_entries, size_t *out_count) {
    readdir_array_ctx ctx = {.out = out, .max_entries = max_entries, .count = 0};
    int err =
        fs_client_readdir_iter(client, dir_ino, ofd_id, io_cookie, max_entries, readdir_array_emit, &ctx, nullptr);
    if (err == 0 && out_count != nullptr) {
        *out_count = ctx.count;
    }
    return err;
}

int fs_client_mkdir(fs_client *client, apfs_ino_t dir_ino, const char *name, size_t len, uint16_t mode, uint32_t uid,
                    uint32_t gid, apfs_stat *out) {
    if (len > APFS_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){
        .op = FS_OP_MKDIR,
        .uid = uid,
        .gid = gid,
        .mode = mode,
        .arg0 = dir_ino,
        .in_len = (uint32_t)len,
    };
    memcpy(fs_ring_slot_data(client->link.ring, idx), name, len);
    err = submit_slot(client, idx);
    if (err == 0 && out != nullptr) {
        *out = slot->stat_buf;
    }
    release_slot(client, idx);
    return err;
}

int fs_client_mknod(fs_client *client, apfs_ino_t dir_ino, const char *name, size_t len, uint16_t mode, uint32_t uid,
                    uint32_t gid, uint32_t rdev, apfs_stat *out) {
    if (len > APFS_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){
        .op = FS_OP_MKNOD,
        .uid = uid,
        .gid = gid,
        .mode = mode,
        .arg0 = dir_ino,
        .arg3 = rdev,
        .in_len = (uint32_t)len,
    };
    memcpy(fs_ring_slot_data(client->link.ring, idx), name, len);
    err = submit_slot(client, idx);
    if (err == 0 && out != nullptr) {
        *out = slot->stat_buf;
    }
    release_slot(client, idx);
    return err;
}

int fs_client_symlink(fs_client *client, apfs_ino_t dir_ino, const char *name, size_t len, const char *target,
                      size_t target_len, uint16_t mode, uint32_t uid, uint32_t gid, apfs_stat *out) {
    if (len > APFS_NAME_MAX || target_len > DARWIN_PATH_MAX || len + target_len > FS_RING_SLOT_DATA) {
        return -ENAMETOOLONG;
    }
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){
        .op = FS_OP_SYMLINK,
        .uid = uid,
        .gid = gid,
        .mode = mode,
        .arg0 = dir_ino,
        .arg2 = len,
        .arg3 = target_len,
        .in_len = (uint32_t)(len + target_len),
    };
    uint8_t *data = fs_ring_slot_data(client->link.ring, idx);
    memcpy(data, name, len);
    memcpy(data + len, target, target_len);
    err = submit_slot(client, idx);
    if (err == 0 && out != nullptr) {
        *out = slot->stat_buf;
    }
    release_slot(client, idx);
    return err;
}

ssize_t fs_client_readlink(fs_client *client, apfs_ino_t ino, char *buf, size_t size) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){.op = FS_OP_READLINK, .arg0 = ino, .arg2 = size};
    err = submit_slot(client, idx);
    ssize_t res = err;
    if (err == 0) {
        size_t copy = slot->out_len < size ? slot->out_len : size;
        memcpy(buf, fs_ring_slot_data(client->link.ring, idx), copy);
        res = (ssize_t)copy;
    }
    release_slot(client, idx);
    return res;
}

int fs_client_link(fs_client *client, apfs_ino_t ino, apfs_ino_t new_dir, const char *new_name, size_t new_len) {
    if (new_len > APFS_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){
        .op = FS_OP_LINK,
        .arg0 = ino,
        .arg1 = new_dir,
        .in_len = (uint32_t)new_len,
    };
    memcpy(fs_ring_slot_data(client->link.ring, idx), new_name, new_len);
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

int fs_client_unlink(fs_client *client, apfs_ino_t dir_ino, const char *name, size_t len) {
    if (len > APFS_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){.op = FS_OP_UNLINK, .arg0 = dir_ino, .in_len = (uint32_t)len};
    memcpy(fs_ring_slot_data(client->link.ring, idx), name, len);
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

int fs_client_rmdir(fs_client *client, apfs_ino_t dir_ino, const char *name, size_t len) {
    if (len > APFS_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){.op = FS_OP_RMDIR, .arg0 = dir_ino, .in_len = (uint32_t)len};
    memcpy(fs_ring_slot_data(client->link.ring, idx), name, len);
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

int fs_client_rename(fs_client *client, apfs_ino_t old_dir, const char *old_name, size_t old_len, apfs_ino_t new_dir,
                     const char *new_name, size_t new_len, uint32_t flags) {
    if (old_len > APFS_NAME_MAX || new_len > APFS_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){
        .op = FS_OP_RENAME,
        .flags = flags,
        .arg0 = old_dir,
        .arg1 = new_dir,
        .arg2 = old_len,
        .arg3 = new_len,
        .in_len = (uint32_t)(old_len + new_len),
    };
    uint8_t *data = fs_ring_slot_data(client->link.ring, idx);
    memcpy(data, old_name, old_len);
    memcpy(data + old_len, new_name, new_len);
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

int fs_client_clonefile(fs_client *client, apfs_ino_t src_ino, apfs_ino_t dst_dir, const char *dst_name, size_t dst_len,
                        const apfs_clone_options *options, bool directory, apfs_stat *out) {
    if (dst_len > APFS_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){
        .op = FS_OP_CLONEFILE,
        .flags = (options->keep_owner ? FS_CLONE_KEEP_OWNER : 0) | (options->security ? FS_CLONE_SECURITY : 0),
        .uid = options->uid,
        .gid = options->gid,
        .mode = options->mode,
        .arg0 = src_ino,
        .arg1 = dst_dir,
        .arg2 = directory,
        .in_len = (uint32_t)dst_len,
    };
    memcpy(fs_ring_slot_data(client->link.ring, idx), dst_name, dst_len);
    err = submit_slot(client, idx);
    if (err == 0 && out != nullptr) {
        *out = slot->stat_buf;
    }
    release_slot(client, idx);
    return err;
}

int fs_client_statfs(fs_client *client, apfs_statfs_info *out) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){.op = FS_OP_STATFS};
    err = submit_slot(client, idx);
    if (err == 0 && slot->out_len >= sizeof(*out)) {
        memcpy(out, fs_ring_slot_data(client->link.ring, idx), sizeof(*out));
    }
    release_slot(client, idx);
    return err;
}

// MARK: - Extended Attributes

static bool has_no_xattr(const fs_client *client, apfs_ino_t ino) {
    fs_shm_inode snap;
    return shm_read_inode(client, ino, &snap, nullptr) && (snap.flags & FS_INO_NO_XATTR) != 0;
}

// Gets a value for the operation in the slot, whose size limit is `size`.
static ssize_t get_value(fs_client *client, uint32_t idx, uint8_t *value) {
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    const uint8_t *data = fs_ring_slot_data(client->link.ring, idx);
    int err = submit_slot(client, idx);
    size_t length = (size_t)slot->res0, done = 0;
    while (err == 0 && slot->out_len > 0) {
        memcpy(value + done, data, slot->out_len);
        done += slot->out_len;
        if (done == length) {
            break;
        }
        *slot = (fs_ring_slot_hdr){.op = FS_OP_VALUE_GET, .arg0 = done};
        err = submit_slot(client, idx);
    }
    return err < 0 ? err : (ssize_t)length;
}

ssize_t fs_client_getxattr(fs_client *client, apfs_ino_t ino, const char *name, void *value, size_t size,
                           uint64_t position) {
    if (has_no_xattr(client, ino)) {
        return -ENOATTR;
    }
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    bool partial = fs_xattr_partial(name) && size > 0;
    size_t name_length = strlen(name), done = 0;
    ssize_t length;
    do {
        size_t part = partial ? MIN(size - done, FS_RING_SLOT_DATA) : size;
        client->link.ring->slots[idx] = (fs_ring_slot_hdr){
            .op = FS_OP_GETXATTR,
            .arg0 = ino,
            .arg1 = position + done,
            .arg2 = part,
            .in_len = (uint32_t)name_length,
        };
        memcpy(fs_ring_slot_data(client->link.ring, idx), name, name_length);
        length = get_value(client, idx, (uint8_t *)value + done);
        done += length > 0 ? (size_t)length : 0;
        partial = partial && length == (ssize_t)part && done < size;
    } while (partial);
    release_slot(client, idx);
    return length < 0 ? length : (ssize_t)done;
}

// Leaves the value with the server until the next operation in the slot.
static int put_value(fs_client *client, uint32_t idx, const uint8_t *value, size_t size) {
    int err = 0;
    for (size_t done = 0; err == 0 && done < size;) {
        size_t part = MIN(size - done, FS_RING_SLOT_DATA);
        client->link.ring->slots[idx] =
            (fs_ring_slot_hdr){.op = FS_OP_VALUE_PUT, .arg0 = done, .arg1 = size, .in_len = (uint32_t)part};
        memcpy(fs_ring_slot_data(client->link.ring, idx), value + done, part);
        err = submit_slot(client, idx);
        done += part;
    }
    return err;
}

int fs_client_setxattr(fs_client *client, apfs_ino_t ino, const char *name, const void *value, size_t size,
                       uint64_t position, uint32_t flags) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    size_t name_size = strlen(name) + 1, capacity = FS_RING_SLOT_DATA - name_size, done = 0;
    bool partial = fs_xattr_partial(name);
    if (!partial && size > capacity) {
        err = put_value(client, idx, value, size);
        done = size;
    }
    while (err == 0) {
        size_t part = MIN(size - done, capacity);
        client->link.ring->slots[idx] = (fs_ring_slot_hdr){
            .op = FS_OP_SETXATTR,
            .flags = flags,
            .arg0 = ino,
            .arg1 = partial ? position + done : position,
            .arg2 = name_size - 1,
            .in_len = (uint32_t)(name_size + part),
        };
        uint8_t *data = fs_ring_slot_data(client->link.ring, idx);
        memcpy(data, name, name_size);
        if (part > 0) {
            memcpy(data + name_size, (const uint8_t *)value + done, part);
        }
        err = submit_slot(client, idx);
        done += part;
        flags = 0;
        if (done == size) {
            break;
        }
    }
    release_slot(client, idx);
    return err;
}

int fs_client_removexattr(fs_client *client, apfs_ino_t ino, const char *name) {
    size_t nlen = strlen(name);
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){.op = FS_OP_REMOVEXATTR, .arg0 = ino, .in_len = (uint32_t)nlen};
    memcpy(fs_ring_slot_data(client->link.ring, idx), name, nlen);
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

ssize_t fs_client_listxattr(fs_client *client, apfs_ino_t ino, char *names, size_t size) {
    if (has_no_xattr(client, ino)) {
        return 0;
    }
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    client->link.ring->slots[idx] = (fs_ring_slot_hdr){.op = FS_OP_LISTXATTR, .arg0 = ino, .arg2 = size};
    ssize_t length = get_value(client, idx, (uint8_t *)names);
    release_slot(client, idx);
    return length;
}

// MARK: - Locks, Extents, Shadow/Staging, SCM_RIGHTS, Vnode Watches

// Returns the error of the operation, which leaves its result in `result` if that is not NULL.
static int lock_operation(fs_client *client, const fs_ring_slot_hdr *operation, uint64_t *wait, fs_lock *result) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = *operation;
    err = submit_slot(client, idx);
    if (wait != nullptr) {
        *wait = slot->res0;
    }
    if (result != nullptr && slot->out_len > 0) {
        memcpy(result, fs_ring_slot_data(client->link.ring, idx), sizeof(*result));
    }
    release_slot(client, idx);
    return err;
}

// The kernel interrupts and restarts reading from the pipe as it does with a lock of its own.
static int await_lock(fs_client *client, uint64_t wait) {
    char path[PATH_MAX];
    fs_wait_path(client->run_path, wait, path);
    int fd = private_fd(open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    int err = fd < 0 ? -errno : 0;
    if (fd >= 0) {
        fcntl(fd, F_SETFL, 0);
        uint8_t byte;
        (read)(fd, &byte, 1);
        (close)(fd);
    }
    int result = lock_operation(client, &(fs_ring_slot_hdr){.op = FS_OP_LOCK_END_WAIT, .arg0 = wait}, nullptr, nullptr);
    // It can be there already.
    return result == -EINTR && err != 0 ? err : result;
}

int fs_client_lock(fs_client *client, uint32_t ofd_id, fs_lock_kind kind, bool exclusive, int64_t start, int64_t end,
                   uint64_t timeout) {
    // Closing a file ends the locks of the process on it.
    fs_client_drain_async(client);
    fs_ring_slot_hdr operation = {
        .op = FS_OP_LOCK,
        .flags = kind | (exclusive ? FS_LOCK_EXCLUSIVE : 0),
        .arg0 = ofd_id,
        .arg1 = (uint64_t)start,
        .arg2 = (uint64_t)end,
        .arg3 = timeout,
    };
    uint64_t id = 0;
    int err = lock_operation(client, &operation, &id, nullptr);
    return err == 0 && id != 0 ? await_lock(client, id) : err;
}

int fs_client_unlock(fs_client *client, uint32_t ofd_id, fs_lock_kind kind, int64_t start, int64_t end) {
    fs_ring_slot_hdr operation = {
        .op = FS_OP_UNLOCK, .flags = kind, .arg0 = ofd_id, .arg1 = (uint64_t)start, .arg2 = (uint64_t)end};
    return lock_operation(client, &operation, nullptr, nullptr);
}

int fs_client_lock_query(fs_client *client, uint32_t ofd_id, fs_lock_kind kind, bool exclusive, int64_t start,
                         int64_t end, fs_lock *conflict) {
    fs_ring_slot_hdr operation = {
        .op = FS_OP_LOCK_QUERY,
        .flags = kind | (exclusive ? FS_LOCK_EXCLUSIVE : 0),
        .arg0 = ofd_id,
        .arg1 = (uint64_t)start,
        .arg2 = (uint64_t)end,
    };
    *conflict = (fs_lock){};
    return lock_operation(client, &operation, nullptr, conflict);
}

int fs_client_map_extents(fs_client *client, apfs_ino_t ino, uint64_t start, uint64_t end, apfs_extent *out,
                          size_t capacity, size_t *count) {
    *count = 0;
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){.op = FS_OP_MAP_EXTENTS, .arg0 = ino, .arg1 = start, .arg2 = end, .arg3 = capacity};
    err = submit_slot(client, idx);
    if (err == 0) {
        *count = slot->res0;
        memcpy(out, fs_ring_slot_data(client->link.ring, idx), *count * sizeof(*out));
    }
    release_slot(client, idx);
    return err;
}

int fs_client_unmap_extent(fs_client *client, const apfs_extent *extent) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    client->link.ring->slots[idx] = (fs_ring_slot_hdr){
        .op = FS_OP_UNMAP_EXTENT, .arg0 = extent->phys_block, .arg1 = extent->length / APFS_BLOCK_SIZE};
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

int fs_client_materialize(fs_client *client, apfs_ino_t ino, bool writable, char host_path_out[PATH_MAX],
                          uint64_t *size_out) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){.op = FS_OP_MATERIALIZE, .flags = writable ? 1u : 0u, .arg0 = ino};
    err = submit_slot(client, idx);
    if (err == 0) {
        if (slot->out_len >= PATH_MAX) {
            err = -ENAMETOOLONG;
        } else {
            memcpy(host_path_out, fs_ring_slot_data(client->link.ring, idx), slot->out_len);
            host_path_out[slot->out_len] = '\0';
            if (size_out != nullptr) {
                *size_out = slot->res0;
            }
        }
    }
    release_slot(client, idx);
    return err;
}

int fs_client_materialized_sync(fs_client *client, apfs_ino_t ino) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    client->link.ring->slots[idx] = (fs_ring_slot_hdr){.op = FS_OP_MATERIALIZED_SYNC, .arg0 = ino};
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

int fs_client_lease_release(fs_client *client, apfs_ino_t ino, bool writable) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    client->link.ring->slots[idx] =
        (fs_ring_slot_hdr){.op = FS_OP_LEASE_RELEASE, .arg0 = ino, .arg1 = !writable, .arg2 = writable};
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

int fs_client_open_host(fs_client *client, uint32_t ofd_id, int *fd_out) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    client->link.ring->slots[idx] = (fs_ring_slot_hdr){.op = FS_OP_OPEN_HOST, .arg0 = ofd_id};
    err = submit_slot(client, idx);
    if (err == 0) {
        darwin_mutex_lock(&client->lock);
        while (client->passed_fds[idx] == -1 && !client->disconnected) {
            wait_doorbell_locked(client);
        }
        *fd_out = client->passed_fds[idx];
        client->passed_fds[idx] = -1;
        err = *fd_out == -1 ? -EIO : *fd_out < 0 ? -EMFILE : 0;
        darwin_mutex_unlock(&client->lock);
    }
    release_slot(client, idx);
    return err;
}

static int scm_abort(fs_client *client, uint64_t token) {
    if (token == 0) {
        return 0;
    }
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    client->link.ring->slots[idx] = (fs_ring_slot_hdr){.op = FS_OP_SCM_ABORT, .arg0 = token};
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

// `wire` is what identifies a descriptor in a message to a process that receives `token_fd`.
static bool read_scm_token(int token_fd, fs_scm_wire_token *wire) {
    struct stat st;
    return fstat(token_fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 0 && st.st_size == (off_t)sizeof(*wire) &&
           (pread)(token_fd, wire, sizeof(*wire), 0) == (ssize_t)sizeof(*wire) && wire->magic0 == FS_SCM_MAGIC_0 &&
           wire->magic1 == FS_SCM_MAGIC_1;
}

void fs_scm_abort(int token_fd) {
    fs_scm_wire_token wire;
    fs_client *client = read_scm_token(token_fd, &wire) ? fs_client_of(wire.device) : nullptr;
    if (client != nullptr) {
        scm_abort(client, wire.token);
    }
}

int fs_client_scm_export(fs_client *client, uint32_t ofd_id, int *token_fd_out) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){.op = FS_OP_SCM_EXPORT, .arg0 = ofd_id};
    err = submit_slot(client, idx);
    uint64_t token = slot->res0;
    release_slot(client, idx);
    if (err < 0) {
        return err;
    }
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/scm/%u.%llu", client->run_path, client->link.ring->client_id,
                     (unsigned long long)token);
    if (n <= 0 || n >= PATH_MAX) {
        scm_abort(client, token);
        return -ENAMETOOLONG;
    }
    // Unlinked regular file avoids XNU unp_gc dropping peer-closed AF_UNIX socket buffers in flight over SCM_RIGHTS.
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        int oerr = -errno;
        scm_abort(client, token);
        return oerr;
    }
    unlink(path);
    fs_scm_wire_token wire = {
        .magic0 = FS_SCM_MAGIC_0, .magic1 = FS_SCM_MAGIC_1, .token = token, .device = client->device};
    ssize_t w = (pwrite)(fd, &wire, sizeof(wire), 0);
    if (w != (ssize_t)sizeof(wire)) {
        int werr = w < 0 ? -errno : -EIO;
        (close)(fd);
        scm_abort(client, token);
        return werr;
    }
    *token_fd_out = fd;
    return 0;
}

int fs_scm_redeem(int token_fd, fs_client **client_out, uint32_t *ofd_id_out, apfs_ino_t *ino_out,
                  uint32_t *status_flags_out) {
    fs_scm_wire_token wire;
    if (!read_scm_token(token_fd, &wire)) {
        return -EFTYPE;
    }
    fs_client *client = fs_client_of(wire.device);
    if (client == nullptr) {
        return -ENOMEM;
    }
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    fs_ring_slot_hdr *slot = &client->link.ring->slots[idx];
    *slot = (fs_ring_slot_hdr){.op = FS_OP_SCM_REDEEM, .arg0 = wire.token};
    err = submit_slot(client, idx);
    if (err == 0) {
        *client_out = client;
        *ofd_id_out = (uint32_t)slot->res0;
        *ino_out = slot->stat_buf.ino;
        *status_flags_out = (uint32_t)slot->res1;
    }
    release_slot(client, idx);
    return err;
}

int fs_client_vnode_watch(fs_client *client, apfs_ino_t ino, uint32_t fflags, uint64_t watch_id) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    client->link.ring->slots[idx] = (fs_ring_slot_hdr){
        .op = FS_OP_VNODE_WATCH,
        .flags = fflags,
        .arg0 = ino,
        .arg1 = watch_id,
    };
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}

int fs_client_vnode_unwatch(fs_client *client, apfs_ino_t ino, uint64_t watch_id) {
    uint32_t idx;
    int err = acquire_slot(client, &idx);
    if (err < 0) {
        return err;
    }
    client->link.ring->slots[idx] = (fs_ring_slot_hdr){.op = FS_OP_VNODE_UNWATCH, .arg0 = ino, .arg1 = watch_id};
    err = submit_slot(client, idx);
    release_slot(client, idx);
    return err;
}
