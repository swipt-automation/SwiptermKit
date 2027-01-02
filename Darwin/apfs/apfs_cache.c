#include "apfs/apfs_internal.h"

#include <errno.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

enum {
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

static inline void mark_slot_dirty(apfs_cache *c, uint32_t slot) {
    if (!c->slots[slot].dirty) {
        c->slots[slot].dirty = 1u;
        c->slots[slot].dirty_pos = c->dirty_count;
        c->dirty_slots[c->dirty_count++] = slot;
    }
}

static inline void clear_slot_dirty(apfs_cache *c, uint32_t slot) {
    if (c->slots[slot].dirty) {
        uint32_t pos = c->slots[slot].dirty_pos;
        uint32_t last = c->dirty_slots[--c->dirty_count];
        if (pos < c->dirty_count) {
            c->dirty_slots[pos] = last;
            c->slots[last].dirty_pos = pos;
        }
        c->slots[slot].dirty = 0u;
    }
}

static inline uint64_t bucket_of(const apfs_cache *c, uint64_t paddr) {
    uint64_t h = (paddr ^ (paddr >> 30)) * 0xbf58476d1ce4e5b9ULL;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebULL;
    return (h ^ (h >> 31)) & (uint64_t)(c->bucket_count - 1u);
}

static inline uint8_t *slot_page(const apfs_cache *c, uint32_t slot) {
    return slot < c->slot_count ? c->pages + (size_t)slot * APFS_BLOCK_SIZE : c->overflow_pages[slot - c->slot_count];
}

int apfs_cache_init(apfs_cache *c, int fd, uint32_t slot_count, bool read_only) {
    memset(c, 0, sizeof(*c));
    if (slot_count < 64u || !is_power_of_two(slot_count)) {
        return -EINVAL;
    }
    c->bucket_count = slot_count / APFS_CACHE_WAYS;
    c->slot_count = slot_count;
    c->read_only = read_only;
    c->fd = fd;
    for (size_t i = 0; i < sizeof(c->bucket_locks) / sizeof(c->bucket_locks[0]); i++) {
        c->bucket_locks[i] = OS_UNFAIR_LOCK_INIT;
    }
    void *pages = nullptr;
    if (posix_memalign(&pages, APFS_PAGE_SIZE, (size_t)slot_count * APFS_BLOCK_SIZE) == 0) {
        c->pages = pages;
    }
    c->slots = calloc(read_only ? slot_count : 2u * (size_t)slot_count, sizeof(*c->slots));
    c->clock_hand = calloc(c->bucket_count, sizeof(*c->clock_hand));
    c->dirty_slots = read_only ? nullptr : malloc((size_t)slot_count * sizeof(*c->dirty_slots));
    c->flush_buf = read_only ? nullptr : malloc((size_t)slot_count * sizeof(*c->flush_buf));
    if (!c->pages || !c->slots || !c->clock_hand || (!read_only && (!c->dirty_slots || !c->flush_buf))) {
        apfs_cache_destroy(c);
        return -ENOMEM;
    }
    return 0;
}

void apfs_cache_destroy(apfs_cache *c) {
    free(c->pages);
    for (uint32_t i = 0; i < c->overflow_count; i++) {
        free(c->overflow_pages[i]);
    }
    free(c->overflow_pages);
    free(c->slots);
    free(c->clock_hand);
    free(c->dirty_slots);
    free(c->flush_buf);
    for (size_t i = 0; i < c->undo.cap; i++) {
        free(c->undo.items[i].page);
    }
    free(c->undo.items);
    memset(c, 0, sizeof(*c));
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
    memcpy(item->page, slot_page(c, slot), APFS_BLOCK_SIZE);
    item->paddr = c->slots[slot].paddr;
    item->xid = c->slots[slot].xid;
    item->has_cksum = c->slots[slot].has_cksum;
    undo->len++;
    c->slots[slot].undo_seq = undo->seq;
}

void apfs_cache_begin_write(apfs_cache *c, uint32_t slot) {
    if (c->undo.active && c->slots[slot].undo_seq != c->undo.seq) {
        undo_capture(c, slot);
    }
}

void apfs_cache_end_write(apfs_cache *c, uint32_t slot, bool mark_dirty, bool has_cksum, uint64_t xid) {
    if (mark_dirty) {
        mark_slot_dirty(c, slot);
    }
    if (has_cksum) {
        c->slots[slot].has_cksum = 1u;
    }
    if (xid != 0) {
        c->slots[slot].xid = xid;
    }
}

void apfs_cache_pin(apfs_cache *c, uint32_t slot) {
    c->slots[slot].pin_count++;
}

void apfs_cache_unpin(apfs_cache *c, uint32_t slot) {
    if (c->slots[slot].pin_count > 0) {
        c->slots[slot].pin_count--;
    }
}

void apfs_cache_release(apfs_cache *c, uint32_t slot) {
    if (!c->read_only) {
        return;
    }
    uint64_t bucket = slot / APFS_CACHE_WAYS;
    os_unfair_lock_lock(&c->bucket_locks[bucket & APFS_CACHE_LOCK_MASK]);
    if (c->slots[slot].pin_count > 0) {
        c->slots[slot].pin_count--;
    }
    os_unfair_lock_unlock(&c->bucket_locks[bucket & APFS_CACHE_LOCK_MASK]);
}

static int cmp_dirty_entry(const void *a, const void *b) {
    uint64_t pa = ((const apfs_cache_dirty_entry *)a)->paddr;
    uint64_t pb = ((const apfs_cache_dirty_entry *)b)->paddr;
    return (pa > pb) - (pa < pb);
}

static int write_run(const apfs_cache *c, const apfs_cache_dirty_entry *list, size_t count) {
    enum { MAX_IOV = 256 };
    struct iovec iov[MAX_IOV];
    for (size_t done = 0; done < count;) {
        int n = 0;
        while (done + (size_t)n < count && n < MAX_IOV) {
            iov[n] = (struct iovec){
                .iov_base = slot_page(c, list[done + (size_t)n].slot),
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

static apfs_cache_dirty_entry prepare_write(apfs_cache *c, uint32_t slot) {
    if (c->slots[slot].has_cksum) {
        uint8_t *page = slot_page(c, slot);
        uint64_t ck = apfs_fletcher64(page, APFS_BLOCK_SIZE);
        memcpy(page, &ck, sizeof(ck));
    }
    return (apfs_cache_dirty_entry){.paddr = c->slots[slot].paddr, .slot = slot};
}

static int flush_single_slot(apfs_cache *c, uint32_t slot) {
    apfs_cache_dirty_entry entry = prepare_write(c, slot);
    int err = write_run(c, &entry, 1u);
    if (err == 0) {
        clear_slot_dirty(c, slot);
    }
    return err;
}

static int select_victim(apfs_cache *c, uint64_t bucket, uint32_t *out_slot) {
    uint32_t base = (uint32_t)(bucket * APFS_CACHE_WAYS);
    for (uint32_t w = 0; w < APFS_CACHE_WAYS; w++) {
        if (!c->slots[base + w].valid) {
            *out_slot = base + w;
            return 0;
        }
    }

    uint32_t hand = c->clock_hand[bucket];
    for (int pass = 0; pass < 4; pass++) {
        for (uint32_t i = 0; i < APFS_CACHE_WAYS; i++) {
            uint32_t w = (hand + i) & (APFS_CACHE_WAYS - 1u);
            uint32_t idx = base + w;
            if (c->slots[idx].pin_count != 0 || c->slots[idx].dirty) {
                continue;
            }
            if (c->slots[idx].ref == 0 || pass >= 3) {
                c->clock_hand[bucket] = (w + 1u) & (APFS_CACHE_WAYS - 1u);
                *out_slot = idx;
                return 0;
            }
            c->slots[idx].ref--;
        }
    }
    if (c->read_only) {
        return -ENOMEM;
    }
    for (uint32_t i = 0; i < APFS_CACHE_WAYS; i++) {
        uint32_t w = (hand + i) & (APFS_CACHE_WAYS - 1u);
        uint32_t idx = base + w;
        if (c->slots[idx].pin_count != 0) {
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
    uint32_t victim = 0;
    for (uint32_t i = 0; i < APFS_CACHE_WAYS; i++) {
        apfs_cache_slot *s = &c->slots[base + i];
        if (!s->sealed) {
            continue;
        }
        if (s->overflow == 0) {
            if (!c->overflow_pages) {
                c->overflow_pages = malloc((size_t)c->slot_count * sizeof(*c->overflow_pages));
                if (!c->overflow_pages) {
                    return -ENOMEM;
                }
            }
            c->overflow_pages[c->overflow_count] = malloc(APFS_BLOCK_SIZE);
            if (!c->overflow_pages[c->overflow_count]) {
                return -ENOMEM;
            }
            s->overflow = c->slot_count + c->overflow_count++;
        }
        const apfs_cache_slot *extra = &c->slots[s->overflow];
        if (extra->pin_count == 0) {
            victim = s->overflow;
            if (!extra->dirty) {
                break;
            }
        }
    }
    if (victim == 0) {
        return -ENOMEM;
    }
    *out_slot = victim;
    return c->slots[victim].dirty ? flush_single_slot(c, victim) : 0;
}

static bool find_in_bucket(apfs_cache *c, uint64_t paddr, uint64_t bucket, uint32_t *out_slot) {
    uint32_t base = (uint32_t)(bucket * APFS_CACHE_WAYS);
    for (uint32_t w = 0; w < APFS_CACHE_WAYS; w++) {
        uint32_t idx = base + w;
        if (c->slots[idx].overflow && c->slots[idx].paddr != paddr) {
            idx = c->slots[idx].overflow;
        }
        if (c->slots[idx].valid && c->slots[idx].paddr == paddr) {
            c->slots[idx].ref = 3u;
            *out_slot = idx;
            return true;
        }
    }
    return false;
}

static int verify_hit(apfs_cache *c, uint32_t slot, bool verify_cksum) {
    if (verify_cksum && !c->slots[slot].dirty && !c->slots[slot].has_cksum) {
        if (!apfs_fletcher64_verify(slot_page(c, slot), APFS_BLOCK_SIZE)) {
            return -EIO;
        }
        c->slots[slot].has_cksum = 1u;
    }
    return 0;
}

static void fill_slot(apfs_cache *c, uint32_t slot, uint64_t paddr, const uint8_t *src, bool has_cksum) {
    memcpy(slot_page(c, slot), src, APFS_BLOCK_SIZE);
    c->slots[slot] = (apfs_cache_slot){
        .paddr = paddr,
        .valid = 1u,
        .ref = 3u,
        .has_cksum = has_cksum ? 1u : 0u,
        .undo_seq = c->undo.seq - 1u,
    };
}

int apfs_cache_get(apfs_volume *vol, uint64_t paddr, bool verify_cksum, uint8_t **out_page, uint32_t *out_slot) {
    apfs_cache *c = &vol->cache;
    uint64_t bucket = bucket_of(c, paddr);
    uint32_t slot = 0;

    lock_bucket(c, bucket);
    if (find_in_bucket(c, paddr, bucket, &slot)) {
        int err = verify_hit(c, slot, verify_cksum);
        if (err == 0 && c->read_only && out_slot) {
            c->slots[slot].pin_count++;
        }
        unlock_bucket(c, bucket);
        if (err != 0) {
            return err;
        }
        *out_page = slot_page(c, slot);
        if (out_slot) {
            *out_slot = slot;
        }
        return 0;
    }
    unlock_bucket(c, bucket);

    uint8_t tmp[APFS_BLOCK_SIZE];
    int err = apfs_image_read(c->fd, tmp, APFS_BLOCK_SIZE, paddr * APFS_BLOCK_SIZE);
    if (err != 0) {
        return err;
    }
    if (verify_cksum && !apfs_fletcher64_verify(tmp, APFS_BLOCK_SIZE)) {
        return -EIO;
    }

    for (;;) {
        lock_bucket(c, bucket);
        if (find_in_bucket(c, paddr, bucket, &slot)) {
            err = verify_hit(c, slot, verify_cksum);
            if (err == 0 && c->read_only && out_slot) {
                c->slots[slot].pin_count++;
            }
            unlock_bucket(c, bucket);
            if (err != 0) {
                return err;
            }
            *out_page = slot_page(c, slot);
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
            return err == -ENOSPC && vol->op.active ? apfs_op_host_full(vol, 1u) : err;
        }
        fill_slot(c, slot, paddr, tmp, verify_cksum);
        if (c->read_only && out_slot) {
            c->slots[slot].pin_count++;
        }
        unlock_bucket(c, bucket);
        *out_page = slot_page(c, slot);
        if (out_slot) {
            *out_slot = slot;
        }
        return 0;
    }
}

int apfs_cache_alloc_begin(apfs_volume *vol, uint64_t paddr, bool zero_fill, uint8_t **out_page, uint32_t *out_slot) {
    apfs_cache *c = &vol->cache;
    uint64_t bucket = bucket_of(c, paddr);
    uint32_t slot = 0;
    if (!find_in_bucket(c, paddr, bucket, &slot)) {
        int err = select_victim(c, bucket, &slot);
        if (err != 0) {
            return err == -ENOSPC && vol->op.active ? apfs_op_host_full(vol, 1u) : err;
        }
    }

    uint8_t *page = slot_page(c, slot);
    if (zero_fill) {
        memset(page, 0, APFS_BLOCK_SIZE);
    }
    c->slots[slot].paddr = paddr;
    c->slots[slot].valid = 1u;
    c->slots[slot].ref = 3u;
    c->slots[slot].has_cksum = 0u;
    c->slots[slot].undo_seq = c->undo.seq;

    *out_page = page;
    *out_slot = slot;
    return 0;
}

static void clear_slot(apfs_cache *c, uint32_t slot) {
    c->slots[slot].valid = 0u;
    c->slots[slot].ref = 0u;
    c->slots[slot].has_cksum = 0u;
}

void apfs_cache_invalidate(apfs_cache *c, uint64_t paddr) {
    uint32_t slot = 0;
    if (find_in_bucket(c, paddr, bucket_of(c, paddr), &slot)) {
        clear_slot_dirty(c, slot);
        clear_slot(c, slot);
    }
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
        int err = apfs_cache_alloc_begin(vol, item->paddr, false, &page, &slot);
        if (err != 0) {
            return err;
        }
        memcpy(page, item->page, APFS_BLOCK_SIZE);
        apfs_cache_end_write(c, slot, true, item->has_cksum, item->xid);
    }
    return 0;
}

void apfs_cache_seal(apfs_cache *c) {
    for (uint32_t i = 0; i < c->dirty_count; i++) {
        uint32_t slot = c->dirty_slots[i];
        c->flush_buf[i] = prepare_write(c, slot);
        c->slots[slot].dirty = 0;
        c->slots[slot].sealed = 1;
        apfs_cache_pin(c, slot);
    }
    c->sealed_count = c->dirty_count;
    c->dirty_count = 0;
}

int apfs_cache_write_sealed(const apfs_cache *c) {
    apfs_cache_dirty_entry *list = c->flush_buf;
    uint32_t count = c->sealed_count;
    if (count > 1u) {
        qsort(list, count, sizeof(*list), cmp_dirty_entry);
    }
    for (uint32_t start = 0; start < count;) {
        uint32_t end = start + 1u;
        while (end < count && list[end].paddr == list[end - 1u].paddr + 1u) {
            end++;
        }
        int err = write_run(c, list + start, end - start);
        if (err != 0) {
            return err;
        }
        start = end;
    }
    return 0;
}

void apfs_cache_release_sealed(apfs_cache *c) {
    for (uint32_t i = 0; i < c->sealed_count; i++) {
        uint32_t slot = c->flush_buf[i].slot;
        apfs_cache_slot *s = &c->slots[slot];
        apfs_cache_unpin(c, slot);
        s->sealed = 0;
        uint32_t extra = s->overflow;
        if (extra != 0) {
            s->overflow = 0;
            if (c->slots[extra].valid) {
                memcpy(slot_page(c, slot), slot_page(c, extra), APFS_BLOCK_SIZE);
                *s = c->slots[extra];
                if (s->dirty) {
                    c->dirty_slots[s->dirty_pos] = slot;
                }
            }
            free(slot_page(c, extra));
            c->slots[extra] = (apfs_cache_slot){};
        }
    }
    c->sealed_count = 0;
    c->overflow_count = 0;
}

size_t apfs_cache_shrink(apfs_volume *vol, uint32_t target_clean_slots) {
    apfs_cache *c = &vol->cache;
    uint32_t live = 0;
    for (uint32_t b = 0; b < c->bucket_count; b++) {
        lock_bucket(c, b);
        uint32_t base = b * APFS_CACHE_WAYS;
        for (uint32_t w = 0; w < APFS_CACHE_WAYS; w++) {
            if (c->slots[base + w].valid && !c->slots[base + w].dirty) {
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
            if (c->slots[base + j].pin_count != 0 || c->slots[base + j].dirty) {
                any_blocked = true;
                break;
            }
            if (c->slots[base + j].valid) {
                clean_in_group++;
            }
        }
        if (any_blocked || clean_in_group == 0) {
            unlock_bucket(c, bucket);
            continue;
        }
        for (uint32_t j = 0; j < 4u; j++) {
            uint32_t s = base + j;
            if (!c->slots[s].valid) {
                continue;
            }
            clear_slot(c, s);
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
