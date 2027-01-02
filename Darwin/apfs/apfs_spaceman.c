#include "apfs/apfs_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static int sfq_push(apfs_sfq_list *q, uint64_t xid, uint64_t paddr, uint64_t count) {
    if (count == 0) {
        return 0;
    }
    if (q->len > 0) {
        apfs_sfq_entry *last = &q->items[q->len - 1u];
        if (last->xid == xid && last->paddr + last->count == paddr) {
            last->count += count;
            return 0;
        }
    }
    if (q->len == q->cap) {
        size_t ncap = q->cap ? q->cap * 2u : 64u;
        apfs_sfq_entry *ni = realloc(q->items, ncap * sizeof(*ni));
        if (!ni) {
            return -ENOMEM;
        }
        q->items = ni;
        q->cap = ncap;
    }
    q->items[q->len++] = (apfs_sfq_entry){
        .xid = xid,
        .paddr = paddr,
        .count = count,
    };
    return 0;
}

static void sfq_free_list(apfs_sfq_list *q) {
    free(q->items);
    memset(q, 0, sizeof(*q));
}

static int cmp_sfq_entry(const void *a, const void *b) {
    const apfs_sfq_entry *ia = (const apfs_sfq_entry *)a;
    const apfs_sfq_entry *ib = (const apfs_sfq_entry *)b;
    if (ia->xid != ib->xid) {
        return ia->xid < ib->xid ? -1 : 1;
    }
    if (ia->paddr != ib->paddr) {
        return ia->paddr < ib->paddr ? -1 : 1;
    }
    return 0;
}

static void sfq_sort_and_coalesce(apfs_sfq_list *q) {
    if (q->len <= 1u) {
        return;
    }
    qsort(q->items, q->len, sizeof(*q->items), cmp_sfq_entry);
    size_t out = 0;
    for (size_t i = 0; i < q->len; i++) {
        if (out > 0 && q->items[i].xid == q->items[out - 1u].xid &&
            q->items[out - 1u].paddr + q->items[out - 1u].count == q->items[i].paddr) {
            q->items[out - 1u].count += q->items[i].count;
        } else {
            q->items[out++] = q->items[i];
        }
    }
    q->len = out;
}

static int load_sfq_node(apfs_volume *vol, uint64_t paddr, const apfs_mapping_list *mappings, apfs_sfq_list *out) {
    uint8_t *page = nullptr;
    uint32_t slot = 0;
    int err = apfs_cache_get(vol, paddr, true, &page, &slot);
    if (err != 0) {
        return err;
    }
    apfs_cache_pin(&vol->cache, slot);
    const apfs_btree_node_phys_t *node = (const apfs_btree_node_phys_t *)page;
    bool is_leaf = (node->btn_flags & APFS_BTNODE_LEAF) != 0;
    const uint8_t *toc = page + sizeof(apfs_btree_node_phys_t) + node->btn_table_space.off;
    const uint8_t *keys = toc + node->btn_table_space.len;
    const uint8_t *vals_end = page + APFS_BLOCK_SIZE;
    if ((node->btn_flags & APFS_BTNODE_ROOT) != 0) {
        vals_end -= sizeof(apfs_btree_info_t);
    }
    for (uint32_t i = 0; err == 0 && i < node->btn_nkeys; i++) {
        apfs_kvoff_t kv;
        memcpy(&kv, toc + i * sizeof(kv), sizeof(kv));
        // A single block has no value.
        uint64_t val = 1u;
        if (kv.v != APFS_BTOFFSET_INVALID) {
            memcpy(&val, vals_end - kv.v, sizeof(val));
        }
        if (is_leaf) {
            apfs_sfq_key_t key;
            memcpy(&key, keys + kv.k, sizeof(key));
            err = sfq_push(out, key.sfqk_xid, (uint64_t)key.sfqk_paddr, val);
        } else {
            uint64_t child_paddr = apfs_mapping_find(mappings, val);
            err = child_paddr != 0 ? load_sfq_node(vol, child_paddr, mappings, out) : -EIO;
        }
    }
    apfs_cache_unpin(&vol->cache, slot);
    return err;
}

int apfs_mapping_add(apfs_mapping_list *list, const apfs_checkpoint_mapping_t *mapping) {
    if (list->len == list->cap) {
        size_t cap = list->cap ? list->cap * 2u : 64u;
        apfs_checkpoint_mapping_t *items = realloc(list->items, cap * sizeof(*items));
        if (!items) {
            return -ENOMEM;
        }
        list->items = items;
        list->cap = cap;
    }
    list->items[list->len++] = *mapping;
    return 0;
}

uint64_t apfs_mapping_find(const apfs_mapping_list *list, uint64_t oid) {
    for (size_t i = 0; i < list->len; i++) {
        if (list->items[i].cpm_oid == oid) {
            return list->items[i].cpm_paddr;
        }
    }
    return 0;
}

// Apple spaceman_sanity_check requires exact sfq_tree_node_limit values derived from
// 142 entries per 4 KiB SFQ leaf node (a B-tree jumps from 1 node to >= 3 nodes).
uint16_t apfs_sfq_ip_node_limit(uint32_t ip_block_count) {
    uint32_t limit = (ip_block_count + 1135u) / 1136u;
    return (uint16_t)(limit == 2u ? 3u : limit);
}

uint16_t apfs_sfq_main_node_limit(uint64_t total_blocks) {
    if (total_blocks >= 1048576u) {
        return 512u;
    }
    if (total_blocks >= 262144u) {
        return (uint16_t)((total_blocks + 2271u) / 2272u);
    }
    if (total_blocks > 4096u) {
        uint16_t limit = (uint16_t)((total_blocks + 4543u) / 4544u);
        return limit < 3u ? 3u : limit;
    }
    return 1u;
}

static int ensure_chunk_bitmap(apfs_volume *vol, uint32_t chunk_idx) {
    apfs_spaceman_state *sm = &vol->sm;
    if (sm->chunk_bitmaps[chunk_idx]) {
        return 0;
    }
    uint8_t *bm = calloc(1u, APFS_BLOCK_SIZE);
    if (!bm) {
        return -ENOMEM;
    }
    if (sm->chunks[chunk_idx].ci_bitmap_addr != 0) {
        uint8_t *page = nullptr;
        int err = apfs_cache_get(vol, sm->chunks[chunk_idx].ci_bitmap_addr, false, &page, nullptr);
        if (err != 0) {
            free(bm);
            return err;
        }
        memcpy(bm, page, APFS_BLOCK_SIZE);
    }
    sm->chunk_bitmaps[chunk_idx] = bm;
    return 0;
}

static inline bool bit_get(const uint8_t *bm, uint32_t bit) {
    return ((bm[bit >> 3] >> (bit & 7u)) & 1u) != 0;
}

static inline void bit_set(uint8_t *bm, uint32_t bit) {
    bm[bit >> 3] |= (uint8_t)(1u << (bit & 7u));
}

static inline void bit_clear(uint8_t *bm, uint32_t bit) {
    bm[bit >> 3] &= (uint8_t)~(1u << (bit & 7u));
}

enum {
    SFQ_NODE_ENTRIES = 136u,
    RESERVE_MIN_BLOCKS = 256u,
    RESERVE_MAX_BLOCKS = 8192u,
    HOST_RESERVE_BLOCKS = 16384u,
    HOST_CREDIT_BLOCKS = 32768u,
};

static void set_limits(apfs_volume *vol) {
    apfs_spaceman_state *sm = &vol->sm;
    uint64_t reserve = vol->limit_blocks / 32u;
    if (reserve < RESERVE_MIN_BLOCKS) {
        reserve = RESERVE_MIN_BLOCKS;
    } else if (reserve > RESERVE_MAX_BLOCKS) {
        reserve = RESERVE_MAX_BLOCKS;
    }
    sm->reserve = reserve;
    // The last three checkpoints have to fit in the checkpoint area, each with what two transactions freed.
    sm->sfq_tx_limit = (size_t)(vol->nx.nx_xp_data_blocks / 8u) * SFQ_NODE_ENTRIES;
}

int apfs_sm_load(apfs_volume *vol, uint64_t sm_paddr, const apfs_mapping_list *mappings) {
    apfs_spaceman_state *sm = &vol->sm;
    memset(sm, 0, sizeof(*sm));

    uint8_t *page = nullptr;
    uint32_t slot = 0;
    int err = apfs_cache_get(vol, sm_paddr, !vol->read_only, &page, &slot);
    if (err != 0) {
        return err;
    }
    uint8_t sm_copy[APFS_BLOCK_SIZE];
    memcpy(sm_copy, page, APFS_BLOCK_SIZE);
    apfs_cache_release(&vol->cache, slot);

    const apfs_spaceman_phys_t *phys = (const apfs_spaceman_phys_t *)sm_copy;
    if ((phys->sm_o.o_type & APFS_OBJ_TYPE_MASK) != APFS_OBJECT_TYPE_SPACEMAN) {
        return -EIO;
    }
    if (phys->sm_block_size != APFS_BLOCK_SIZE || phys->sm_blocks_per_chunk != APFS_BLOCKS_PER_CHUNK) {
        return -ENOTSUP;
    }

    const apfs_spaceman_device_t *dev = &phys->sm_dev[APFS_SD_MAIN];
    sm->total_blocks = dev->dev_block_count;
    sm->free_blocks = dev->dev_free_count;
    if (vol->read_only) {
        return 0;
    }
    sm->chunk_count = (uint32_t)dev->dev_chunk_count;
    sm->cib_count = dev->dev_cib_count;
    sm->ip_block_count = (uint32_t)phys->sm_ip_block_count;
    sm->ip_bm_size_in_blocks = phys->sm_ip_bm_size_in_blocks;
    sm->ip_bm_block_count = phys->sm_ip_bm_block_count;
    sm->ip_bm_base = (uint64_t)phys->sm_ip_bm_base;
    sm->ip_base = (uint64_t)phys->sm_ip_base;
    sm->ip_bm_free_head = phys->sm_ip_bm_free_head;
    sm->ip_bm_free_tail = phys->sm_ip_bm_free_tail;
    sm->sfq_ip_oid = phys->sm_fq[APFS_SFQ_IP].sfq_tree_oid;
    sm->sfq_main_oid = phys->sm_fq[APFS_SFQ_MAIN].sfq_tree_oid;
    sm->sfq_ip_limit = phys->sm_fq[APFS_SFQ_IP].sfq_tree_node_limit;
    sm->sfq_main_limit = phys->sm_fq[APFS_SFQ_MAIN].sfq_tree_node_limit;

    if (sm->ip_bm_size_in_blocks != 1u || sm->ip_bm_block_count == 0 || sm->ip_bm_block_count > APFS_IP_BM_TX_MULT) {
        return -ENOTSUP;
    }
    if (phys->sm_ip_bm_xid_offset > APFS_BLOCK_SIZE - sizeof(uint64_t) ||
        phys->sm_ip_bitmap_offset > APFS_BLOCK_SIZE - sizeof(uint16_t) ||
        phys->sm_ip_bm_free_next_offset > APFS_BLOCK_SIZE - sm->ip_bm_block_count * sizeof(uint16_t)) {
        return -EIO;
    }
    uint32_t main_addr_off =
        (uint32_t)sizeof(apfs_spaceman_phys_t) + 16u + sm->ip_bm_block_count * (uint32_t)sizeof(uint16_t);
    uint32_t max_inline_cibs = (APFS_BLOCK_SIZE - main_addr_off) / (uint32_t)sizeof(uint64_t);
    if (sm->cib_count > max_inline_cibs) {
        return -ENOTSUP;
    }

    memcpy(&sm->ip_bm_xid, sm_copy + phys->sm_ip_bm_xid_offset, sizeof(uint64_t));
    memcpy(&sm->ip_bm_index, sm_copy + phys->sm_ip_bitmap_offset, sizeof(uint16_t));
    memcpy(sm->ip_bm_free_next, sm_copy + phys->sm_ip_bm_free_next_offset, sm->ip_bm_block_count * sizeof(uint16_t));
    if (sm->ip_bm_index >= sm->ip_bm_block_count) {
        return -EIO;
    }

    sm->ip_bitmap = calloc(1u, APFS_BLOCK_SIZE);
    sm->cib_paddrs = calloc(sm->cib_count, sizeof(*sm->cib_paddrs));
    sm->cib_dirty = calloc(sm->cib_count, sizeof(*sm->cib_dirty));
    sm->cib_xids = calloc(sm->cib_count, sizeof(*sm->cib_xids));
    sm->chunks = calloc(sm->chunk_count, sizeof(*sm->chunks));
    sm->chunk_bitmaps = calloc(sm->chunk_count, sizeof(*sm->chunk_bitmaps));
    sm->chunk_bm_dirty = calloc(sm->chunk_count, sizeof(*sm->chunk_bm_dirty));
    sm->chunk_bm_xids = calloc(sm->chunk_count, sizeof(*sm->chunk_bm_xids));
    sm->chunk_punch_lo = malloc(sm->chunk_count * sizeof(*sm->chunk_punch_lo));
    sm->chunk_punch_hi = calloc(sm->chunk_count, sizeof(*sm->chunk_punch_hi));
    sm->chunk_tx_data = calloc(sm->chunk_count, sizeof(*sm->chunk_tx_data));
    if (!sm->ip_bitmap || !sm->cib_paddrs || !sm->cib_dirty || !sm->cib_xids || !sm->chunks || !sm->chunk_bitmaps ||
        !sm->chunk_bm_dirty || !sm->chunk_bm_xids || !sm->chunk_punch_lo || !sm->chunk_punch_hi || !sm->chunk_tx_data) {
        apfs_sm_destroy(vol);
        return -ENOMEM;
    }
    for (uint32_t i = 0; i < sm->chunk_count; i++) {
        sm->chunk_punch_lo[i] = UINT32_MAX;
    }

    uint8_t *ipbm_page = nullptr;
    err = apfs_cache_get(vol, sm->ip_bm_base + sm->ip_bm_index, false, &ipbm_page, nullptr);
    if (err != 0) {
        apfs_sm_destroy(vol);
        return err;
    }
    memcpy(sm->ip_bitmap, ipbm_page, APFS_BLOCK_SIZE);

    if (dev->dev_cab_count == 0) {
        for (uint32_t i = 0; i < sm->cib_count; i++) {
            memcpy(&sm->cib_paddrs[i], sm_copy + dev->dev_addr_offset + i * sizeof(uint64_t), sizeof(uint64_t));
        }
    } else {
        uint32_t cib_out = 0;
        for (uint32_t cab_i = 0; cab_i < dev->dev_cab_count && cib_out < sm->cib_count; cab_i++) {
            uint64_t cab_paddr = 0;
            memcpy(&cab_paddr, sm_copy + dev->dev_addr_offset + cab_i * sizeof(uint64_t), sizeof(uint64_t));
            uint8_t *cab_page = nullptr;
            err = apfs_cache_get(vol, cab_paddr, true, &cab_page, nullptr);
            if (err != 0) {
                apfs_sm_destroy(vol);
                return err;
            }
            const apfs_cib_addr_block_t *cab = (const apfs_cib_addr_block_t *)cab_page;
            for (uint32_t j = 0; j < cab->cab_cib_count && cib_out < sm->cib_count; j++) {
                sm->cib_paddrs[cib_out++] = cab->cab_cib_addr[j];
            }
        }
    }

    uint32_t chunk_out = 0;
    for (uint32_t i = 0; i < sm->cib_count; i++) {
        uint8_t *cib_page = nullptr;
        err = apfs_cache_get(vol, sm->cib_paddrs[i], true, &cib_page, nullptr);
        if (err != 0) {
            apfs_sm_destroy(vol);
            return err;
        }
        const apfs_chunk_info_block_t *cib = (const apfs_chunk_info_block_t *)cib_page;
        sm->cib_xids[i] = cib->cib_o.o_xid;
        for (uint32_t j = 0; j < cib->cib_chunk_info_count && chunk_out < sm->chunk_count; j++) {
            sm->chunks[chunk_out] = cib->cib_chunk_info[j];
            sm->chunk_bm_xids[chunk_out] = cib->cib_chunk_info[j].ci_xid;
            chunk_out++;
        }
    }

    const struct {
        uint64_t oid;
        apfs_sfq_list *list;
    } queues[] = {{sm->sfq_ip_oid, &sm->sfq_ip}, {sm->sfq_main_oid, &sm->sfq_main}};

    for (size_t i = 0; i < sizeof(queues) / sizeof(queues[0]); i++) {
        uint64_t paddr = apfs_mapping_find(mappings, queues[i].oid);
        err = paddr != 0 ? load_sfq_node(vol, paddr, mappings, queues[i].list) : 0;
        if (err != 0) {
            apfs_sm_destroy(vol);
            return err;
        }
    }
    for (size_t i = 0; i < sm->sfq_main.len; i++) {
        const apfs_sfq_entry *e = &sm->sfq_main.items[i];
        if (e->paddr >= sm->total_blocks || e->count > sm->total_blocks - e->paddr) {
            apfs_sm_destroy(vol);
            return -EIO;
        }
        sm->sfq_main_blocks += e->count;
    }
    sm->sfq_main_committed = sm->sfq_main.len;
    set_limits(vol);

    sm->meta_cursor_chunk = 0;
    sm->meta_cursor_bit = 0;
    sm->data_cursor_chunk = sm->chunk_count > 1u ? 1u : 0u;
    sm->data_cursor_bit = 0;
    sm->ip_cursor_bit = 0;
    return 0;
}

void apfs_sm_destroy(apfs_volume *vol) {
    apfs_spaceman_state *sm = &vol->sm;
    if (sm->chunk_bitmaps) {
        for (uint32_t i = 0; i < sm->chunk_count; i++) {
            free(sm->chunk_bitmaps[i]);
        }
    }
    if (sm->chunk_tx_data) {
        for (uint32_t i = 0; i < sm->chunk_count; i++) {
            free(sm->chunk_tx_data[i]);
        }
    }
    free(sm->ip_bitmap);
    free(sm->cib_paddrs);
    free(sm->cib_dirty);
    free(sm->cib_xids);
    free(sm->chunks);
    free(sm->chunk_bitmaps);
    free(sm->chunk_bm_dirty);
    free(sm->chunk_bm_xids);
    free(sm->chunk_punch_lo);
    free(sm->chunk_punch_hi);
    free(sm->chunk_tx_data);
    sfq_free_list(&sm->sfq_ip);
    sfq_free_list(&sm->sfq_main);
    free(sm->pins);
    memset(sm, 0, sizeof(*sm));
}

// Finds free blocks in a row, up to `wanted` of them. For APFS_ANYWHERE that is what comes first. Otherwise they start
// at `place` in a page and do not leave a part of a page to others, unless that is all that is wanted.
static bool find_run_in_chunk(const uint8_t *bm, uint32_t blk_count, uint32_t start_bit, uint64_t wanted,
                              apfs_block_place place, uint32_t *out_bit, uint64_t *out_len) {
    uint64_t starts_mask = UINT64_MAX;
    uint32_t needed = 1;
    if (place != APFS_ANYWHERE) {
        starts_mask = 0x1111111111111111ULL << place;
        needed = APFS_PAGE_BLOCKS - place;
        if (wanted < needed) {
            needed = (uint32_t)wanted;
        }
    }
    for (uint32_t base = start_bit & ~63u; base < blk_count; base += 64u) {
        uint64_t used = 0;
        memcpy(&used, bm + (base >> 3), sizeof(used));
        uint64_t starts = starts_mask;
        for (uint32_t i = 0; i < needed; i++) {
            starts &= ~(used >> i);
        }
        if (start_bit > base) {
            starts &= UINT64_MAX << (start_bit - base);
        }
        if (starts == 0) {
            continue;
        }
        const uint32_t start = base + (uint32_t)__builtin_ctzll(starts);
        if (start + needed > blk_count) {
            return false;
        }
        uint32_t b = start + needed;
        while (b < blk_count && b - start < wanted) {
            if ((b & 63u) == 0 && b + 64u <= blk_count && wanted - (b - start) >= 64u) {
                uint64_t word = 0;
                memcpy(&word, bm + (b >> 3), sizeof(word));
                if (word == 0) {
                    b += 64u;
                    continue;
                }
            }
            if (bit_get(bm, b)) {
                break;
            }
            b++;
        }
        if (place != APFS_ANYWHERE && b - start < wanted) {
            b &= ~(APFS_PAGE_BLOCKS - 1u);
        }
        *out_bit = start;
        *out_len = b - start;
        return true;
    }
    return false;
}

static void punch_later(apfs_spaceman_state *sm, uint32_t c, uint32_t bit, uint32_t count) {
    if (bit < sm->chunk_punch_lo[c]) {
        sm->chunk_punch_lo[c] = bit;
    }
    if (bit + count > sm->chunk_punch_hi[c]) {
        sm->chunk_punch_hi[c] = bit + count;
    }
}

static int take_run(apfs_volume *vol, uint32_t c, uint32_t bit, uint64_t len, bool is_data) {
    apfs_spaceman_state *sm = &vol->sm;
    if (is_data && !sm->chunk_tx_data[c]) {
        sm->chunk_tx_data[c] = calloc(1u, APFS_BLOCK_SIZE);
        if (!sm->chunk_tx_data[c]) {
            return -ENOMEM;
        }
    }
    int err = apfs_op_add_alloc(vol, sm->chunks[c].ci_addr + bit, len);
    if (err != 0) {
        return err;
    }
    for (uint64_t i = 0; i < len; i++) {
        bit_set(sm->chunk_bitmaps[c], bit + (uint32_t)i);
        if (is_data) {
            bit_set(sm->chunk_tx_data[c], bit + (uint32_t)i);
        }
    }
    sm->chunks[c].ci_free_count -= (uint32_t)len;
    sm->chunk_bm_dirty[c] = true;
    sm->cib_dirty[c / APFS_CHUNKS_PER_CIB] = true;
    sm->free_blocks -= len;
    if (is_data) {
        const uint32_t next_bit = bit + (uint32_t)len;
        sm->data_cursor_chunk = c;
        sm->data_cursor_bit = next_bit < sm->chunks[c].ci_block_count ? next_bit : 0u;
    }
    return 0;
}

static int alloc_from_chunk(apfs_volume *vol, uint32_t c, uint32_t start_bit, uint64_t wanted, apfs_block_place place,
                            bool is_data, uint64_t *out_paddr, uint64_t *out_count) {
    apfs_spaceman_state *sm = &vol->sm;
    if (sm->chunks[c].ci_free_count == 0) {
        return -ENOSPC;
    }
    int err = ensure_chunk_bitmap(vol, c);
    if (err != 0) {
        return err;
    }
    uint32_t bit = 0;
    uint64_t len = 0;
    if (!find_run_in_chunk(sm->chunk_bitmaps[c], sm->chunks[c].ci_block_count, start_bit, wanted, place, &bit, &len)) {
        if (start_bit == 0 ||
            !find_run_in_chunk(sm->chunk_bitmaps[c], sm->chunks[c].ci_block_count, 0, wanted, place, &bit, &len)) {
            return -ENOSPC;
        }
    }
    err = take_run(vol, c, bit, len, is_data);
    if (err != 0) {
        return err;
    }
    *out_paddr = sm->chunks[c].ci_addr + bit;
    *out_count = len;
    return 0;
}

int apfs_sm_alloc_meta(apfs_volume *vol, uint64_t *out_paddr) {
    apfs_spaceman_state *sm = &vol->sm;
    if (sm->free_blocks > (vol->op.uses_reserve ? 0u : sm->reserve / 2u)) {
        for (uint32_t pass = 0; pass < sm->chunk_count; pass++) {
            uint32_t c = (sm->meta_cursor_chunk + pass) % sm->chunk_count;
            uint32_t start_bit = (pass == 0) ? sm->meta_cursor_bit : 0u;
            uint64_t count = 0;
            int err = alloc_from_chunk(vol, c, start_bit, 1u, APFS_ANYWHERE, false, out_paddr, &count);
            if (err == 0) {
                sm->meta_cursor_chunk = c;
                uint32_t next_bit = (uint32_t)(*out_paddr - sm->chunks[c].ci_addr + 1u);
                sm->meta_cursor_bit = next_bit < sm->chunks[c].ci_block_count ? next_bit : 0u;
                return 0;
            }
            if (err != -ENOSPC) {
                return err;
            }
        }
    }
    vol->op.shortage = APFS_SHORTAGE_IMAGE;
    return -ENOSPC;
}

// The image is sparse, so the host can run out of space too. Finding out here is what keeps commits from failing.
static bool host_has_space(apfs_volume *vol, uint64_t blocks) {
    if (vol->host_credit < blocks) {
        struct statfs host;
        if (fstatfs(vol->fd, &host) != 0) {
            return true;
        }
        uint64_t available = host.f_bavail * host.f_bsize / APFS_BLOCK_SIZE;
        uint64_t claimed = (uint64_t)HOST_RESERVE_BLOCKS + vol->cache.dirty_count + blocks;
        if (available < claimed) {
            return false;
        }
        uint64_t spare = (available - claimed) / 2u;
        vol->host_credit = blocks + (spare < HOST_CREDIT_BLOCKS ? spare : HOST_CREDIT_BLOCKS);
    }
    vol->host_credit -= blocks;
    return true;
}

static int limit_data(apfs_volume *vol, uint64_t *io_wanted) {
    const apfs_spaceman_state *sm = &vol->sm;
    const uint64_t floor = vol->op.uses_reserve ? 0u : sm->reserve;
    const uint64_t available = sm->free_blocks > floor ? sm->free_blocks - floor : 0u;
    if (*io_wanted > available) {
        if (available < APFS_PAGE_BLOCKS) {
            vol->op.shortage = APFS_SHORTAGE_IMAGE;
            return -ENOSPC;
        }
        *io_wanted = available;
    }
    if (!vol->op.uses_reserve && !host_has_space(vol, *io_wanted)) {
        vol->op.shortage = APFS_SHORTAGE_HOST;
        return -ENOSPC;
    }
    return 0;
}

int apfs_sm_alloc_data(apfs_volume *vol, uint64_t wanted_blocks, apfs_block_place place, uint64_t *out_paddr,
                       uint64_t *out_count) {
    apfs_spaceman_state *sm = &vol->sm;
    int err = limit_data(vol, &wanted_blocks);
    if (err != 0) {
        return err;
    }
    uint32_t first_data = sm->chunk_count > 1u ? 1u : 0u;
    for (uint32_t i = 0; i <= sm->chunk_count; i++) {
        uint32_t c = i == 0 ? sm->data_cursor_chunk : (first_data + i - 1u) % sm->chunk_count;
        uint32_t start_bit = i == 0 ? sm->data_cursor_bit : 0u;
        err = alloc_from_chunk(vol, c, start_bit, wanted_blocks, place, true, out_paddr, out_count);
        if (err != -ENOSPC) {
            return err;
        }
    }
    vol->op.shortage = APFS_SHORTAGE_IMAGE;
    return -ENOSPC;
}

int apfs_sm_extend_data(apfs_volume *vol, uint64_t paddr, uint64_t wanted_blocks, uint64_t *out_count) {
    *out_count = 0;
    apfs_spaceman_state *sm = &vol->sm;
    if (paddr >= sm->total_blocks) {
        return 0;
    }
    int err = limit_data(vol, &wanted_blocks);
    if (err != 0) {
        return err;
    }
    const uint32_t c = (uint32_t)(paddr / APFS_BLOCKS_PER_CHUNK);
    const uint32_t start = (uint32_t)(paddr % APFS_BLOCKS_PER_CHUNK);
    err = ensure_chunk_bitmap(vol, c);
    uint32_t bit = 0;
    uint64_t len = 0;
    if (err != 0 || bit_get(sm->chunk_bitmaps[c], start) ||
        !find_run_in_chunk(sm->chunk_bitmaps[c], sm->chunks[c].ci_block_count, start, wanted_blocks,
                           (apfs_block_place)(start % APFS_PAGE_BLOCKS), &bit, &len) ||
        bit != start) {
        return err;
    }
    err = take_run(vol, c, bit, len, true);
    if (err == 0) {
        *out_count = len;
    }
    return err;
}

void apfs_sm_undo_alloc(apfs_volume *vol, uint64_t paddr, uint64_t count) {
    apfs_spaceman_state *sm = &vol->sm;
    uint32_t c = (uint32_t)(paddr / APFS_BLOCKS_PER_CHUNK);
    uint32_t bit = (uint32_t)(paddr % APFS_BLOCKS_PER_CHUNK);
    for (uint32_t i = 0; i < count; i++) {
        apfs_cache_invalidate(&vol->cache, paddr + i);
        bit_clear(sm->chunk_bitmaps[c], bit + i);
        if (sm->chunk_tx_data[c]) {
            bit_clear(sm->chunk_tx_data[c], bit + i);
        }
    }
    sm->chunks[c].ci_free_count += (uint32_t)count;
    sm->free_blocks += count;
    punch_later(sm, c, bit, (uint32_t)count);
}

uint64_t apfs_sm_tx_data_run(const apfs_volume *vol, uint64_t paddr, uint64_t count, bool *out_is_new) {
    const apfs_spaceman_state *sm = &vol->sm;
    if (!sm->chunk_tx_data) {
        *out_is_new = false;
        return count;
    }
    const uint8_t *bm = sm->chunk_tx_data[paddr / APFS_BLOCKS_PER_CHUNK];
    const bool is_new = bm && bit_get(bm, (uint32_t)(paddr % APFS_BLOCKS_PER_CHUNK));
    const uint64_t same = is_new ? UINT64_MAX : 0;
    *out_is_new = is_new;
    uint64_t run = 0;
    while (run < count) {
        bm = sm->chunk_tx_data[(paddr + run) / APFS_BLOCKS_PER_CHUNK];
        uint32_t bit = (uint32_t)((paddr + run) % APFS_BLOCKS_PER_CHUNK);
        uint32_t end = APFS_BLOCKS_PER_CHUNK;
        if (count - run < end - bit) {
            end = bit + (uint32_t)(count - run);
        }
        if (!bm) {
            if (is_new) {
                break;
            }
            run += end - bit;
            continue;
        }
        while (bit < end) {
            uint64_t word = 0;
            if ((bit & 63u) == 0 && bit + 64u <= end) {
                memcpy(&word, bm + (bit >> 3), sizeof(word));
                if (word == same) {
                    bit += 64u;
                    run += 64u;
                    continue;
                }
            }
            if (bit_get(bm, bit) != is_new) {
                return run;
            }
            bit++;
            run++;
        }
    }
    return run;
}

int apfs_sm_free_main(apfs_volume *vol, uint64_t paddr, uint64_t count) {
    int err = sfq_push(&vol->sm.sfq_main, vol->tx_xid, paddr, count);
    if (err == 0) {
        vol->sm.sfq_main_blocks += count;
    }
    return err;
}

static bool grow_array(void *io_array, uint32_t old_count, uint32_t new_count, size_t size) {
    uint8_t **array = (uint8_t **)io_array;
    uint8_t *grown = realloc(*array, new_count * size);
    if (!grown) {
        return false;
    }
    memset(grown + old_count * size, 0, (new_count - old_count) * size);
    *array = grown;
    return true;
}

// Finds `count` free blocks in a row in a single chunk, from the end.
static int find_contiguous(apfs_volume *vol, uint32_t count, uint32_t *out_chunk, uint32_t *out_bit) {
    apfs_spaceman_state *sm = &vol->sm;
    for (uint32_t c = sm->chunk_count; c-- > 0;) {
        if (sm->chunks[c].ci_free_count < count) {
            continue;
        }
        int err = ensure_chunk_bitmap(vol, c);
        if (err != 0) {
            return err;
        }
        uint32_t bit = 0;
        uint64_t len = 0;
        for (uint32_t start = 0; find_run_in_chunk(sm->chunk_bitmaps[c], sm->chunks[c].ci_block_count, start, count,
                                                   APFS_ANYWHERE, &bit, &len);
             start = bit + (uint32_t)len) {
            if (len == count) {
                *out_chunk = c;
                *out_bit = bit;
                return 0;
            }
        }
    }
    return -ENOSPC;
}

// Extends the volume as a part of the open transaction. Until that is committed, the image is just longer than the
// volume.
int apfs_sm_grow(apfs_volume *vol, uint64_t new_total) {
    apfs_spaceman_state *sm = &vol->sm;
    uint32_t old_chunks = sm->chunk_count;
    uint32_t old_cibs = sm->cib_count;
    uint32_t chunks = (uint32_t)((new_total + APFS_BLOCKS_PER_CHUNK - 1u) / APFS_BLOCKS_PER_CHUNK);
    uint32_t cibs = (chunks + APFS_CHUNKS_PER_CIB - 1u) / APFS_CHUNKS_PER_CIB;

    struct stat st;
    if (fstat(vol->fd, &st) != 0 || ((uint64_t)st.st_size < new_total * APFS_BLOCK_SIZE &&
                                     ftruncate(vol->fd, (off_t)(new_total * APFS_BLOCK_SIZE)) != 0)) {
        return -errno;
    }
    if (chunks > old_chunks) {
        // All bitmaps move.
        for (uint32_t c = 0; c < old_chunks; c++) {
            int err = sm->chunks[c].ci_bitmap_addr != 0 ? ensure_chunk_bitmap(vol, c) : 0;
            if (err != 0) {
                return err;
            }
        }
        if (!grow_array(&sm->chunks, old_chunks, chunks, sizeof(*sm->chunks)) ||
            !grow_array(&sm->chunk_bitmaps, old_chunks, chunks, sizeof(*sm->chunk_bitmaps)) ||
            !grow_array(&sm->chunk_bm_dirty, old_chunks, chunks, sizeof(*sm->chunk_bm_dirty)) ||
            !grow_array(&sm->chunk_bm_xids, old_chunks, chunks, sizeof(*sm->chunk_bm_xids)) ||
            !grow_array(&sm->chunk_punch_lo, old_chunks, chunks, sizeof(*sm->chunk_punch_lo)) ||
            !grow_array(&sm->chunk_punch_hi, old_chunks, chunks, sizeof(*sm->chunk_punch_hi)) ||
            !grow_array(&sm->chunk_tx_data, old_chunks, chunks, sizeof(*sm->chunk_tx_data)) ||
            !grow_array(&sm->cib_paddrs, old_cibs, cibs, sizeof(*sm->cib_paddrs)) ||
            !grow_array(&sm->cib_dirty, old_cibs, cibs, sizeof(*sm->cib_dirty)) ||
            !grow_array(&sm->cib_xids, old_cibs, cibs, sizeof(*sm->cib_xids))) {
            return -ENOMEM;
        }
    }

    const apfs_spaceman_state before = *sm;
    const uint32_t last_blocks = sm->chunks[old_chunks - 1u].ci_block_count;
    const uint32_t last_free = sm->chunks[old_chunks - 1u].ci_free_count;
    for (uint32_t c = old_chunks - 1u; c < chunks; c++) {
        apfs_chunk_info_t *chunk = &sm->chunks[c];
        uint64_t start = (uint64_t)c * APFS_BLOCKS_PER_CHUNK;
        uint32_t blocks =
            new_total - start < APFS_BLOCKS_PER_CHUNK ? (uint32_t)(new_total - start) : APFS_BLOCKS_PER_CHUNK;
        if (c >= old_chunks) {
            *chunk = (apfs_chunk_info_t){.ci_xid = vol->tx_xid, .ci_addr = start};
            sm->chunk_punch_lo[c] = UINT32_MAX;
        }
        chunk->ci_free_count += blocks - chunk->ci_block_count;
        chunk->ci_block_count = blocks;
    }
    sm->free_blocks += new_total - sm->total_blocks;
    sm->total_blocks = new_total;
    sm->chunk_count = chunks;
    sm->cib_count = cibs;
    if (chunks > old_chunks) {
        // The internal pool has to have an exact size and be contiguous, so it moves to a new place.
        uint32_t ip_blocks = (chunks + cibs) * 3u;
        uint32_t c = 0;
        uint32_t bit = 0;
        int err = find_contiguous(vol, ip_blocks, &c, &bit);
        if (err == 0) {
            err = apfs_sm_free_main(vol, sm->ip_base, sm->ip_block_count);
        }
        if (err != 0) {
            for (uint32_t i = old_chunks; i < chunks; i++) {
                free(sm->chunk_bitmaps[i]);
                sm->chunk_bitmaps[i] = nullptr;
            }
            sm->chunks[old_chunks - 1u].ci_block_count = last_blocks;
            sm->chunks[old_chunks - 1u].ci_free_count = last_free;
            sm->free_blocks = before.free_blocks;
            sm->total_blocks = before.total_blocks;
            sm->chunk_count = before.chunk_count;
            sm->cib_count = before.cib_count;
            return err;
        }
        for (uint32_t i = 0; i < ip_blocks; i++) {
            bit_set(sm->chunk_bitmaps[c], bit + i);
        }
        sm->chunks[c].ci_free_count -= ip_blocks;
        sm->free_blocks -= ip_blocks;
        sm->ip_base = sm->chunks[c].ci_addr + bit;
        sm->ip_block_count = ip_blocks;
        sm->ip_cursor_bit = 0;
        sm->sfq_ip.len = 0;
        memset(sm->ip_bitmap, 0, APFS_BLOCK_SIZE);
        sm->ip_bitmap_dirty = true;
        for (uint32_t i = 0; i < chunks; i++) {
            sm->chunk_bm_dirty[i] = sm->chunk_bitmaps[i] != nullptr;
            sm->chunks[i].ci_bitmap_addr = 0;
        }
        memset(sm->cib_paddrs, 0, cibs * sizeof(*sm->cib_paddrs));
        memset(sm->cib_dirty, 1, cibs * sizeof(*sm->cib_dirty));
        sm->sfq_ip_limit = apfs_sfq_ip_node_limit(ip_blocks);
    } else {
        sm->cib_dirty[cibs - 1u] = true;
    }
    sm->sfq_main_limit = apfs_sfq_main_node_limit(new_total);
    vol->nx.nx_block_count = new_total;
    vol->dirty_tx = true;
    return 0;
}

static void drain_sfq_ip(apfs_volume *vol) {
    apfs_spaceman_state *sm = &vol->sm;
    uint64_t cutoff = vol->durable_xid;
    size_t keep = 0;
    for (size_t i = 0; i < sm->sfq_ip.len; i++) {
        apfs_sfq_entry e = sm->sfq_ip.items[i];
        if (e.xid <= cutoff && e.paddr >= sm->ip_base && e.paddr + e.count <= sm->ip_base + sm->ip_block_count) {
            for (uint64_t k = 0; k < e.count; k++) {
                bit_clear(sm->ip_bitmap, (uint32_t)(e.paddr - sm->ip_base + k));
            }
            sm->ip_bitmap_dirty = true;
        } else {
            sm->sfq_ip.items[keep++] = e;
        }
    }
    sm->sfq_ip.len = keep;
}

static bool ip_find_free_bit(const uint8_t *bm, uint32_t limit, uint32_t start, uint32_t *out_bit) {
    uint32_t b = start;
    while (b < limit) {
        if ((b & 63u) == 0 && b + 64u <= limit) {
            uint64_t word = 0;
            memcpy(&word, bm + (b >> 3), sizeof(word));
            if (word == UINT64_MAX) {
                b += 64u;
                continue;
            }
            *out_bit = b + (uint32_t)__builtin_ctzll(~word);
            return true;
        }
        if (!bit_get(bm, b)) {
            *out_bit = b;
            return true;
        }
        b++;
    }
    return false;
}

static int ip_alloc_block(apfs_volume *vol, uint64_t *out_paddr) {
    apfs_spaceman_state *sm = &vol->sm;
    for (int attempt = 0; attempt < 2; attempt++) {
        uint32_t bit = 0;
        if (ip_find_free_bit(sm->ip_bitmap, sm->ip_block_count, sm->ip_cursor_bit, &bit) ||
            (sm->ip_cursor_bit > 0 && ip_find_free_bit(sm->ip_bitmap, sm->ip_cursor_bit, 0, &bit))) {
            bit_set(sm->ip_bitmap, bit);
            sm->ip_bitmap_dirty = true;
            sm->ip_cursor_bit = (bit + 1u < sm->ip_block_count) ? (bit + 1u) : 0u;
            *out_paddr = sm->ip_base + bit;
            return 0;
        }
        if (attempt == 0 && vol->durable_xid < vol->committed_xid) {
            int err = apfs_sync_barrier(vol);
            if (err != 0) {
                return err;
            }
            drain_sfq_ip(vol);
            continue;
        }
        break;
    }
    return -EIO;
}

typedef struct {
    apfs_sfq_key_t key;
    // The number of blocks in a leaf, and else the child.
    uint64_t val;
} sfq_node_entry;

static int begin_ephemeral(apfs_volume *vol, uint32_t *io_data_idx, uint64_t oid, uint32_t type, uint32_t subtype,
                           apfs_mapping_list *mappings, uint8_t **out_page, uint32_t *out_slot) {
    uint64_t paddr = (uint64_t)vol->nx.nx_xp_data_base + *io_data_idx;
    *io_data_idx = (*io_data_idx + 1u) % vol->nx.nx_xp_data_blocks;
    int err = apfs_mapping_add(mappings, &(apfs_checkpoint_mapping_t){
                                             .cpm_type = APFS_OBJ_EPHEMERAL | type,
                                             .cpm_subtype = subtype,
                                             .cpm_size = APFS_BLOCK_SIZE,
                                             .cpm_oid = oid,
                                             .cpm_paddr = paddr,
                                         });
    if (err == 0) {
        err = apfs_cache_alloc_begin(vol, paddr, true, true, out_page, out_slot);
    }
    if (err != 0) {
        return err;
    }
    apfs_obj_phys_t *obj = (apfs_obj_phys_t *)*out_page;
    obj->o_oid = oid;
    obj->o_xid = vol->tx_xid;
    obj->o_type = APFS_OBJ_EPHEMERAL | type;
    obj->o_subtype = subtype;
    return 0;
}

static int write_sfq_node(apfs_volume *vol, uint32_t *io_data_idx, uint64_t oid, uint16_t level,
                          const sfq_node_entry *entries, uint32_t count, const apfs_btree_info_t *root_info,
                          apfs_mapping_list *mappings) {
    uint8_t *page = nullptr;
    uint32_t slot = 0;
    int err = begin_ephemeral(vol, io_data_idx, oid, root_info ? APFS_OBJECT_TYPE_BTREE : APFS_OBJECT_TYPE_BTREE_NODE,
                              APFS_OBJECT_TYPE_SPACEMAN_FREE_QUEUE, mappings, &page, &slot);
    if (err != 0) {
        return err;
    }

    enum { TOC_LEN = 576u };

    apfs_btree_node_phys_t *node = (apfs_btree_node_phys_t *)page;
    node->btn_flags =
        (root_info ? APFS_BTNODE_ROOT : 0u) | (level == 0 ? APFS_BTNODE_LEAF : 0u) | APFS_BTNODE_FIXED_KV_SIZE;
    node->btn_level = level;
    node->btn_nkeys = count;
    node->btn_table_space.len = TOC_LEN;
    uint8_t *toc = page + sizeof(*node);
    uint8_t *keys = toc + TOC_LEN;
    uint8_t *vals_end = page + APFS_BLOCK_SIZE - (root_info ? sizeof(*root_info) : 0u);
    uint32_t vals = 0;
    for (uint32_t i = 0; i < count; i++) {
        apfs_kvoff_t kv = {.k = (uint16_t)(i * sizeof(apfs_sfq_key_t)), .v = APFS_BTOFFSET_INVALID};
        memcpy(keys + kv.k, &entries[i].key, sizeof(entries[i].key));
        // A single block has no value.
        if (level > 0 || entries[i].val != 1u) {
            vals += (uint32_t)sizeof(entries[i].val);
            memcpy(vals_end - vals, &entries[i].val, sizeof(entries[i].val));
            kv.v = (uint16_t)vals;
        }
        memcpy(toc + i * sizeof(kv), &kv, sizeof(kv));
    }
    uint32_t keys_len = count * (uint32_t)sizeof(apfs_sfq_key_t);
    node->btn_free_space.off = (uint16_t)keys_len;
    node->btn_free_space.len = (uint16_t)((vals_end - vals) - (keys + keys_len));
    node->btn_key_free_list.off = APFS_BTOFFSET_INVALID;
    node->btn_val_free_list.off = APFS_BTOFFSET_INVALID;
    if (root_info) {
        memcpy(vals_end, root_info, sizeof(*root_info));
    }
    apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);
    return 0;
}

static uint32_t sfq_node_count(size_t entries) {
    uint32_t nodes = 1u;
    while (entries > SFQ_NODE_ENTRIES) {
        entries = (entries + SFQ_NODE_ENTRIES - 1u) / SFQ_NODE_ENTRIES;
        nodes += (uint32_t)entries;
    }
    return nodes;
}

static int write_sfq_tree(apfs_volume *vol, uint64_t root_oid, const apfs_sfq_list *q, uint32_t *io_data_idx,
                          apfs_mapping_list *mappings) {
    sfq_node_entry *entries = malloc((q->len + 1u) * sizeof(*entries));
    if (!entries) {
        return -ENOMEM;
    }
    for (size_t i = 0; i < q->len; i++) {
        const apfs_sfq_entry *e = &q->items[i];
        entries[i] = (sfq_node_entry){.key = {.sfqk_xid = e->xid, .sfqk_paddr = (int64_t)e->paddr}, .val = e->count};
    }
    size_t count = q->len;
    uint16_t level = 0;
    int err = 0;
    while (err == 0 && count > SFQ_NODE_ENTRIES) {
        size_t nodes = 0;
        for (size_t start = 0; err == 0 && start < count; start += SFQ_NODE_ENTRIES) {
            uint32_t n = count - start < SFQ_NODE_ENTRIES ? (uint32_t)(count - start) : SFQ_NODE_ENTRIES;
            uint64_t oid = vol->nx.nx_next_oid++;
            err = write_sfq_node(vol, io_data_idx, oid, level, &entries[start], n, nullptr, mappings);
            entries[nodes++] = (sfq_node_entry){.key = entries[start].key, .val = oid};
        }
        count = nodes;
        level++;
    }
    if (err == 0) {
        apfs_btree_info_t info = {
            .bt_fixed =
                {
                    .bt_flags = APFS_BTREE_SEQUENTIAL_INSERT | APFS_BTREE_ALLOW_GHOSTS | APFS_BTREE_EPHEMERAL,
                    .bt_node_size = APFS_BLOCK_SIZE,
                    .bt_key_size = sizeof(apfs_sfq_key_t),
                    .bt_val_size = sizeof(uint64_t),
                },
            .bt_longest_key = sizeof(apfs_sfq_key_t),
            .bt_longest_val = sizeof(uint64_t),
            .bt_key_count = q->len,
            .bt_node_count = sfq_node_count(q->len),
        };
        err = write_sfq_node(vol, io_data_idx, root_oid, level, entries, (uint32_t)count, &info, mappings);
    }
    free(entries);
    return err;
}

int apfs_sm_prepare_commit(apfs_volume *vol) {
    apfs_spaceman_state *sm = &vol->sm;
    int err = 0;

    drain_sfq_ip(vol);

    for (uint32_t c = 0; c < sm->chunk_count; c++) {
        if (!sm->chunk_bm_dirty[c]) {
            continue;
        }
        uint64_t old_bm = sm->chunks[c].ci_bitmap_addr;
        uint64_t new_bm = 0;
        if (sm->chunks[c].ci_free_count == sm->chunks[c].ci_block_count) {
            if (old_bm != 0) {
                err = sfq_push(&sm->sfq_ip, vol->tx_xid, old_bm, 1u);
                if (err != 0) {
                    return err;
                }
                sm->chunks[c].ci_bitmap_addr = 0;
            }
            sm->chunks[c].ci_xid = vol->tx_xid;
            sm->chunk_bm_dirty[c] = false;
            sm->cib_dirty[c / APFS_CHUNKS_PER_CIB] = true;
            continue;
        }
        if (old_bm != 0 && sm->chunk_bm_xids[c] == vol->tx_xid) {
            new_bm = old_bm;
        } else {
            err = ip_alloc_block(vol, &new_bm);
            if (err != 0) {
                return err;
            }
            if (old_bm != 0) {
                err = sfq_push(&sm->sfq_ip, vol->tx_xid, old_bm, 1u);
                if (err != 0) {
                    return err;
                }
            }
            sm->chunks[c].ci_bitmap_addr = new_bm;
            sm->chunk_bm_xids[c] = vol->tx_xid;
        }
        uint8_t *page = nullptr;
        uint32_t slot = 0;
        err = apfs_cache_alloc_begin(vol, new_bm, false, true, &page, &slot);
        if (err != 0) {
            return err;
        }
        memcpy(page, sm->chunk_bitmaps[c], APFS_BLOCK_SIZE);
        apfs_cache_end_write(&vol->cache, slot, true, false, vol->tx_xid);
        sm->chunks[c].ci_xid = vol->tx_xid;
        sm->chunk_bm_dirty[c] = false;
        sm->cib_dirty[c / APFS_CHUNKS_PER_CIB] = true;
    }

    for (uint32_t i = 0; i < sm->cib_count; i++) {
        if (!sm->cib_dirty[i]) {
            continue;
        }
        uint64_t old_cib = sm->cib_paddrs[i];
        uint64_t new_cib = 0;
        if (old_cib != 0 && sm->cib_xids[i] == vol->tx_xid) {
            new_cib = old_cib;
        } else {
            err = ip_alloc_block(vol, &new_cib);
            if (err != 0) {
                return err;
            }
            if (old_cib != 0) {
                err = sfq_push(&sm->sfq_ip, vol->tx_xid, old_cib, 1u);
                if (err != 0) {
                    return err;
                }
            }
            sm->cib_paddrs[i] = new_cib;
            sm->cib_xids[i] = vol->tx_xid;
        }
        uint32_t first_chunk = i * APFS_CHUNKS_PER_CIB;
        uint32_t cnt = sm->chunk_count - first_chunk;
        if (cnt > APFS_CHUNKS_PER_CIB) {
            cnt = APFS_CHUNKS_PER_CIB;
        }
        uint8_t *page = nullptr;
        uint32_t slot = 0;
        err = apfs_cache_alloc_begin(vol, new_cib, true, true, &page, &slot);
        if (err != 0) {
            return err;
        }
        apfs_chunk_info_block_t *cib = (apfs_chunk_info_block_t *)page;
        cib->cib_o.o_oid = new_cib;
        cib->cib_o.o_xid = vol->tx_xid;
        cib->cib_o.o_type = APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_SPACEMAN_CIB;
        cib->cib_o.o_subtype = 0;
        cib->cib_index = i;
        cib->cib_chunk_info_count = cnt;
        memcpy(cib->cib_chunk_info, &sm->chunks[first_chunk], cnt * sizeof(apfs_chunk_info_t));
        apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);
        sm->cib_dirty[i] = false;
    }

    if (sm->ip_bitmap_dirty) {
        if (sm->ip_bm_xid != vol->tx_xid) {
            uint16_t new_slot = sm->ip_bm_free_head;
            if (new_slot == APFS_SM_IP_BM_INDEX_INVALID || new_slot >= sm->ip_bm_block_count) {
                return -EIO;
            }
            uint16_t old_slot = (uint16_t)sm->ip_bm_index;
            sm->ip_bm_free_head = sm->ip_bm_free_next[new_slot];
            sm->ip_bm_free_next[new_slot] = APFS_SM_IP_BM_INDEX_INVALID;
            if (sm->ip_bm_free_tail != APFS_SM_IP_BM_INDEX_INVALID) {
                sm->ip_bm_free_next[sm->ip_bm_free_tail] = old_slot;
            } else {
                sm->ip_bm_free_head = old_slot;
            }
            sm->ip_bm_free_tail = old_slot;
            sm->ip_bm_free_next[old_slot] = APFS_SM_IP_BM_INDEX_INVALID;
            sm->ip_bm_index = new_slot;
            sm->ip_bm_xid = vol->tx_xid;
        }

        uint8_t *page = nullptr;
        uint32_t slot = 0;
        err = apfs_cache_alloc_begin(vol, sm->ip_bm_base + sm->ip_bm_index, false, true, &page, &slot);
        if (err != 0) {
            return err;
        }
        memcpy(page, sm->ip_bitmap, APFS_BLOCK_SIZE);
        apfs_cache_end_write(&vol->cache, slot, true, false, vol->tx_xid);
        sm->ip_bitmap_dirty = false;
    }

    return 0;
}

int apfs_sm_emit_ephemeral(apfs_volume *vol, uint32_t *io_data_idx, apfs_mapping_list *mappings) {
    apfs_spaceman_state *sm = &vol->sm;
    uint32_t xid_off = (uint32_t)sizeof(apfs_spaceman_phys_t);
    uint32_t bm_off = xid_off + 8u;
    uint32_t fnext_off = bm_off + 8u;
    uint32_t main_addr_off = fnext_off + sm->ip_bm_block_count * (uint32_t)sizeof(uint16_t);
    uint32_t tier2_addr_off = main_addr_off + sm->cib_count * (uint32_t)sizeof(uint64_t);

    sfq_sort_and_coalesce(&sm->sfq_ip);
    sfq_sort_and_coalesce(&sm->sfq_main);

    // The checkpoint before the last one can be the last that is on disk until a barrier says otherwise.
    uint32_t area = vol->nx.nx_xp_data_blocks;
    uint32_t len = sfq_node_count(sm->sfq_ip.len) + sfq_node_count(sm->sfq_main.len) + 2u;
    uint32_t kept = vol->nx.nx_xp_data_len;
    if (len + kept + vol->prev_data_len > area && vol->durable_xid < vol->committed_xid) {
        int err = apfs_sync_barrier(vol);
        if (err != 0) {
            return err;
        }
    }
    if (len + kept > area) {
        return -EOVERFLOW;
    }

    int err = write_sfq_tree(vol, sm->sfq_ip_oid, &sm->sfq_ip, io_data_idx, mappings);
    if (err != 0) {
        return err;
    }
    err = write_sfq_tree(vol, sm->sfq_main_oid, &sm->sfq_main, io_data_idx, mappings);
    if (err != 0) {
        return err;
    }

    uint8_t *page = nullptr;
    uint32_t slot = 0;
    err = begin_ephemeral(vol, io_data_idx, vol->nx.nx_spaceman_oid, APFS_OBJECT_TYPE_SPACEMAN, 0, mappings, &page,
                          &slot);
    if (err != 0) {
        return err;
    }
    apfs_spaceman_phys_t *phys = (apfs_spaceman_phys_t *)page;
    phys->sm_block_size = APFS_BLOCK_SIZE;
    phys->sm_blocks_per_chunk = APFS_BLOCKS_PER_CHUNK;
    phys->sm_chunks_per_cib = APFS_CHUNKS_PER_CIB;
    phys->sm_cibs_per_cab = APFS_CIBS_PER_CAB;

    phys->sm_dev[APFS_SD_MAIN].dev_block_count = sm->total_blocks;
    phys->sm_dev[APFS_SD_MAIN].dev_chunk_count = sm->chunk_count;
    phys->sm_dev[APFS_SD_MAIN].dev_cib_count = sm->cib_count;
    phys->sm_dev[APFS_SD_MAIN].dev_cab_count = 0;
    phys->sm_dev[APFS_SD_MAIN].dev_free_count = sm->free_blocks;
    phys->sm_dev[APFS_SD_MAIN].dev_addr_offset = main_addr_off;
    phys->sm_dev[APFS_SD_TIER2].dev_addr_offset = tier2_addr_off;

    phys->sm_flags = APFS_SM_FLAG_VERSIONED;
    phys->sm_ip_bm_tx_multiplier = APFS_IP_BM_TX_MULT;
    phys->sm_ip_block_count = sm->ip_block_count;
    phys->sm_ip_bm_size_in_blocks = sm->ip_bm_size_in_blocks;
    phys->sm_ip_bm_block_count = sm->ip_bm_block_count;
    phys->sm_ip_bm_base = (int64_t)sm->ip_bm_base;
    phys->sm_ip_base = (int64_t)sm->ip_base;

    uint64_t ip_cnt = 0;
    for (size_t i = 0; i < sm->sfq_ip.len; i++) {
        ip_cnt += sm->sfq_ip.items[i].count;
    }

    phys->sm_fq[APFS_SFQ_IP].sfq_count = ip_cnt;
    phys->sm_fq[APFS_SFQ_IP].sfq_tree_oid = sm->sfq_ip_oid;
    phys->sm_fq[APFS_SFQ_IP].sfq_oldest_xid = sm->sfq_ip.len ? sm->sfq_ip.items[0].xid : 0;
    phys->sm_fq[APFS_SFQ_IP].sfq_tree_node_limit = sm->sfq_ip_limit;

    phys->sm_fq[APFS_SFQ_MAIN].sfq_count = sm->sfq_main_blocks;
    phys->sm_fq[APFS_SFQ_MAIN].sfq_tree_oid = sm->sfq_main_oid;
    phys->sm_fq[APFS_SFQ_MAIN].sfq_oldest_xid = sm->sfq_main.len ? sm->sfq_main.items[0].xid : 0;
    phys->sm_fq[APFS_SFQ_MAIN].sfq_tree_node_limit = sm->sfq_main_limit;

    phys->sm_ip_bm_free_head = sm->ip_bm_free_head;
    phys->sm_ip_bm_free_tail = sm->ip_bm_free_tail;
    phys->sm_ip_bm_xid_offset = xid_off;
    phys->sm_ip_bitmap_offset = bm_off;
    phys->sm_ip_bm_free_next_offset = fnext_off;
    phys->sm_version = 1u;
    phys->sm_struct_size = (uint32_t)sizeof(apfs_spaceman_phys_t);

    memcpy(page + xid_off, &sm->ip_bm_xid, sizeof(uint64_t));
    memcpy(page + bm_off, &sm->ip_bm_index, sizeof(uint16_t));
    memcpy(page + fnext_off, sm->ip_bm_free_next, sm->ip_bm_block_count * sizeof(uint16_t));
    memcpy(page + main_addr_off, sm->cib_paddrs, sm->cib_count * sizeof(uint64_t));
    apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);

    err =
        begin_ephemeral(vol, io_data_idx, vol->nx.nx_reaper_oid, APFS_OBJECT_TYPE_NX_REAPER, 0, mappings, &page, &slot);
    if (err != 0) {
        return err;
    }
    memcpy(page + sizeof(apfs_obj_phys_t), (const uint8_t *)&vol->reaper + sizeof(apfs_obj_phys_t),
           sizeof(vol->reaper) - sizeof(apfs_obj_phys_t));
    apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);
    return 0;
}

void apfs_sm_finish_commit(apfs_volume *vol) {
    apfs_spaceman_state *sm = &vol->sm;
    for (uint32_t c = 0; c < sm->chunk_count; c++) {
        free(sm->chunk_tx_data[c]);
        sm->chunk_tx_data[c] = nullptr;
    }
    apfs_sm_post_commit(vol);
    sm->sfq_main_committed = sm->sfq_main.len;
}

bool apfs_sm_has_dirty(const apfs_volume *vol) {
    const apfs_spaceman_state *sm = &vol->sm;
    if (vol->read_only || !sm->cib_dirty) {
        return false;
    }
    if (sm->ip_bitmap_dirty) {
        return true;
    }
    for (uint32_t i = 0; i < sm->cib_count; i++) {
        if (sm->cib_dirty[i]) {
            return true;
        }
    }
    for (uint32_t i = 0; i < sm->chunk_count; i++) {
        if (sm->chunk_bm_dirty[i]) {
            return true;
        }
    }
    return false;
}

bool apfs_sm_is_pinned(const apfs_volume *vol, uint64_t paddr, uint64_t count) {
    uint64_t end = paddr + count;
    for (size_t i = 0; i < vol->sm.pin_count; i++) {
        const apfs_extent_pin_entry *e = &vol->sm.pins[i];
        if (e->refcount > 0 && paddr < e->phys_block + e->block_count && e->phys_block < end) {
            return true;
        }
    }
    return false;
}

int apfs_extent_pin(apfs_volume *vol, uint64_t phys_block, uint64_t block_count) {
    if (!vol || block_count == 0) {
        return -EINVAL;
    }
    if (vol->read_only) {
        return 0;
    }
    apfs_spaceman_state *sm = &vol->sm;
    for (size_t i = 0; i < sm->pin_count; i++) {
        if (sm->pins[i].phys_block == phys_block && sm->pins[i].block_count == block_count) {
            sm->pins[i].refcount++;
            return 0;
        }
    }
    if (sm->pin_count == sm->pin_cap) {
        size_t ncap = sm->pin_cap ? sm->pin_cap * 2u : 16u;
        apfs_extent_pin_entry *np = realloc(sm->pins, ncap * sizeof(*np));
        if (!np) {
            return -ENOMEM;
        }
        sm->pins = np;
        sm->pin_cap = ncap;
    }
    sm->pins[sm->pin_count++] = (apfs_extent_pin_entry){
        .phys_block = phys_block,
        .block_count = block_count,
        .refcount = 1u,
    };
    return 0;
}

int apfs_extent_unpin(apfs_volume *vol, uint64_t phys_block, uint64_t block_count) {
    if (!vol || block_count == 0) {
        return -EINVAL;
    }
    if (vol->read_only) {
        return 0;
    }
    apfs_spaceman_state *sm = &vol->sm;
    for (size_t i = 0; i < sm->pin_count; i++) {
        if (sm->pins[i].phys_block == phys_block && sm->pins[i].block_count == block_count) {
            if (sm->pins[i].refcount > 1u) {
                sm->pins[i].refcount--;
            } else {
                sm->pins[i] = sm->pins[--sm->pin_count];
            }
            return 0;
        }
    }
    return -ENOENT;
}

static void punchhole_aligned(int fd, uint64_t start_blk, uint64_t blk_count) {
    if (blk_count == 0) {
        return;
    }
    struct fpunchhole ph = {
        .fp_flags = 0,
        .reserved = 0,
        .fp_offset = (off_t)(start_blk * APFS_BLOCK_SIZE),
        .fp_length = (off_t)(blk_count * APFS_BLOCK_SIZE),
    };
    (void)fcntl(fd, F_PUNCHHOLE, &ph);
}

static void punch_chunk_free_16k(apfs_volume *vol, uint32_t c, uint32_t lo, uint32_t hi) {
    apfs_spaceman_state *sm = &vol->sm;
    const uint8_t *bm = sm->chunk_bitmaps[c];
    if (!bm) {
        return;
    }
    // iOS APFS requires 16 KiB (4-block) aligned ranges for F_PUNCHHOLE.
    uint32_t limit = sm->chunks[c].ci_block_count & ~3u;
    uint32_t b = lo & ~3u;
    uint32_t end = (hi + 3u) & ~3u;
    if (end > limit) {
        end = limit;
    }
    uint64_t base_paddr = sm->chunks[c].ci_addr;
    uint32_t run_start = UINT32_MAX;
    while (b < end) {
        if ((b & 63u) == 0 && b + 64u <= end) {
            uint64_t word = 0;
            memcpy(&word, bm + (b >> 3), sizeof(word));
            if (word == 0) {
                if (run_start == UINT32_MAX) {
                    run_start = b;
                }
                b += 64u;
                continue;
            }
            if (word == UINT64_MAX) {
                if (run_start != UINT32_MAX) {
                    punchhole_aligned(vol->fd, base_paddr + run_start, b - run_start);
                    run_start = UINT32_MAX;
                }
                b += 64u;
                continue;
            }
        }
        uint8_t nibble = (bm[b >> 3] >> (b & 4u)) & 0xFu;
        if (nibble == 0) {
            if (run_start == UINT32_MAX) {
                run_start = b;
            }
        } else if (run_start != UINT32_MAX) {
            punchhole_aligned(vol->fd, base_paddr + run_start, b - run_start);
            run_start = UINT32_MAX;
        }
        b += 4u;
    }
    if (run_start != UINT32_MAX) {
        punchhole_aligned(vol->fd, base_paddr + run_start, end - run_start);
    }
}

void apfs_sm_post_commit(apfs_volume *vol) {
    apfs_spaceman_state *sm = &vol->sm;
    uint32_t first_data = sm->chunk_count > 1u ? 1u : 0u;
    size_t committed = sm->sfq_main_committed;
    size_t keep = 0;
    for (size_t i = 0; i < sm->sfq_main.len; i++) {
        apfs_sfq_entry e = sm->sfq_main.items[i];
        if (e.xid <= vol->durable_xid && !apfs_sm_is_pinned(vol, e.paddr, e.count)) {
            while (e.count > 0) {
                uint32_t c = (uint32_t)(e.paddr / APFS_BLOCKS_PER_CHUNK);
                uint32_t bit = (uint32_t)(e.paddr % APFS_BLOCKS_PER_CHUNK);
                uint32_t take = APFS_BLOCKS_PER_CHUNK - bit;
                if (take > e.count) {
                    take = (uint32_t)e.count;
                }
                // Stays in the queue for later.
                if (ensure_chunk_bitmap(vol, c) != 0) {
                    break;
                }
                for (uint32_t k = 0; k < take; k++) {
                    bit_clear(sm->chunk_bitmaps[c], bit + k);
                    apfs_cache_invalidate(&vol->cache, e.paddr + k);
                }
                sm->chunks[c].ci_free_count += take;
                sm->free_blocks += take;
                sm->sfq_main_blocks -= take;
                sm->chunk_bm_dirty[c] = true;
                sm->cib_dirty[c / APFS_CHUNKS_PER_CIB] = true;
                punch_later(sm, c, bit, take);
                e.paddr += take;
                e.count -= take;
            }
        }
        if (e.count > 0) {
            sm->sfq_main.items[keep++] = e;
        } else if (i < committed) {
            sm->sfq_main_committed--;
        }
    }
    sm->sfq_main.len = keep;

    for (uint32_t c = 0; c < sm->chunk_count; c++) {
        uint32_t lo = sm->chunk_punch_lo[c];
        uint32_t hi = sm->chunk_punch_hi[c];
        if (lo >= hi) {
            continue;
        }
        sm->chunk_punch_lo[c] = UINT32_MAX;
        sm->chunk_punch_hi[c] = 0;
        punch_chunk_free_16k(vol, c, lo, hi);
        if (c >= first_data && c < sm->data_cursor_chunk && sm->chunks[c].ci_free_count >= APFS_BLOCKS_PER_CHUNK / 4u) {
            sm->data_cursor_chunk = c;
            sm->data_cursor_bit = 0;
        }
    }
}
