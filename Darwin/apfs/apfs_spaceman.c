#include "apfs/apfs_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>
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

static int load_free_range(apfs_volume *vol, uint64_t paddr, uint64_t count) {
    for (uint64_t c = paddr / APFS_BLOCKS_PER_CHUNK; c * APFS_BLOCKS_PER_CHUNK < paddr + count; c++) {
        int err = ensure_chunk_bitmap(vol, (uint32_t)c);
        if (err != 0) {
            return err;
        }
    }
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
    PUNCH_MAX_BLOCKS = (256u << 10) / APFS_BLOCK_SIZE,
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
    sm->chunk_needs_trim = calloc(sm->chunk_count, sizeof(*sm->chunk_needs_trim));
    sm->chunk_tx_data = calloc(sm->chunk_count, sizeof(*sm->chunk_tx_data));
    sm->kept.blocks = calloc(sm->chunk_count, sizeof(*sm->kept.blocks));
    sm->kept_before.blocks = calloc(sm->chunk_count, sizeof(*sm->kept_before.blocks));
    if (!sm->ip_bitmap || !sm->cib_paddrs || !sm->cib_dirty || !sm->cib_xids || !sm->chunks || !sm->chunk_bitmaps ||
        !sm->chunk_bm_dirty || !sm->chunk_bm_xids || !sm->chunk_needs_trim || !sm->chunk_tx_data || !sm->kept.blocks ||
        !sm->kept_before.blocks) {
        apfs_sm_destroy(vol);
        return -ENOMEM;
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
            sm->chunk_needs_trim[chunk_out] = sm->chunks[chunk_out].ci_free_count != 0;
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
        err = load_free_range(vol, e->paddr, e->count);
        if (err != 0) {
            apfs_sm_destroy(vol);
            return err;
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

static void clear_bitmaps(uint8_t **bitmaps, uint32_t count) {
    for (uint32_t i = 0; bitmaps && i < count; i++) {
        free(bitmaps[i]);
        bitmaps[i] = nullptr;
    }
}

void apfs_sm_destroy(apfs_volume *vol) {
    apfs_spaceman_state *sm = &vol->sm;
    clear_bitmaps(sm->chunk_bitmaps, sm->chunk_count);
    clear_bitmaps(vol->reclaim.blocks, vol->reclaim.chunk_count);
    free(vol->reclaim.blocks);
    vol->reclaim = (apfs_reclaim){};
    clear_bitmaps(sm->chunk_tx_data, sm->chunk_count);
    clear_bitmaps(sm->kept.blocks, sm->chunk_count);
    clear_bitmaps(sm->kept_before.blocks, sm->chunk_count);
    free(sm->ip_bitmap);
    free(sm->cib_paddrs);
    free(sm->cib_dirty);
    free(sm->cib_xids);
    free(sm->chunks);
    free(sm->chunk_bitmaps);
    free(sm->chunk_bm_dirty);
    free(sm->chunk_bm_xids);
    free(sm->chunk_needs_trim);
    free(sm->chunk_tx_data);
    free(sm->kept.blocks);
    free(sm->kept_before.blocks);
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
    uint32_t next_bit = bit + (uint32_t)len;
    if (next_bit == sm->chunks[c].ci_block_count) {
        next_bit = 0;
    }
    if (is_data) {
        sm->data_cursor_chunk = c;
        sm->data_cursor_bit = next_bit;
    } else {
        sm->meta_cursor_chunk = c;
        sm->meta_cursor_bit = next_bit;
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

static int alloc_blocks(apfs_volume *vol, uint64_t wanted, apfs_block_place place, bool is_data, uint64_t *out_paddr,
                        uint64_t *out_count) {
    apfs_spaceman_state *sm = &vol->sm;
    uint32_t cursor = is_data ? sm->data_cursor_chunk : sm->meta_cursor_chunk;
    uint32_t bit = is_data ? sm->data_cursor_bit : sm->meta_cursor_bit;
    for (unsigned pass = apfs_needs_trim(vol) ? 0u : 1u; pass < 2u; pass++) {
        for (uint32_t i = 0; i < sm->chunk_count; i++) {
            uint32_t c = (cursor + i) % sm->chunk_count;
            if (sm->chunk_needs_trim[c] != (pass == 0)) {
                continue;
            }
            int err = alloc_from_chunk(vol, c, i == 0 ? bit : 0u, wanted, place, is_data, out_paddr, out_count);
            if (err != -ENOSPC) {
                return err;
            }
        }
    }
    vol->op.shortage = APFS_SHORTAGE_IMAGE;
    return -ENOSPC;
}

int apfs_sm_alloc_meta(apfs_volume *vol, uint64_t *out_paddr) {
    apfs_spaceman_state *sm = &vol->sm;
    if (sm->free_blocks <= (vol->op.uses_reserve ? 0u : sm->reserve / 2u)) {
        vol->op.shortage = APFS_SHORTAGE_IMAGE;
        return -ENOSPC;
    }
    uint64_t count;
    return alloc_blocks(vol, 1u, APFS_ANYWHERE, false, out_paddr, &count);
}

// The image is sparse, so the host can run out of space too. Finding out here is what keeps commits from failing.
static bool refresh_host_credit(apfs_volume *vol, uint64_t blocks) {
    struct statfs host;
    if (fstatfs(vol->fd, &host) != 0) {
        vol->host_credit = blocks;
        return true;
    }
    uint64_t available = host.f_bavail * host.f_bsize / APFS_BLOCK_SIZE;
    uint64_t claimed = (uint64_t)HOST_RESERVE_BLOCKS + vol->cache.dirty_count + vol->cache.sealed_count + blocks;
    if (available < claimed) {
        vol->host_credit = 0;
        return false;
    }
    uint64_t spare = (available - claimed) / 2u;
    vol->host_credit = blocks + MIN(spare, HOST_CREDIT_BLOCKS);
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
    if (!vol->op.uses_reserve) {
        if (vol->host_credit < *io_wanted && !refresh_host_credit(vol, *io_wanted)) {
            return apfs_op_host_full(vol, *io_wanted);
        }
        vol->host_credit -= *io_wanted;
    }
    return 0;
}

int apfs_sm_alloc_data(apfs_volume *vol, uint64_t wanted_blocks, apfs_block_place place, uint64_t *out_paddr,
                       uint64_t *out_count) {
    return limit_data(vol, &wanted_blocks) ?: alloc_blocks(vol, wanted_blocks, place, true, out_paddr, out_count);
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

static void return_blocks(apfs_spaceman_state *sm, uint32_t c, uint32_t count) {
    sm->chunks[c].ci_free_count += count;
    sm->free_blocks += count;
    sm->chunk_needs_trim[c] = true;
    if (c <= sm->trim.chunk) {
        sm->trim = (apfs_trim_cursor){.chunk = c};
    }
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
    return_blocks(sm, c, (uint32_t)count);
}

static int seek_data(int fd, apfs_trim_cursor *cursor, uint32_t limit) {
    const off_t base = (off_t)cursor->chunk * APFS_BLOCKS_PER_CHUNK * APFS_BLOCK_SIZE;
    const off_t end = base + (off_t)limit * APFS_BLOCK_SIZE;
    off_t data = lseek(fd, base + (off_t)cursor->bit * APFS_BLOCK_SIZE, SEEK_DATA);
    if (data < 0 && errno != ENXIO) {
        return -errno;
    }
    if (data < 0 || data >= end) {
        cursor->bit = limit;
        return 0;
    }
    off_t hole = lseek(fd, data, SEEK_HOLE);
    if (hole <= data) {
        return hole < 0 ? -errno : -EIO;
    }
    cursor->bit = (uint32_t)((data - base) / APFS_PAGE_SIZE) * APFS_PAGE_BLOCKS;
    cursor->data_end = (uint32_t)(roundup(MIN(hole, end) - base, APFS_PAGE_SIZE) / APFS_BLOCK_SIZE);
    return 0;
}

bool apfs_needs_trim(const apfs_volume *vol) {
    return vol->sm.trim.chunk < vol->sm.chunk_count;
}

int apfs_trim_step(apfs_volume *vol, pthread_mutex_t *lock) {
    apfs_spaceman_state *sm = &vol->sm;
    apfs_trim_cursor *cursor = &sm->trim;
    while (cursor->chunk < sm->chunk_count && !sm->chunk_needs_trim[cursor->chunk]) {
        cursor->chunk++;
    }
    if (cursor->chunk == sm->chunk_count) {
        return 0;
    }
    const uint32_t c = cursor->chunk;
    const apfs_chunk_info_t *chunk = &sm->chunks[c];
    // iOS APFS requires 16 KiB (4-block) aligned ranges for F_PUNCHHOLE.
    const uint32_t limit = chunk->ci_block_count & ~(APFS_PAGE_BLOCKS - 1u);
    int err = chunk->ci_bitmap_addr ? ensure_chunk_bitmap(vol, c) : 0;
    if (err != 0) {
        return err;
    }
    uint32_t bit = cursor->bit;
    uint64_t count = PUNCH_MAX_BLOCKS;
    if (bit >= limit || chunk->ci_free_count < APFS_PAGE_BLOCKS ||
        (sm->chunk_bitmaps[c] &&
         !find_run_in_chunk(sm->chunk_bitmaps[c], limit, bit, PUNCH_MAX_BLOCKS, 0, &bit, &count))) {
        sm->chunk_needs_trim[c] = false;
        *cursor = (apfs_trim_cursor){.chunk = c + 1u};
        return 0;
    }

    const bool seek = bit >= cursor->data_end;
    apfs_trim_cursor next = {.chunk = c, .bit = bit, .data_end = cursor->data_end};
    struct fpunchhole hole = {};
    if (!seek) {
        err = ensure_chunk_bitmap(vol, c);
        if (err != 0) {
            return err;
        }
        next.bit += (uint32_t)MIN(count, cursor->data_end - bit);
        for (uint32_t i = bit; i < next.bit; i++) {
            bit_set(sm->chunk_bitmaps[c], i);
        }
        hole.fp_offset = (off_t)(chunk->ci_addr + bit) * APFS_BLOCK_SIZE;
        hole.fp_length = (off_t)(next.bit - bit) * APFS_BLOCK_SIZE;
    }
    cursor->bit = limit;
    if (lock) {
        pthread_mutex_unlock(lock);
    }
    if (seek) {
        err = seek_data(vol->fd, &next, limit);
    } else if (fcntl(vol->fd, F_PUNCHHOLE, &hole) != 0) {
        err = -errno;
    }
    if (lock) {
        pthread_mutex_lock(lock);
    }
    if (!seek) {
        for (uint32_t i = bit; i < next.bit; i++) {
            bit_clear(sm->chunk_bitmaps[c], i);
        }
    }
    if (cursor->chunk == c && cursor->bit == limit) {
        *cursor = err == 0 ? next : (apfs_trim_cursor){.chunk = c};
    }
    return err != 0 ? err : (int)(hole.fp_length / APFS_BLOCK_SIZE);
}

void apfs_trim_for_space(apfs_volume *vol, pthread_mutex_t *lock, uint64_t blocks) {
    vol->host_credit = 0;
    while (apfs_needs_trim(vol)) {
        int trimmed = apfs_trim_step(vol, lock);
        if (trimmed < 0 || (trimmed > 0 && refresh_host_credit(vol, blocks))) {
            break;
        }
    }
}

// Whether the first of these blocks is in the bitmaps, and how many of them are the same in that.
static uint64_t bitmap_run(uint8_t *const *bitmaps, uint64_t paddr, uint64_t count, bool *out_is_set) {
    const uint8_t *bm = bitmaps[paddr / APFS_BLOCKS_PER_CHUNK];
    const bool is_set = bm && bit_get(bm, (uint32_t)(paddr % APFS_BLOCKS_PER_CHUNK));
    const uint64_t same = is_set ? UINT64_MAX : 0;
    *out_is_set = is_set;
    uint64_t run = 0;
    while (run < count) {
        bm = bitmaps[(paddr + run) / APFS_BLOCKS_PER_CHUNK];
        uint32_t bit = (uint32_t)((paddr + run) % APFS_BLOCKS_PER_CHUNK);
        uint32_t end = APFS_BLOCKS_PER_CHUNK;
        if (count - run < end - bit) {
            end = bit + (uint32_t)(count - run);
        }
        if (!bm) {
            if (is_set) {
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
            if (bit_get(bm, bit) != is_set) {
                return run;
            }
            bit++;
            run++;
        }
    }
    return run;
}

void apfs_sm_keep_stream(apfs_volume *vol, uint64_t id) {
    apfs_kept_blocks *kept = &vol->sm.kept;
    if (kept->stream_count < APFS_MAX_KEPT_STREAMS) {
        kept->streams[kept->stream_count] = id;
    }
    kept->stream_count++;
}

static bool is_stream_kept(const apfs_kept_blocks *kept, uint64_t id) {
    bool found = kept->stream_count > APFS_MAX_KEPT_STREAMS;
    for (size_t i = 0; i < kept->stream_count && !found; i++) {
        found = kept->streams[i] == id;
    }
    return found;
}

int apfs_sm_keep_blocks(apfs_volume *vol, uint64_t paddr, uint64_t count) {
    apfs_spaceman_state *sm = &vol->sm;
    for (uint64_t done = 0; done < count;) {
        bool is_new = false;
        const uint64_t run = bitmap_run(sm->chunk_tx_data, paddr + done, count - done, &is_new);
        for (uint64_t i = done; !is_new && i < done + run; i++) {
            uint8_t **bm = &sm->kept.blocks[(paddr + i) / APFS_BLOCKS_PER_CHUNK];
            if (!*bm && !(*bm = calloc(1u, APFS_BLOCK_SIZE))) {
                return -ENOMEM;
            }
            bit_set(*bm, (uint32_t)((paddr + i) % APFS_BLOCKS_PER_CHUNK));
        }
        done += run;
    }
    return 0;
}

static void clear_kept(const apfs_spaceman_state *sm, apfs_kept_blocks *kept) {
    clear_bitmaps(kept->blocks, sm->chunk_count);
    kept->stream_count = 0;
}

void apfs_sm_set_durable(apfs_volume *vol) {
    vol->durable_xid = vol->committed_xid;
    clear_kept(&vol->sm, &vol->sm.kept_before);
}

uint64_t apfs_sm_writable_run(const apfs_volume *vol, uint64_t id, uint64_t paddr, uint64_t count,
                              bool *out_is_writable) {
    const apfs_spaceman_state *sm = &vol->sm;
    // Whoever has a shared mapping sees what is written. Nobody else has had the blocks since that exists.
    count = apfs_sm_mapped_run(vol, paddr, count, out_is_writable);
    if (*out_is_writable) {
        return count;
    }
    count = bitmap_run(sm->chunk_tx_data, paddr, count, out_is_writable);
    if (*out_is_writable || is_stream_kept(&sm->kept, id) || is_stream_kept(&sm->kept_before, id)) {
        return count;
    }
    bool is_kept = false;
    bool was_kept = false;
    count = bitmap_run(sm->kept.blocks, paddr, count, &is_kept);
    count = bitmap_run(sm->kept_before.blocks, paddr, count, &was_kept);
    *out_is_writable = !is_kept && !was_kept;
    return count;
}

int apfs_sm_free_main(apfs_volume *vol, uint64_t paddr, uint64_t count) {
    int err = load_free_range(vol, paddr, count) ?: sfq_push(&vol->sm.sfq_main, vol->tx_xid, paddr, count);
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
        return errno == ENOSPC ? apfs_op_host_full(vol, 1u) : -errno;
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
            !grow_array(&sm->chunk_needs_trim, old_chunks, chunks, sizeof(*sm->chunk_needs_trim)) ||
            !grow_array(&sm->chunk_tx_data, old_chunks, chunks, sizeof(*sm->chunk_tx_data)) ||
            !grow_array(&sm->kept.blocks, old_chunks, chunks, sizeof(*sm->kept.blocks)) ||
            !grow_array(&sm->kept_before.blocks, old_chunks, chunks, sizeof(*sm->kept_before.blocks)) ||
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
        sm->ip_free_blocks = ip_blocks;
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
    uint32_t bit = 0;
    if (!ip_find_free_bit(sm->ip_bitmap, sm->ip_block_count, sm->ip_cursor_bit, &bit) &&
        !ip_find_free_bit(sm->ip_bitmap, sm->ip_cursor_bit, 0, &bit)) {
        return -EIO;
    }
    bit_set(sm->ip_bitmap, bit);
    sm->ip_bitmap_dirty = true;
    sm->ip_cursor_bit = (bit + 1u < sm->ip_block_count) ? (bit + 1u) : 0u;
    *out_paddr = sm->ip_base + bit;
    return 0;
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
        err = apfs_cache_alloc_begin(vol, paddr, true, out_page, out_slot);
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

bool apfs_sm_checkpoint_fits(const apfs_volume *vol) {
    const apfs_spaceman_state *sm = &vol->sm;
    const uint32_t store_blocks = APFS_BTREE_MAX_DEPTH + 3u;
    size_t main = sm->sfq_main.len - vol->reclaim.entries + store_blocks;
    uint32_t pages = vol->nx.nx_xp_data_len + sfq_node_count(main) + 2u;
    uint32_t max_ip = sm->chunk_count + sm->cib_count;
    bool pending = vol->durable_xid < vol->committed_xid;
    if ((!pending || max_ip <= sm->ip_free_blocks) && pages + sfq_node_count(max_ip) <= vol->nx.nx_xp_data_blocks) {
        return true;
    }
    uint32_t dirty = 0;
    for (uint32_t i = 0; i < sm->cib_count; i++) {
        bool cib_dirty = sm->cib_dirty[i];
        uint32_t last = (i + 1u) * APFS_CHUNKS_PER_CIB;
        for (uint32_t c = i * APFS_CHUNKS_PER_CIB; c < last && c < sm->chunk_count; c++) {
            if (sm->chunk_bm_dirty[c] || (c < vol->reclaim.chunk_count && vol->reclaim.blocks[c])) {
                dirty++;
                cib_dirty = true;
            }
        }
        dirty += cib_dirty;
    }
    if (pending && dirty > sm->ip_free_blocks) {
        return false;
    }
    uint32_t ip = dirty + 2u * store_blocks;
    return pages + sfq_node_count(ip < max_ip ? ip : max_ip) <= vol->nx.nx_xp_data_blocks;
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
        err = apfs_cache_alloc_begin(vol, new_bm, false, &page, &slot);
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
        err = apfs_cache_alloc_begin(vol, new_cib, true, &page, &slot);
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
        err = apfs_cache_alloc_begin(vol, sm->ip_bm_base + sm->ip_bm_index, false, &page, &slot);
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

    uint32_t area = vol->nx.nx_xp_data_blocks;
    uint32_t len = sfq_node_count(sm->sfq_ip.len) + sfq_node_count(sm->sfq_main.len) + 2u;
    uint32_t kept = vol->nx.nx_xp_data_len;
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
    sm->ip_free_blocks = sm->ip_block_count;
    for (uint32_t i = 0; i < sm->ip_block_count / 8u; i++) {
        sm->ip_free_blocks -= (uint32_t)__builtin_popcount(sm->ip_bitmap[i]);
    }
    for (uint32_t b = sm->ip_block_count & ~7u; b < sm->ip_block_count; b++) {
        sm->ip_free_blocks -= bit_get(sm->ip_bitmap, b);
    }
    clear_bitmaps(sm->chunk_tx_data, sm->chunk_count);
    clear_kept(sm, &sm->kept_before);
    const apfs_kept_blocks kept = sm->kept;
    sm->kept = sm->kept_before;
    sm->kept_before = kept;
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

static bool overlaps(const apfs_pin *pin, uint64_t paddr, uint64_t count) {
    return paddr < pin->phys_block + pin->block_count && pin->phys_block < paddr + count;
}

bool apfs_sm_is_pinned(const apfs_volume *vol, uint64_t paddr, uint64_t count) {
    for (size_t i = 0; i < vol->sm.pin_count; i++) {
        if (overlaps(&vol->sm.pins[i], paddr, count)) {
            return true;
        }
    }
    return false;
}

uint64_t apfs_sm_mapped_run(const apfs_volume *vol, uint64_t paddr, uint64_t count, bool *out_is_mapped) {
    uint64_t end = paddr + count;
    uint64_t mapped_end = paddr;
    for (size_t i = 0; i < vol->sm.pin_count; i++) {
        const apfs_pin *pin = &vol->sm.pins[i];
        if (!pin->shared || !overlaps(pin, paddr, count)) {
            continue;
        }
        if (pin->phys_block > paddr) {
            end = pin->phys_block < end ? pin->phys_block : end;
        } else if (pin->phys_block + pin->block_count > mapped_end) {
            mapped_end = pin->phys_block + pin->block_count;
        }
    }
    *out_is_mapped = mapped_end > paddr;
    if (*out_is_mapped) {
        return mapped_end < paddr + count ? mapped_end - paddr : count;
    }
    return end - paddr;
}

static apfs_pin *find_pin(const apfs_spaceman_state *sm, const apfs_extent *extent, bool shared) {
    for (size_t i = 0; i < sm->pin_count; i++) {
        apfs_pin *pin = &sm->pins[i];
        if (pin->phys_block == extent->phys_block && pin->block_count == extent->length / APFS_BLOCK_SIZE &&
            pin->shared == shared) {
            return pin;
        }
    }
    return nullptr;
}

int apfs_pin_extent(apfs_volume *vol, const apfs_extent *extent, bool shared) {
    if (vol->read_only) {
        return 0;
    }
    apfs_spaceman_state *sm = &vol->sm;
    apfs_pin *pin = find_pin(sm, extent, shared);
    if (pin) {
        pin->refcount++;
        return 0;
    }
    if (sm->pin_count == sm->pin_cap) {
        size_t cap = sm->pin_cap ? sm->pin_cap * 2u : 16u;
        apfs_pin *pins = realloc(sm->pins, cap * sizeof(*pins));
        if (!pins) {
            return -ENOMEM;
        }
        sm->pins = pins;
        sm->pin_cap = cap;
    }
    sm->pins[sm->pin_count++] = (apfs_pin){
        .phys_block = extent->phys_block,
        .block_count = extent->length / APFS_BLOCK_SIZE,
        .shared = shared,
        .refcount = 1u,
    };
    return 0;
}

int apfs_unpin_extent(apfs_volume *vol, const apfs_extent *extent, bool shared) {
    if (vol->read_only) {
        return 0;
    }
    apfs_spaceman_state *sm = &vol->sm;
    apfs_pin *pin = find_pin(sm, extent, shared);
    if (!pin) {
        return -ENOENT;
    }
    if (--pin->refcount == 0) {
        *pin = sm->pins[--sm->pin_count];
    }
    return 0;
}

static bool mark_released(apfs_reclaim *reclaim, apfs_sfq_entry entry) {
    uint32_t first = (uint32_t)(entry.paddr / APFS_BLOCKS_PER_CHUNK);
    uint32_t last = (uint32_t)((entry.paddr + entry.count - 1u) / APFS_BLOCKS_PER_CHUNK);
    for (uint32_t c = first; c <= last; c++) {
        if (!reclaim->blocks[c] && !(reclaim->blocks[c] = calloc(1u, APFS_BLOCK_SIZE))) {
            return false;
        }
    }
    while (entry.count > 0) {
        uint32_t c = (uint32_t)(entry.paddr / APFS_BLOCKS_PER_CHUNK);
        uint32_t bit = (uint32_t)(entry.paddr % APFS_BLOCKS_PER_CHUNK);
        uint32_t take = APFS_BLOCKS_PER_CHUNK - bit;
        if (entry.count < take) {
            take = (uint32_t)entry.count;
        }
        uint8_t *blocks = reclaim->blocks[c];
        uint32_t end = bit + take;
        while (bit < end && (bit & 7u)) {
            bit_set(blocks, bit++);
        }
        if (end - bit >= 8u) {
            memset(blocks + bit / 8u, 0xff, (end - bit) / 8u);
            bit = end & ~7u;
        }
        while (bit < end) {
            bit_set(blocks, bit++);
        }
        entry.paddr += take;
        entry.count -= take;
    }
    return true;
}

void apfs_sm_prepare_reclaim(apfs_volume *vol) {
    apfs_spaceman_state *sm = &vol->sm;
    apfs_reclaim *reclaim = &vol->reclaim;
    if (!sm->sfq_main_committed) {
        return;
    }
    reclaim->blocks = calloc(sm->chunk_count, sizeof(*reclaim->blocks));
    if (!reclaim->blocks) {
        return;
    }
    reclaim->chunk_count = sm->chunk_count;
    for (size_t i = 0; i < sm->sfq_main_committed; i++) {
        apfs_sfq_entry e = sm->sfq_main.items[i];
        if (e.xid <= vol->committed_xid && !apfs_sm_is_pinned(vol, e.paddr, e.count) && mark_released(reclaim, e)) {
            sm->sfq_main.items[i] = sm->sfq_main.items[reclaim->entries];
            sm->sfq_main.items[reclaim->entries++] = e;
        }
    }
}

void apfs_sm_finish_reclaim(apfs_volume *vol) {
    apfs_spaceman_state *sm = &vol->sm;
    apfs_reclaim *reclaim = &vol->reclaim;
    uint64_t freed = 0;
    for (size_t i = 0; i < reclaim->entries; i++) {
        freed += sm->sfq_main.items[i].count;
    }
    if (freed > vol->cache.bucket_count) {
        for (uint32_t i = 0; i < vol->cache.slot_count; i++) {
            const apfs_cache_slot *slot = &vol->cache.slots[i];
            uint64_t c = slot->paddr / APFS_BLOCKS_PER_CHUNK;
            uint32_t bit = (uint32_t)(slot->paddr % APFS_BLOCKS_PER_CHUNK);
            if (slot->valid && c < reclaim->chunk_count && reclaim->blocks[c] && bit_get(reclaim->blocks[c], bit)) {
                apfs_cache_invalidate(&vol->cache, slot->paddr);
            }
        }
    } else {
        for (size_t i = 0; i < reclaim->entries; i++) {
            const apfs_sfq_entry *e = &sm->sfq_main.items[i];
            for (uint64_t k = 0; k < e->count; k++) {
                apfs_cache_invalidate(&vol->cache, e->paddr + k);
            }
        }
    }
    if (reclaim->entries > 0) {
        sm->sfq_main_blocks -= freed;
        sm->sfq_main.len -= reclaim->entries;
        sm->sfq_main_committed -= reclaim->entries;
        memmove(sm->sfq_main.items, sm->sfq_main.items + reclaim->entries,
                sm->sfq_main.len * sizeof(*sm->sfq_main.items));
    }
    uint32_t first_data = sm->chunk_count > 1u ? 1u : 0u;
    for (uint32_t c = 0; c < reclaim->chunk_count; c++) {
        const uint8_t *blocks = reclaim->blocks[c];
        if (!blocks) {
            continue;
        }
        uint32_t released = 0;
        for (uint32_t i = 0; i < APFS_BLOCK_SIZE; i++) {
            sm->chunk_bitmaps[c][i] &= ~blocks[i];
            released += (uint32_t)__builtin_popcount(blocks[i]);
        }
        return_blocks(sm, c, released);
        sm->chunk_bm_dirty[c] = true;
        sm->cib_dirty[c / APFS_CHUNKS_PER_CIB] = true;
        if (c >= first_data && c < sm->data_cursor_chunk && sm->chunks[c].ci_free_count >= APFS_BLOCKS_PER_CHUNK / 4u) {
            sm->data_cursor_chunk = c;
            sm->data_cursor_bit = 0;
        }
    }
    clear_bitmaps(reclaim->blocks, reclaim->chunk_count);
    free(reclaim->blocks);
    *reclaim = (apfs_reclaim){};
}
