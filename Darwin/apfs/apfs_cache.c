#include "apfs/apfs_internal.h"

#include <errno.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

enum {
    APFS_CACHE_RA_BLOCKS = 16u,
    APFS_CACHE_RO_RA_BLOCKS = 4u,
    APFS_CACHE_LOCK_MASK = 63u,
};

static bool is_power_of_two(uint32_t v) {
    return v != 0 && (v & (v - 1u)) == 0;
}

static inline void lock_bucket(apfs_cache *c, uint64_t bucket) {
    if (c->read_only) {
        os_unfair_lock_lock(&c->bucket_locks[bucket & APFS_CACHE_LOCK_MASK]);
    }
}

static inline void unlock_bucket(apfs_cache *c, uint64_t bucket) {
    if (c->read_only) {
        os_unfair_lock_unlock(&c->bucket_locks[bucket & APFS_CACHE_LOCK_MASK]);
    }
}

static int pread_full(int fd, void *buf, size_t len, off_t off) {
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, p + done, len - done, off + (off_t)done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        if (n == 0) {
            memset(p + done, 0, len - done);
            break;
        }
        done += (size_t)n;
    }
    return 0;
}

static inline void mark_slot_dirty(apfs_cache *c, uint32_t slot) {
    if (!c->priv[slot].dirty) {
        c->priv[slot].dirty = 1u;
        c->priv[slot].dirty_pos = c->dirty_count;
        c->dirty_slots[c->dirty_count++] = slot;
        if (!c->priv[slot].is_meta) {
            c->dirty_data_count++;
        }
    }
}

static inline void clear_slot_dirty(apfs_cache *c, uint32_t slot) {
    if (c->priv[slot].dirty) {
        uint32_t pos = c->priv[slot].dirty_pos;
        uint32_t last = c->dirty_slots[--c->dirty_count];
        if (pos < c->dirty_count) {
            c->dirty_slots[pos] = last;
            c->priv[last].dirty_pos = pos;
        }
        c->priv[slot].dirty = 0u;
        if (!c->priv[slot].is_meta && c->dirty_data_count > 0) {
            c->dirty_data_count--;
        }
    }
}

int apfs_cache_init(apfs_cache *c, int fd, void *shm, size_t shm_size, uint32_t slot_count, uint64_t committed_xid,
                    uint64_t tx_xid, bool read_only) {
    memset(c, 0, sizeof(*c));
    if (slot_count == 0) {
        slot_count = 8192u;
    }
    if (slot_count < 64u || !is_power_of_two(slot_count) || (slot_count % APFS_CACHE_WAYS) != 0) {
        return -EINVAL;
    }
    size_t required = apfs_cache_shm_size(slot_count);
    void *mem = shm;
    bool owns = false;
    if (!mem) {
        if (posix_memalign(&mem, 16384u, required) != 0) {
            return -ENOMEM;
        }
        owns = true;
    } else if (shm_size < required) {
        return -EINVAL;
    }

    uint32_t bucket_count = slot_count / APFS_CACHE_WAYS;
    apfs_cache_slot_priv *priv = calloc(slot_count, sizeof(*priv));
    uint32_t *clock_hand = calloc(bucket_count, sizeof(*clock_hand));
    uint32_t *dirty_slots = read_only ? nullptr : malloc((size_t)slot_count * sizeof(*dirty_slots));
    apfs_cache_dirty_entry *flush_buf = read_only ? nullptr : malloc((size_t)slot_count * sizeof(*flush_buf));
    if (!priv || !clock_hand || (!read_only && (!dirty_slots || !flush_buf))) {
        free(priv);
        free(clock_hand);
        free(dirty_slots);
        free(flush_buf);
        if (owns) {
            free(mem);
        }
        return -ENOMEM;
    }

    size_t pages_off = (128u + (size_t)slot_count * sizeof(apfs_cache_slot_pub) + 16383u) & ~(size_t)16383u;
    apfs_cache_shm_header *hdr = (apfs_cache_shm_header *)mem;
    memset(hdr, 0, 128u);
    hdr->magic = APFS_CACHE_SHM_MAGIC;
    hdr->version = APFS_CACHE_SHM_VER;
    hdr->bucket_count = bucket_count;
    hdr->ways = APFS_CACHE_WAYS;
    atomic_init(&hdr->committed_xid, committed_xid);
    atomic_init(&hdr->tx_xid, tx_xid);
    hdr->meta_offset = 128u;
    hdr->pages_offset = pages_off;
    hdr->total_size = required;

    apfs_cache_slot_pub *pub = (apfs_cache_slot_pub *)((uint8_t *)mem + hdr->meta_offset);
    for (uint32_t i = 0; i < slot_count; i++) {
        atomic_init(&pub[i].seq, 0u);
        atomic_init(&pub[i].paddr, UINT64_MAX);
    }

    c->hdr = hdr;
    c->pub = pub;
    c->pages = (uint8_t *)mem + hdr->pages_offset;
    c->priv = priv;
    c->clock_hand = clock_hand;
    c->dirty_slots = dirty_slots;
    c->flush_buf = flush_buf;
    c->ra_buf = nullptr;
    c->bucket_count = bucket_count;
    c->slot_count = slot_count;
    c->dirty_count = 0;
    c->dirty_data_count = 0;
    c->owns_mem = owns;
    c->read_only = read_only;
    c->fd = fd;
    for (size_t i = 0; i < sizeof(c->bucket_locks) / sizeof(c->bucket_locks[0]); i++) {
        c->bucket_locks[i] = OS_UNFAIR_LOCK_INIT;
    }
    return 0;
}

void apfs_cache_destroy(apfs_cache *c) {
    if (!c) {
        return;
    }
    free(c->priv);
    free(c->clock_hand);
    free(c->dirty_slots);
    free(c->flush_buf);
    free(c->ra_buf);
    for (size_t i = 0; i < c->undo.cap; i++) {
        free(c->undo.items[i].page);
    }
    free(c->undo.items);
    if (c->owns_mem) {
        free(c->hdr);
    }
    memset(c, 0, sizeof(*c));
}

static void begin_seq(apfs_cache *c, uint32_t slot) {
    uint64_t s = atomic_load_explicit(&c->pub[slot].seq, memory_order_relaxed);
    atomic_store_explicit(&c->pub[slot].seq, s + 1u, memory_order_relaxed);
    if (!c->owns_mem) {
        atomic_thread_fence(memory_order_seq_cst);
    }
}

static void undo_capture(apfs_cache *c, uint32_t slot) {
    apfs_undo_log *undo = &c->undo;
    if (undo->len == undo->cap) {
        size_t cap = undo->cap ? undo->cap * 2u : 32u;
        apfs_undo_page *items = realloc(undo->items, cap * sizeof(*items));
        if (!items) {
            undo->incomplete = true;
            return;
        }
        memset(items + undo->cap, 0, (cap - undo->cap) * sizeof(*items));
        undo->items = items;
        undo->cap = cap;
    }
    apfs_undo_page *item = &undo->items[undo->len];
    if (!item->page) {
        item->page = malloc(APFS_BLOCK_SIZE);
        if (!item->page) {
            undo->incomplete = true;
            return;
        }
    }
    memcpy(item->page, c->pages + (size_t)slot * APFS_BLOCK_SIZE, APFS_BLOCK_SIZE);
    item->paddr = atomic_load_explicit(&c->pub[slot].paddr, memory_order_relaxed);
    item->xid = c->priv[slot].xid;
    item->has_cksum = c->priv[slot].has_cksum;
    item->is_meta = c->priv[slot].is_meta;
    undo->len++;
    c->priv[slot].undo_seq = undo->seq;
}

void apfs_cache_begin_write(apfs_cache *c, uint32_t slot) {
    if (c->undo.active && c->priv[slot].undo_seq != c->undo.seq) {
        undo_capture(c, slot);
    }
    begin_seq(c, slot);
}

void apfs_cache_end_write(apfs_cache *c, uint32_t slot, bool mark_dirty, bool has_cksum, uint64_t xid) {
    if (mark_dirty) {
        mark_slot_dirty(c, slot);
    }
    if (has_cksum) {
        c->priv[slot].has_cksum = 1u;
    }
    if (xid != 0) {
        c->priv[slot].xid = xid;
    }
    uint64_t s = atomic_load_explicit(&c->pub[slot].seq, memory_order_relaxed);
    atomic_store_explicit(&c->pub[slot].seq, s + 1u, c->owns_mem ? memory_order_relaxed : memory_order_release);
}

void apfs_cache_pin(apfs_cache *c, uint32_t slot) {
    c->priv[slot].pin_count++;
}

void apfs_cache_unpin(apfs_cache *c, uint32_t slot) {
    if (c->priv[slot].pin_count > 0) {
        c->priv[slot].pin_count--;
    }
}

void apfs_cache_release(apfs_cache *c, uint32_t slot) {
    if (!c->read_only) {
        return;
    }
    uint64_t bucket = slot / APFS_CACHE_WAYS;
    os_unfair_lock_lock(&c->bucket_locks[bucket & APFS_CACHE_LOCK_MASK]);
    if (c->priv[slot].pin_count > 0) {
        c->priv[slot].pin_count--;
    }
    os_unfair_lock_unlock(&c->bucket_locks[bucket & APFS_CACHE_LOCK_MASK]);
}

static int cmp_dirty_entry(const void *a, const void *b) {
    uint64_t pa = ((const apfs_cache_dirty_entry *)a)->paddr;
    uint64_t pb = ((const apfs_cache_dirty_entry *)b)->paddr;
    return (pa > pb) - (pa < pb);
}

static int write_run(apfs_cache *c, const apfs_cache_dirty_entry *list, size_t count) {
    enum { MAX_IOV = 256 };
    struct iovec iov[MAX_IOV];
    for (size_t done = 0; done < count;) {
        int n = 0;
        while (done + (size_t)n < count && n < MAX_IOV) {
            iov[n] = (struct iovec){
                .iov_base = c->pages + (size_t)list[done + (size_t)n].slot * APFS_BLOCK_SIZE,
                .iov_len = APFS_BLOCK_SIZE,
            };
            n++;
        }
        size_t total = (size_t)n * APFS_BLOCK_SIZE;
        off_t base_off = (off_t)(list[done].paddr * APFS_BLOCK_SIZE);
        size_t bytes = 0;
        while (bytes < total) {
            int first = (int)(bytes / APFS_BLOCK_SIZE);
            size_t skip = bytes % APFS_BLOCK_SIZE;
            struct iovec *v = &iov[first];
            struct iovec saved = v[0];
            v[0].iov_base = (uint8_t *)saved.iov_base + skip;
            v[0].iov_len = saved.iov_len - skip;
            ssize_t w = pwritev(c->fd, v, n - first, base_off + (off_t)bytes);
            v[0] = saved;
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return -errno;
            }
            if (w == 0) {
                return -EIO;
            }
            bytes += (size_t)w;
        }
        done += (size_t)n;
    }
    return 0;
}

static int write_sorted_blocks(apfs_cache *c, const apfs_cache_dirty_entry *list, size_t count) {
    for (size_t start = 0; start < count;) {
        size_t end = start;
        do {
            const uint32_t slot = list[end].slot;
            if (c->priv[slot].has_cksum) {
                uint8_t *page = c->pages + (size_t)slot * APFS_BLOCK_SIZE;
                uint64_t ck = apfs_fletcher64(page, APFS_BLOCK_SIZE);
                begin_seq(c, slot);
                memcpy(page, &ck, sizeof(ck));
                apfs_cache_end_write(c, slot, false, true, 0);
            }
            end++;
        } while (end < count && list[end].paddr == list[end - 1u].paddr + 1u);
        int err = write_run(c, list + start, end - start);
        if (err != 0) {
            return err;
        }
        for (size_t i = start; i < end; i++) {
            clear_slot_dirty(c, list[i].slot);
        }
        start = end;
    }
    return 0;
}

static int flush_single_slot(apfs_cache *c, uint32_t slot) {
    apfs_cache_dirty_entry entry = {
        .paddr = atomic_load_explicit(&c->pub[slot].paddr, memory_order_relaxed),
        .slot = slot,
    };
    return write_sorted_blocks(c, &entry, 1u);
}

static int select_victim(apfs_cache *c, uint64_t bucket, uint32_t *out_slot) {
    uint32_t base = (uint32_t)(bucket * APFS_CACHE_WAYS);
    for (uint32_t w = 0; w < APFS_CACHE_WAYS; w++) {
        if (!c->priv[base + w].valid) {
            *out_slot = base + w;
            return 0;
        }
    }

    uint32_t hand = c->clock_hand[bucket];
    for (int attempt = 0; attempt < 2; attempt++) {
        for (int pass = 0; pass < 4; pass++) {
            for (uint32_t i = 0; i < APFS_CACHE_WAYS; i++) {
                uint32_t w = (hand + i) & (APFS_CACHE_WAYS - 1u);
                uint32_t idx = base + w;
                if (c->priv[idx].pin_count != 0 || c->priv[idx].dirty) {
                    continue;
                }
                if (c->priv[idx].ref == 0 || pass >= 3) {
                    c->clock_hand[bucket] = (w + 1u) & (APFS_CACHE_WAYS - 1u);
                    *out_slot = idx;
                    return 0;
                }
                c->priv[idx].ref--;
            }
        }
        if (attempt == 0 && !c->read_only && c->dirty_data_count >= 512u) {
            int err = apfs_cache_flush_dirty_data(c);
            if (err != 0) {
                return err;
            }
            continue;
        }
        break;
    }

    if (c->read_only) {
        return -ENOMEM;
    }

    for (int meta_pass = 0; meta_pass < 2; meta_pass++) {
        for (uint32_t i = 0; i < APFS_CACHE_WAYS; i++) {
            uint32_t w = (hand + i) & (APFS_CACHE_WAYS - 1u);
            uint32_t idx = base + w;
            if (c->priv[idx].pin_count != 0) {
                continue;
            }
            if (meta_pass == 0 && c->priv[idx].is_meta) {
                continue;
            }
            int err = flush_single_slot(c, idx);
            if (err != 0) {
                return err;
            }
            c->clock_hand[bucket] = (w + 1u) & (APFS_CACHE_WAYS - 1u);
            *out_slot = idx;
            return 0;
        }
    }

    return -ENOMEM;
}

static bool find_in_bucket(apfs_cache *c, uint64_t paddr, uint64_t bucket, uint32_t *out_slot) {
    uint32_t base = (uint32_t)(bucket * APFS_CACHE_WAYS);
    for (uint32_t w = 0; w < APFS_CACHE_WAYS; w++) {
        uint32_t idx = base + w;
        if (c->priv[idx].valid && atomic_load_explicit(&c->pub[idx].paddr, memory_order_relaxed) == paddr) {
            c->priv[idx].ref = c->priv[idx].is_meta ? 3u : 2u;
            *out_slot = idx;
            return true;
        }
    }
    return false;
}

static bool has_in_bucket(const apfs_cache *c, uint64_t paddr, uint64_t bucket) {
    uint32_t base = (uint32_t)(bucket * APFS_CACHE_WAYS);
    for (uint32_t w = 0; w < APFS_CACHE_WAYS; w++) {
        uint32_t idx = base + w;
        if (c->priv[idx].valid && atomic_load_explicit(&c->pub[idx].paddr, memory_order_relaxed) == paddr) {
            return true;
        }
    }
    return false;
}

static int promote_hit(apfs_cache *c, uint32_t slot, bool verify_cksum) {
    if (verify_cksum) {
        uint8_t *page = c->pages + (size_t)slot * APFS_BLOCK_SIZE;
        if (!c->priv[slot].dirty && !c->priv[slot].has_cksum) {
            if (!apfs_fletcher64_verify(page, APFS_BLOCK_SIZE)) {
                return -EIO;
            }
            c->priv[slot].has_cksum = 1u;
        }
        if (!c->priv[slot].is_meta) {
            if (c->priv[slot].dirty && c->dirty_data_count > 0) {
                c->dirty_data_count--;
            }
            c->priv[slot].is_meta = 1u;
        }
        c->priv[slot].ref = 3u;
    }
    return 0;
}

static void populate_clean_slot(apfs_cache *c, uint32_t slot, uint64_t paddr, const uint8_t *src, bool is_meta) {
    uint8_t *page = c->pages + (size_t)slot * APFS_BLOCK_SIZE;
    begin_seq(c, slot);
    atomic_store_explicit(&c->pub[slot].paddr, paddr, memory_order_relaxed);
    memcpy(page, src, APFS_BLOCK_SIZE);
    c->priv[slot].valid = 1u;
    c->priv[slot].dirty = 0u;
    c->priv[slot].is_meta = is_meta ? 1u : 0u;
    c->priv[slot].ref = is_meta ? 3u : 1u;
    c->priv[slot].has_cksum = is_meta ? 1u : 0u;
    c->priv[slot].xid = 0;
    c->priv[slot].undo_seq = c->undo.seq - 1u;
    apfs_cache_end_write(c, slot, false, is_meta, 0);
}

int apfs_cache_get(apfs_volume *vol, uint64_t paddr, bool verify_cksum, uint8_t **out_page, uint32_t *out_slot) {
    apfs_cache *c = &vol->cache;
    uint64_t bucket = apfs_cache_bucket_index(paddr, c->bucket_count);
    uint32_t slot = 0;

    lock_bucket(c, bucket);
    if (find_in_bucket(c, paddr, bucket, &slot)) {
        int err = promote_hit(c, slot, verify_cksum);
        if (err == 0 && c->read_only && out_slot) {
            c->priv[slot].pin_count++;
        }
        unlock_bucket(c, bucket);
        if (err != 0) {
            return err;
        }
        *out_page = c->pages + (size_t)slot * APFS_BLOCK_SIZE;
        if (out_slot) {
            *out_slot = slot;
        }
        return 0;
    }
    unlock_bucket(c, bucket);

    uint8_t tmp[APFS_BLOCK_SIZE];
    int err = pread_full(c->fd, tmp, APFS_BLOCK_SIZE, (off_t)(paddr * APFS_BLOCK_SIZE));
    if (err != 0) {
        return err;
    }
    if (verify_cksum && !apfs_fletcher64_verify(tmp, APFS_BLOCK_SIZE)) {
        return -EIO;
    }

    for (;;) {
        lock_bucket(c, bucket);
        if (find_in_bucket(c, paddr, bucket, &slot)) {
            err = promote_hit(c, slot, verify_cksum);
            if (err == 0 && c->read_only && out_slot) {
                c->priv[slot].pin_count++;
            }
            unlock_bucket(c, bucket);
            if (err != 0) {
                return err;
            }
            *out_page = c->pages + (size_t)slot * APFS_BLOCK_SIZE;
            if (out_slot) {
                *out_slot = slot;
            }
            return 0;
        }
        err = select_victim(c, bucket, &slot);
        if (err == -ENOMEM && c->read_only) {
            unlock_bucket(c, bucket);
            sched_yield();
            continue;
        }
        if (err != 0) {
            unlock_bucket(c, bucket);
            return err;
        }
        populate_clean_slot(c, slot, paddr, tmp, verify_cksum);
        if (c->read_only && out_slot) {
            c->priv[slot].pin_count++;
        }
        unlock_bucket(c, bucket);
        *out_page = c->pages + (size_t)slot * APFS_BLOCK_SIZE;
        if (out_slot) {
            *out_slot = slot;
        }
        return 0;
    }
}

int apfs_cache_get_data(apfs_volume *vol, uint64_t paddr, uint64_t max_contig_blocks, uint8_t **out_page,
                        uint32_t *out_slot) {
    apfs_cache *c = &vol->cache;
    uint64_t bucket0 = apfs_cache_bucket_index(paddr, c->bucket_count);
    uint32_t slot0 = 0;

    lock_bucket(c, bucket0);
    if (find_in_bucket(c, paddr, bucket0, &slot0)) {
        if (c->read_only && out_slot) {
            c->priv[slot0].pin_count++;
        }
        unlock_bucket(c, bucket0);
        *out_page = c->pages + (size_t)slot0 * APFS_BLOCK_SIZE;
        if (out_slot) {
            *out_slot = slot0;
        }
        return 0;
    }
    unlock_bucket(c, bucket0);

    if (max_contig_blocks <= 1u) {
        return apfs_cache_get(vol, paddr, false, out_page, out_slot);
    }

    if (c->read_only) {
        uint32_t n =
            max_contig_blocks > APFS_CACHE_RO_RA_BLOCKS ? APFS_CACHE_RO_RA_BLOCKS : (uint32_t)max_contig_blocks;
        uint8_t local_ra[APFS_CACHE_RO_RA_BLOCKS * APFS_BLOCK_SIZE];
        int err = pread_full(c->fd, local_ra, (size_t)n * APFS_BLOCK_SIZE, (off_t)(paddr * APFS_BLOCK_SIZE));
        if (err != 0) {
            return err;
        }

        for (;;) {
            lock_bucket(c, bucket0);
            if (!find_in_bucket(c, paddr, bucket0, &slot0)) {
                err = select_victim(c, bucket0, &slot0);
                if (err == -ENOMEM) {
                    unlock_bucket(c, bucket0);
                    sched_yield();
                    continue;
                }
                if (err != 0) {
                    unlock_bucket(c, bucket0);
                    return err;
                }
                populate_clean_slot(c, slot0, paddr, local_ra, false);
            }
            if (out_slot) {
                c->priv[slot0].pin_count++;
            }
            unlock_bucket(c, bucket0);
            break;
        }

        for (uint32_t k = 1u; k < n; k++) {
            uint64_t pk = paddr + k;
            uint64_t bk = apfs_cache_bucket_index(pk, c->bucket_count);
            uint32_t sk = 0;
            lock_bucket(c, bk);
            if (!has_in_bucket(c, pk, bk) && select_victim(c, bk, &sk) == 0) {
                populate_clean_slot(c, sk, pk, local_ra + (size_t)k * APFS_BLOCK_SIZE, false);
            }
            unlock_bucket(c, bk);
        }

        *out_page = c->pages + (size_t)slot0 * APFS_BLOCK_SIZE;
        if (out_slot) {
            *out_slot = slot0;
        }
        return 0;
    }

    uint32_t n = max_contig_blocks > APFS_CACHE_RA_BLOCKS ? APFS_CACHE_RA_BLOCKS : (uint32_t)max_contig_blocks;
    for (uint32_t k = 1u; k < n; k++) {
        uint64_t bk = apfs_cache_bucket_index(paddr + k, c->bucket_count);
        if (has_in_bucket(c, paddr + k, bk)) {
            n = k;
            break;
        }
    }
    if (n <= 1u) {
        return apfs_cache_get(vol, paddr, false, out_page, out_slot);
    }

    if (!c->ra_buf) {
        c->ra_buf = malloc((size_t)APFS_CACHE_RA_BLOCKS * APFS_BLOCK_SIZE);
        if (!c->ra_buf) {
            return apfs_cache_get(vol, paddr, false, out_page, out_slot);
        }
    }
    int err = pread_full(c->fd, c->ra_buf, (size_t)n * APFS_BLOCK_SIZE, (off_t)(paddr * APFS_BLOCK_SIZE));
    if (err != 0) {
        return err;
    }

    err = select_victim(c, bucket0, &slot0);
    if (err != 0) {
        return err;
    }
    populate_clean_slot(c, slot0, paddr, c->ra_buf, false);

    apfs_cache_pin(c, slot0);
    for (uint32_t k = 1u; k < n; k++) {
        uint64_t pk = paddr + k;
        uint64_t bk = apfs_cache_bucket_index(pk, c->bucket_count);
        if (has_in_bucket(c, pk, bk)) {
            continue;
        }
        uint32_t sk = 0;
        if (select_victim(c, bk, &sk) != 0) {
            break;
        }
        populate_clean_slot(c, sk, pk, c->ra_buf + (size_t)k * APFS_BLOCK_SIZE, false);
    }
    apfs_cache_unpin(c, slot0);

    *out_page = c->pages + (size_t)slot0 * APFS_BLOCK_SIZE;
    if (out_slot) {
        *out_slot = slot0;
    }
    return 0;
}

int apfs_cache_alloc_begin(apfs_volume *vol, uint64_t paddr, bool zero_fill, bool is_meta, uint8_t **out_page,
                           uint32_t *out_slot) {
    apfs_cache *c = &vol->cache;
    uint64_t bucket = apfs_cache_bucket_index(paddr, c->bucket_count);
    uint32_t slot = 0;
    if (find_in_bucket(c, paddr, bucket, &slot)) {
        if (c->priv[slot].dirty && c->priv[slot].is_meta != (is_meta ? 1u : 0u)) {
            clear_slot_dirty(c, slot);
        }
    } else {
        int err = select_victim(c, bucket, &slot);
        if (err != 0) {
            return err;
        }
    }

    uint8_t *page = c->pages + (size_t)slot * APFS_BLOCK_SIZE;
    begin_seq(c, slot);
    atomic_store_explicit(&c->pub[slot].paddr, paddr, memory_order_relaxed);
    if (zero_fill) {
        memset(page, 0, APFS_BLOCK_SIZE);
    }
    c->priv[slot].valid = 1u;
    c->priv[slot].is_meta = is_meta ? 1u : 0u;
    c->priv[slot].ref = is_meta ? 3u : 1u;
    c->priv[slot].has_cksum = 0u;
    c->priv[slot].undo_seq = c->undo.seq;

    *out_page = page;
    *out_slot = slot;
    return 0;
}

void apfs_cache_invalidate(apfs_cache *c, uint64_t paddr) {
    uint64_t bucket = apfs_cache_bucket_index(paddr, c->bucket_count);
    uint32_t slot = 0;
    if (!find_in_bucket(c, paddr, bucket, &slot)) {
        return;
    }
    begin_seq(c, slot);
    atomic_store_explicit(&c->pub[slot].paddr, UINT64_MAX, memory_order_relaxed);
    clear_slot_dirty(c, slot);
    c->priv[slot].valid = 0u;
    c->priv[slot].ref = 0u;
    c->priv[slot].has_cksum = 0u;
    c->priv[slot].is_meta = 0u;
    apfs_cache_end_write(c, slot, false, false, 0);
}

void apfs_cache_undo_begin(apfs_cache *c) {
    c->undo.len = 0;
    c->undo.seq++;
    c->undo.active = true;
    c->undo.incomplete = false;
}

void apfs_cache_undo_end(apfs_cache *c) {
    enum { KEPT_PAGES = 128u };

    for (size_t i = KEPT_PAGES; i < c->undo.len; i++) {
        free(c->undo.items[i].page);
        c->undo.items[i].page = nullptr;
    }
    c->undo.len = 0;
    c->undo.active = false;
}

int apfs_cache_undo(apfs_volume *vol) {
    apfs_cache *c = &vol->cache;
    c->undo.active = false;
    if (c->undo.incomplete) {
        return -ENOMEM;
    }
    for (size_t i = c->undo.len; i > 0; i--) {
        const apfs_undo_page *item = &c->undo.items[i - 1u];
        uint8_t *page = nullptr;
        uint32_t slot = 0;
        int err = apfs_cache_alloc_begin(vol, item->paddr, false, item->is_meta, &page, &slot);
        if (err != 0) {
            return err;
        }
        memcpy(page, item->page, APFS_BLOCK_SIZE);
        apfs_cache_end_write(c, slot, true, item->has_cksum, item->xid);
    }
    return 0;
}

int apfs_cache_flush_dirty_data(apfs_cache *c) {
    if (c->dirty_data_count == 0) {
        return 0;
    }
    size_t count = 0;
    for (uint32_t d = 0; d < c->dirty_count; d++) {
        uint32_t slot = c->dirty_slots[d];
        if (!c->priv[slot].valid || !c->priv[slot].dirty || c->priv[slot].is_meta || c->priv[slot].pin_count != 0) {
            continue;
        }
        c->flush_buf[count++] = (apfs_cache_dirty_entry){
            .paddr = atomic_load_explicit(&c->pub[slot].paddr, memory_order_relaxed),
            .slot = slot,
        };
    }
    if (count == 0) {
        return 0;
    }
    if (count > 1u) {
        qsort(c->flush_buf, count, sizeof(*c->flush_buf), cmp_dirty_entry);
    }
    return write_sorted_blocks(c, c->flush_buf, count);
}

int apfs_cache_flush_dirty(apfs_cache *c) {
    if (c->dirty_count == 0) {
        return 0;
    }
    size_t count = 0;
    for (uint32_t d = 0; d < c->dirty_count; d++) {
        uint32_t slot = c->dirty_slots[d];
        if (!c->priv[slot].valid || !c->priv[slot].dirty) {
            continue;
        }
        c->flush_buf[count++] = (apfs_cache_dirty_entry){
            .paddr = atomic_load_explicit(&c->pub[slot].paddr, memory_order_relaxed),
            .slot = slot,
        };
    }
    if (count > 1u) {
        qsort(c->flush_buf, count, sizeof(*c->flush_buf), cmp_dirty_entry);
    }
    return write_sorted_blocks(c, c->flush_buf, count);
}

size_t apfs_cache_shrink(apfs_volume *vol, uint32_t target_clean_slots) {
    apfs_cache *c = &vol->cache;
    uint32_t live = 0;
    for (uint32_t b = 0; b < c->bucket_count; b++) {
        lock_bucket(c, b);
        uint32_t base = b * APFS_CACHE_WAYS;
        for (uint32_t w = 0; w < APFS_CACHE_WAYS; w++) {
            if (c->priv[base + w].valid && !c->priv[base + w].dirty) {
                live++;
            }
        }
        unlock_bucket(c, b);
    }
    size_t freed_bytes = 0;
    uint32_t half_buckets = c->slot_count / 4u;
    for (uint32_t h = 0; h < half_buckets && live > target_clean_slots; h++) {
        uint32_t base = h * 4u;
        uint64_t bucket = h / 2u;
        lock_bucket(c, bucket);
        bool any_blocked = false;
        uint32_t clean_in_group = 0;
        for (uint32_t j = 0; j < 4u; j++) {
            if (c->priv[base + j].pin_count != 0 || c->priv[base + j].dirty) {
                any_blocked = true;
                break;
            }
            if (c->priv[base + j].valid) {
                clean_in_group++;
            }
        }
        if (any_blocked || clean_in_group == 0) {
            unlock_bucket(c, bucket);
            continue;
        }
        for (uint32_t j = 0; j < 4u; j++) {
            uint32_t s = base + j;
            if (!c->priv[s].valid) {
                continue;
            }
            begin_seq(c, s);
            atomic_store_explicit(&c->pub[s].paddr, UINT64_MAX, memory_order_relaxed);
            c->priv[s].valid = 0u;
            c->priv[s].ref = 0u;
            c->priv[s].has_cksum = 0u;
            c->priv[s].is_meta = 0u;
            apfs_cache_end_write(c, s, false, false, 0);
            if (live > 0) {
                live--;
            }
        }
        if (madvise(c->pages + (size_t)base * APFS_BLOCK_SIZE, 4u * APFS_BLOCK_SIZE, MADV_FREE) == 0) {
            freed_bytes += 4u * APFS_BLOCK_SIZE;
        }
        unlock_bucket(c, bucket);
    }
    return freed_bytes;
}
