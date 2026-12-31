#include "apfs/apfs_internal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

enum {
    BTREE_MAX_DEPTH = 8,
    BTREE_MAX_KEYS_PER_NODE = 256,
};

static inline uint32_t omap_cache_idx(uint64_t oid) {
    return (uint32_t)((oid * 0x9E3779B97F4A7C15ULL) >> 52u);
}

static inline apfs_btinfo_cache *select_btinfo_cache(apfs_volume *vol, const apfs_btree_ctx *bctx, bool is_vol_tree) {
    switch (bctx->kind) {
    case APFS_BTREE_FSROOT:
        return &vol->bt_fsroot;
    case APFS_BTREE_EXTENTREF:
        return &vol->bt_extref;
    case APFS_BTREE_OMAP:
        return is_vol_tree ? &vol->bt_vol_omap : &vol->bt_nx_omap;
    default:
        return nullptr;
    }
}

int apfs_btree_keycmp(const apfs_btree_ctx *bctx, const void *a, uint16_t alen, const void *b, uint16_t blen) {
    switch (bctx->kind) {
    case APFS_BTREE_OMAP: {
        apfs_omap_key_t ka, kb;
        memcpy(&ka, a, sizeof(ka));
        memcpy(&kb, b, sizeof(kb));
        if (ka.ok_oid != kb.ok_oid) {
            return ka.ok_oid < kb.ok_oid ? -1 : 1;
        }
        if (ka.ok_xid != kb.ok_xid) {
            return ka.ok_xid < kb.ok_xid ? -1 : 1;
        }
        return 0;
    }
    case APFS_BTREE_EXTENTREF: {
        uint64_t ka, kb;
        memcpy(&ka, a, sizeof(ka));
        memcpy(&kb, b, sizeof(kb));
        uint64_t pa = apfs_jkey_oid(ka);
        uint64_t pb = apfs_jkey_oid(kb);
        if (pa != pb) {
            return pa < pb ? -1 : 1;
        }
        uint32_t ta = apfs_jkey_type(ka);
        uint32_t tb = apfs_jkey_type(kb);
        return (ta > tb) - (ta < tb);
    }
    case APFS_BTREE_FSROOT: {
        uint64_t ha, hb;
        memcpy(&ha, a, sizeof(ha));
        memcpy(&hb, b, sizeof(hb));
        uint64_t oa = apfs_jkey_oid(ha);
        uint64_t ob = apfs_jkey_oid(hb);
        if (oa != ob) {
            return oa < ob ? -1 : 1;
        }
        uint32_t ta = apfs_jkey_type(ha);
        uint32_t tb = apfs_jkey_type(hb);
        if (ta != tb) {
            return ta < tb ? -1 : 1;
        }
        switch (ta) {
        case APFS_TYPE_DIR_REC: {
            if (alen < 12u || blen < 12u) {
                return (alen > blen) - (alen < blen);
            }
            uint32_t nlha = 0, nlhb = 0;
            memcpy(&nlha, (const uint8_t *)a + 8, sizeof(nlha));
            memcpy(&nlhb, (const uint8_t *)b + 8, sizeof(nlhb));
            uint32_t hash_a = nlha >> APFS_J_DREC_HASH_SHIFT;
            uint32_t hash_b = nlhb >> APFS_J_DREC_HASH_SHIFT;
            if (hash_a != hash_b) {
                return hash_a < hash_b ? -1 : 1;
            }
            size_t la = nlha & APFS_J_DREC_LEN_MASK;
            size_t lb = nlhb & APFS_J_DREC_LEN_MASK;
            if (12u + la > alen) {
                la = alen - 12u;
            }
            if (12u + lb > blen) {
                lb = blen - 12u;
            }
            if (la > 0 && ((const uint8_t *)a)[12 + la - 1] == '\0') {
                la--;
            }
            if (lb > 0 && ((const uint8_t *)b)[12 + lb - 1] == '\0') {
                lb--;
            }
            // Apple APFS sorts DIR_REC B-tree keys strictly by (hash, raw UTF-8) for total order;
            // case/normalization equivalence is resolved by scanning the matching 22-bit hash bucket.
            size_t m = la < lb ? la : lb;
            int r = memcmp((const uint8_t *)a + 12, (const uint8_t *)b + 12, m);
            if (r != 0) {
                return r;
            }
            return (la > lb) - (la < lb);
        }
        case APFS_TYPE_XATTR: {
            if (alen < 10u || blen < 10u) {
                return (alen > blen) - (alen < blen);
            }
            uint16_t la = 0, lb = 0;
            memcpy(&la, (const uint8_t *)a + 8, sizeof(la));
            memcpy(&lb, (const uint8_t *)b + 8, sizeof(lb));
            if (10u + la > alen) {
                la = (uint16_t)(alen - 10u);
            }
            if (10u + lb > blen) {
                lb = (uint16_t)(blen - 10u);
            }
            if (la > 0 && ((const uint8_t *)a)[10 + la - 1] == '\0') {
                la--;
            }
            if (lb > 0 && ((const uint8_t *)b)[10 + lb - 1] == '\0') {
                lb--;
            }
            uint16_t m = la < lb ? la : lb;
            int r = memcmp((const uint8_t *)a + 10, (const uint8_t *)b + 10, m);
            if (r != 0) {
                return r;
            }
            return (la > lb) - (la < lb);
        }
        case APFS_TYPE_SIBLING_LINK:
        case APFS_TYPE_FILE_EXTENT: {
            if (alen < 16u || blen < 16u) {
                return (alen > blen) - (alen < blen);
            }
            uint64_t va = 0, vb = 0;
            memcpy(&va, (const uint8_t *)a + 8, sizeof(va));
            memcpy(&vb, (const uint8_t *)b + 8, sizeof(vb));
            return (va > vb) - (va < vb);
        }
        default:
            return 0;
        }
    }
    default: {
        uint16_t m = alen < blen ? alen : blen;
        int r = memcmp(a, b, m);
        if (r != 0) {
            return r;
        }
        return (alen > blen) - (alen < blen);
    }
    }
}

typedef struct {
    const uint8_t *k;
    const uint8_t *v;
    uint16_t kl;
    uint16_t vl;
} node_entry_view;

static inline void node_get_entry(const uint8_t *page, const apfs_btree_ctx *bctx, uint32_t idx, node_entry_view *out) {
    const apfs_btree_node_phys_t *node = (const apfs_btree_node_phys_t *)page;
    bool is_root = (node->btn_flags & APFS_BTNODE_ROOT) != 0;
    bool is_leaf = (node->btn_flags & APFS_BTNODE_LEAF) != 0;
    bool fixed = (node->btn_flags & APFS_BTNODE_FIXED_KV_SIZE) != 0;
    uint32_t kbase = (uint32_t)sizeof(apfs_btree_node_phys_t) + node->btn_table_space.off + node->btn_table_space.len;
    uint32_t vbase = APFS_BLOCK_SIZE - (is_root ? (uint32_t)sizeof(apfs_btree_info_t) : 0u);
    if (fixed) {
        apfs_kvoff_t kv;
        memcpy(&kv, page + sizeof(apfs_btree_node_phys_t) + node->btn_table_space.off + idx * sizeof(kv), sizeof(kv));
        out->k = page + kbase + kv.k;
        out->kl = (uint16_t)sizeof(apfs_omap_key_t);
        if (kv.v == APFS_BTOFFSET_INVALID) {
            out->v = nullptr;
            out->vl = 0;
        } else {
            out->v = page + vbase - kv.v;
            out->vl = is_leaf ? (bctx->kind == APFS_BTREE_OMAP ? (uint16_t)sizeof(apfs_omap_val_t) : 8u) : 8u;
        }
    } else {
        apfs_kvloc_t kv;
        memcpy(&kv, page + sizeof(apfs_btree_node_phys_t) + node->btn_table_space.off + idx * sizeof(kv), sizeof(kv));
        out->k = page + kbase + kv.k.off;
        out->kl = kv.k.len;
        if (kv.v.off == APFS_BTOFFSET_INVALID) {
            out->v = nullptr;
            out->vl = 0;
        } else {
            out->v = page + vbase - kv.v.off;
            out->vl = kv.v.len;
        }
    }
}

static uint32_t node_search(const uint8_t *page, const apfs_btree_ctx *bctx, const void *key, uint16_t klen,
                            bool *out_exact) {
    const apfs_btree_node_phys_t *node = (const apfs_btree_node_phys_t *)page;
    uint32_t lo = 0;
    uint32_t hi = node->btn_nkeys;
    *out_exact = false;
    if (hi == 0) {
        return 0;
    }
    const uint8_t *toc = page + sizeof(apfs_btree_node_phys_t) + node->btn_table_space.off;
    const uint8_t *kbase = toc + node->btn_table_space.len;

    if (bctx->kind == APFS_BTREE_FSROOT && (node->btn_flags & APFS_BTNODE_FIXED_KV_SIZE) == 0 && klen >= 8u) {
        uint64_t hb = 0;
        memcpy(&hb, key, sizeof(hb));
        uint64_t ob = apfs_jkey_oid(hb);
        uint32_t tb = apfs_jkey_type(hb);
        uint32_t hash_b = 0;
        uint64_t vb64 = 0;
        if (tb == APFS_TYPE_DIR_REC && klen >= 12u) {
            uint32_t nlhb = 0;
            memcpy(&nlhb, (const uint8_t *)key + 8, sizeof(nlhb));
            hash_b = nlhb >> APFS_J_DREC_HASH_SHIFT;
        } else if ((tb == APFS_TYPE_FILE_EXTENT || tb == APFS_TYPE_SIBLING_LINK) && klen >= 16u) {
            memcpy(&vb64, (const uint8_t *)key + 8, sizeof(vb64));
        }

        while (lo < hi) {
            uint32_t mid = lo + ((hi - lo) >> 1);
            apfs_kvloc_t kv;
            memcpy(&kv, toc + mid * sizeof(kv), sizeof(kv));
            const uint8_t *ka = kbase + kv.k.off;
            uint64_t ha = 0;
            memcpy(&ha, ka, sizeof(ha));
            uint64_t oa = apfs_jkey_oid(ha);
            if (oa != ob) {
                if (oa < ob) {
                    lo = mid + 1u;
                } else {
                    hi = mid;
                }
                continue;
            }
            uint32_t ta = apfs_jkey_type(ha);
            if (ta != tb) {
                if (ta < tb) {
                    lo = mid + 1u;
                } else {
                    hi = mid;
                }
                continue;
            }
            int cmp = 0;
            if (tb == APFS_TYPE_DIR_REC) {
                if (kv.k.len >= 12u && klen >= 12u) {
                    uint32_t nlha = 0;
                    memcpy(&nlha, ka + 8, sizeof(nlha));
                    uint32_t hash_a = nlha >> APFS_J_DREC_HASH_SHIFT;
                    if (hash_a != hash_b) {
                        if (hash_a < hash_b) {
                            lo = mid + 1u;
                        } else {
                            hi = mid;
                        }
                        continue;
                    }
                }
                cmp = apfs_btree_keycmp(bctx, ka, kv.k.len, key, klen);
            } else if (tb == APFS_TYPE_FILE_EXTENT || tb == APFS_TYPE_SIBLING_LINK) {
                if (kv.k.len >= 16u && klen >= 16u) {
                    uint64_t va64 = 0;
                    memcpy(&va64, ka + 8, sizeof(va64));
                    cmp = (va64 > vb64) - (va64 < vb64);
                } else {
                    cmp = (kv.k.len > klen) - (kv.k.len < klen);
                }
            } else if (tb == APFS_TYPE_XATTR) {
                cmp = apfs_btree_keycmp(bctx, ka, kv.k.len, key, klen);
            }
            if (cmp < 0) {
                lo = mid + 1u;
            } else if (cmp > 0) {
                hi = mid;
            } else {
                *out_exact = true;
                return mid;
            }
        }
        return lo;
    }

    if (bctx->kind == APFS_BTREE_OMAP && (node->btn_flags & APFS_BTNODE_FIXED_KV_SIZE) != 0) {
        apfs_omap_key_t kb;
        memcpy(&kb, key, sizeof(kb));
        while (lo < hi) {
            uint32_t mid = lo + ((hi - lo) >> 1);
            apfs_kvoff_t kv;
            memcpy(&kv, toc + mid * sizeof(kv), sizeof(kv));
            apfs_omap_key_t ka;
            memcpy(&ka, kbase + kv.k, sizeof(ka));
            if (ka.ok_oid != kb.ok_oid) {
                if (ka.ok_oid < kb.ok_oid) {
                    lo = mid + 1u;
                } else {
                    hi = mid;
                }
            } else if (ka.ok_xid != kb.ok_xid) {
                if (ka.ok_xid < kb.ok_xid) {
                    lo = mid + 1u;
                } else {
                    hi = mid;
                }
            } else {
                *out_exact = true;
                return mid;
            }
        }
        return lo;
    }

    if (bctx->kind == APFS_BTREE_EXTENTREF && (node->btn_flags & APFS_BTNODE_FIXED_KV_SIZE) == 0 && klen >= 8u) {
        uint64_t kb = 0;
        memcpy(&kb, key, sizeof(kb));
        uint64_t pb = apfs_jkey_oid(kb);
        uint32_t tb = apfs_jkey_type(kb);
        while (lo < hi) {
            uint32_t mid = lo + ((hi - lo) >> 1);
            apfs_kvloc_t kv;
            memcpy(&kv, toc + mid * sizeof(kv), sizeof(kv));
            uint64_t ka = 0;
            memcpy(&ka, kbase + kv.k.off, sizeof(ka));
            uint64_t pa = apfs_jkey_oid(ka);
            if (pa != pb) {
                if (pa < pb) {
                    lo = mid + 1u;
                } else {
                    hi = mid;
                }
            } else {
                uint32_t ta = apfs_jkey_type(ka);
                if (ta < tb) {
                    lo = mid + 1u;
                } else if (ta > tb) {
                    hi = mid;
                } else {
                    *out_exact = true;
                    return mid;
                }
            }
        }
        return lo;
    }

    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        node_entry_view ev;
        node_get_entry(page, bctx, mid, &ev);
        int cmp = apfs_btree_keycmp(bctx, ev.k, ev.kl, key, klen);
        if (cmp < 0) {
            lo = mid + 1u;
        } else if (cmp > 0) {
            hi = mid;
        } else {
            *out_exact = true;
            return mid;
        }
    }
    return lo;
}

static int resolve_node_paddr(apfs_volume *vol, const apfs_btree_ctx *bctx, uint64_t oid, uint64_t *out_paddr) {
    if (!bctx->is_virtual) {
        *out_paddr = oid;
        return 0;
    }
    uint32_t idx = omap_cache_idx(oid);
    apfs_omap_cache_entry *ce = &vol->omap_cache[idx];
    if (vol->read_only) {
        os_unfair_lock *lock = &vol->omap_locks[idx & 15u];
        os_unfair_lock_lock(lock);
        bool hit = ce->oid == oid;
        uint64_t paddr = ce->paddr;
        os_unfair_lock_unlock(lock);
        if (hit) {
            *out_paddr = paddr;
            return 0;
        }
        uint64_t xid = 0;
        int err = apfs_omap_lookup(vol, vol->vol_omap.om_tree_oid, oid, vol->committed_xid, out_paddr, &xid);
        if (err == 0) {
            os_unfair_lock_lock(lock);
            ce->oid = oid;
            ce->paddr = *out_paddr;
            os_unfair_lock_unlock(lock);
        }
        return err;
    }
    if (ce->oid == oid) {
        *out_paddr = ce->paddr;
        return 0;
    }
    uint64_t xid = 0;
    int err = apfs_omap_lookup(vol, vol->vol_omap.om_tree_oid, oid, vol->tx_xid, out_paddr, &xid);
    if (err == 0) {
        ce->oid = oid;
        ce->paddr = *out_paddr;
    }
    return err;
}

static int vol_omap_set_oid(apfs_volume *vol, uint64_t oid, uint64_t paddr) {
    uint64_t tree = vol->vol_omap.om_tree_oid;
    int err = apfs_omap_set(vol, &tree, oid, paddr, true);
    vol->vol_omap.om_tree_oid = tree;
    vol->vol_omap_dirty = true;
    if (err == 0) {
        apfs_omap_cache_entry *ce = &vol->omap_cache[omap_cache_idx(oid)];
        ce->oid = oid;
        ce->paddr = paddr;
    }
    return err;
}

static int vol_omap_del_oid(apfs_volume *vol, uint64_t oid) {
    uint64_t tree = vol->vol_omap.om_tree_oid;
    int err = apfs_omap_del(vol, &tree, oid, true);
    vol->vol_omap.om_tree_oid = tree;
    vol->vol_omap_dirty = true;
    apfs_omap_cache_entry *ce = &vol->omap_cache[omap_cache_idx(oid)];
    if (ce->oid == oid) {
        ce->oid = 0;
        ce->paddr = 0;
    }
    return err;
}

int apfs_omap_lookup(apfs_volume *vol, uint64_t omap_tree_paddr, uint64_t oid, uint64_t max_xid, uint64_t *out_paddr,
                     uint64_t *out_xid) {
    apfs_btree_ctx bctx = {
        .kind = APFS_BTREE_OMAP,
        .root_oid = omap_tree_paddr,
        .is_virtual = false,
        .fixed_kv = true,
    };
    apfs_omap_key_t target = {.ok_oid = oid, .ok_xid = max_xid};
    uint64_t cur_paddr = omap_tree_paddr;

    for (int depth = 0; depth < BTREE_MAX_DEPTH; depth++) {
        uint8_t *page = nullptr;
        uint32_t slot = 0;
        int err = apfs_cache_get(vol, cur_paddr, true, &page, &slot);
        if (err != 0) {
            return err;
        }
        const apfs_btree_node_phys_t *node = (const apfs_btree_node_phys_t *)page;
        if (node->btn_nkeys == 0) {
            apfs_cache_release(&vol->cache, slot);
            return -ENOENT;
        }
        bool exact = false;
        uint32_t pos = node_search(page, &bctx, &target, sizeof(target), &exact);
        if ((node->btn_flags & APFS_BTNODE_LEAF) != 0) {
            uint32_t idx = exact ? pos : (pos > 0 ? pos - 1u : UINT32_MAX);
            if (idx == UINT32_MAX) {
                apfs_cache_release(&vol->cache, slot);
                return -ENOENT;
            }
            node_entry_view ev;
            node_get_entry(page, &bctx, idx, &ev);
            apfs_omap_key_t fk;
            apfs_omap_val_t fv;
            memcpy(&fk, ev.k, sizeof(fk));
            memcpy(&fv, ev.v, sizeof(fv));
            apfs_cache_release(&vol->cache, slot);
            if (fk.ok_oid != oid) {
                return -ENOENT;
            }
            *out_paddr = (uint64_t)fv.ov_paddr;
            if (out_xid) {
                *out_xid = fk.ok_xid;
            }
            return 0;
        }
        uint32_t cidx = exact ? pos : (pos > 0 ? pos - 1u : 0u);
        node_entry_view ev;
        node_get_entry(page, &bctx, cidx, &ev);
        memcpy(&cur_paddr, ev.v, sizeof(cur_paddr));
        apfs_cache_release(&vol->cache, slot);
    }
    return -EIO;
}

int apfs_btree_lookup_with_next(apfs_volume *vol, const apfs_btree_ctx *bctx, const void *key, uint16_t klen,
                                void *val_buf, uint16_t *io_vlen, uint64_t *out_next_jkey) {
    uint64_t cur_oid = bctx->root_oid;
    bool is_rightmost = true;
    for (int depth = 0; depth < BTREE_MAX_DEPTH; depth++) {
        uint64_t paddr = 0;
        int err = resolve_node_paddr(vol, bctx, cur_oid, &paddr);
        if (err != 0) {
            return err;
        }
        uint8_t *page = nullptr;
        uint32_t slot = 0;
        err = apfs_cache_get(vol, paddr, true, &page, &slot);
        if (err != 0) {
            return err;
        }
        const apfs_btree_node_phys_t *node = (const apfs_btree_node_phys_t *)page;
        if (node->btn_nkeys == 0) {
            apfs_cache_release(&vol->cache, slot);
            return -ENOENT;
        }
        bool exact = false;
        uint32_t pos = node_search(page, bctx, key, klen, &exact);
        if ((node->btn_flags & APFS_BTNODE_LEAF) != 0) {
            if (!exact) {
                apfs_cache_release(&vol->cache, slot);
                return -ENOENT;
            }
            node_entry_view ev;
            node_get_entry(page, bctx, pos, &ev);
            if (val_buf && io_vlen) {
                if (ev.vl > *io_vlen) {
                    *io_vlen = ev.vl;
                    apfs_cache_release(&vol->cache, slot);
                    return -ERANGE;
                }
                if (ev.vl > 0) {
                    memcpy(val_buf, ev.v, ev.vl);
                }
                *io_vlen = ev.vl;
            } else if (io_vlen) {
                *io_vlen = ev.vl;
            }
            if (out_next_jkey) {
                if (pos + 1u < node->btn_nkeys) {
                    node_entry_view nev;
                    node_get_entry(page, bctx, pos + 1u, &nev);
                    if (nev.kl >= sizeof(uint64_t)) {
                        memcpy(out_next_jkey, nev.k, sizeof(uint64_t));
                    } else {
                        *out_next_jkey = 0;
                    }
                } else {
                    *out_next_jkey = is_rightmost ? UINT64_MAX : 0;
                }
            }
            apfs_cache_release(&vol->cache, slot);
            return 0;
        }
        uint32_t cidx = exact ? pos : (pos > 0 ? pos - 1u : 0u);
        if (cidx + 1u < node->btn_nkeys) {
            is_rightmost = false;
        }
        node_entry_view ev;
        node_get_entry(page, bctx, cidx, &ev);
        memcpy(&cur_oid, ev.v, sizeof(cur_oid));
        apfs_cache_release(&vol->cache, slot);
    }
    return -EIO;
}

int apfs_btree_lookup(apfs_volume *vol, const apfs_btree_ctx *bctx, const void *key, uint16_t klen, void *val_buf,
                      uint16_t *io_vlen) {
    return apfs_btree_lookup_with_next(vol, bctx, key, klen, val_buf, io_vlen, nullptr);
}

static inline bool drec_key_in_bucket(const uint8_t *k, uint16_t kl, uint64_t dir_ino, uint32_t hash) {
    if (kl < 12u) {
        return false;
    }
    uint64_t hdr = 0;
    memcpy(&hdr, k, sizeof(hdr));
    if (apfs_jkey_oid(hdr) != dir_ino || apfs_jkey_type(hdr) != APFS_TYPE_DIR_REC) {
        return false;
    }
    uint32_t nlh = 0;
    memcpy(&nlh, k + 8, sizeof(nlh));
    return (nlh >> APFS_J_DREC_HASH_SHIFT) == hash;
}

static inline bool drec_key_name_matches(const uint8_t *k, uint16_t kl, const char *name, size_t name_len,
                                         bool case_insensitive) {
    uint32_t nlh = 0;
    memcpy(&nlh, k + 8, sizeof(nlh));
    size_t slen = nlh & APFS_J_DREC_LEN_MASK;
    if (12u + slen > kl) {
        slen = kl - 12u;
    }
    if (slen > 0 && k[12 + slen - 1u] == '\0') {
        slen--;
    }
    return apfs_name_cmp((const char *)(k + 12), slen, name, name_len, case_insensitive) == 0;
}

static void copy_drec_result(const node_entry_view *ev, uint8_t *out_key, uint16_t *out_klen, uint8_t *out_val,
                             uint16_t *io_vlen) {
    if (out_key && out_klen) {
        memcpy(out_key, ev->k, ev->kl);
        *out_klen = ev->kl;
    }
    if (out_val && io_vlen) {
        uint16_t c = ev->vl < *io_vlen ? ev->vl : *io_vlen;
        if (c > 0) {
            memcpy(out_val, ev->v, c);
        }
        *io_vlen = ev->vl;
    }
}

typedef struct {
    uint64_t dir_ino;
    uint32_t target_hash;
    const char *name;
    size_t name_len;
    bool case_insensitive;
    bool found;
    uint8_t key_buf[sizeof(apfs_j_drec_hashed_key_t) + APFS_NAME_MAX + 1];
    uint16_t key_len;
    uint8_t val_buf[128];
    uint16_t val_len;
} drec_fallback_ctx;

static int drec_fallback_cb(const void *key, uint16_t klen, const void *val, uint16_t vlen, void *vctx) {
    drec_fallback_ctx *ctx = (drec_fallback_ctx *)vctx;
    if (!drec_key_in_bucket((const uint8_t *)key, klen, ctx->dir_ino, ctx->target_hash)) {
        return 1;
    }
    if (drec_key_name_matches((const uint8_t *)key, klen, ctx->name, ctx->name_len, ctx->case_insensitive)) {
        ctx->found = true;
        ctx->key_len = klen <= sizeof(ctx->key_buf) ? klen : (uint16_t)sizeof(ctx->key_buf);
        memcpy(ctx->key_buf, key, ctx->key_len);
        ctx->val_len = vlen <= sizeof(ctx->val_buf) ? vlen : (uint16_t)sizeof(ctx->val_buf);
        memcpy(ctx->val_buf, val, ctx->val_len);
        return 1;
    }
    return 0;
}

int apfs_btree_lookup_drec(apfs_volume *vol, const apfs_btree_ctx *bctx, const void *raw_key, uint16_t raw_klen,
                           uint64_t dir_ino, uint32_t hash, const char *name, size_t name_len, uint8_t *out_key,
                           uint16_t *out_klen, uint8_t *out_val, uint16_t *io_vlen) {
    uint64_t cur_oid = bctx->root_oid;
    for (int depth = 0; depth < BTREE_MAX_DEPTH; depth++) {
        uint64_t paddr = 0;
        int err = resolve_node_paddr(vol, bctx, cur_oid, &paddr);
        if (err != 0) {
            return err;
        }
        uint8_t *page = nullptr;
        uint32_t slot = 0;
        err = apfs_cache_get(vol, paddr, true, &page, &slot);
        if (err != 0) {
            return err;
        }
        const apfs_btree_node_phys_t *node = (const apfs_btree_node_phys_t *)page;
        if (node->btn_nkeys == 0) {
            apfs_cache_release(&vol->cache, slot);
            return -ENOENT;
        }
        bool exact = false;
        uint32_t pos = node_search(page, bctx, raw_key, raw_klen, &exact);
        if ((node->btn_flags & APFS_BTNODE_LEAF) == 0) {
            uint32_t cidx = exact ? pos : (pos > 0 ? pos - 1u : 0u);
            node_entry_view ev;
            node_get_entry(page, bctx, cidx, &ev);
            memcpy(&cur_oid, ev.v, sizeof(cur_oid));
            apfs_cache_release(&vol->cache, slot);
            continue;
        }
        if (exact) {
            node_entry_view ev;
            node_get_entry(page, bctx, pos, &ev);
            copy_drec_result(&ev, out_key, out_klen, out_val, io_vlen);
            apfs_cache_release(&vol->cache, slot);
            return 0;
        }

        bool hit_left_edge = (pos == 0);
        for (uint32_t i = pos; i > 0; i--) {
            node_entry_view ev;
            node_get_entry(page, bctx, i - 1u, &ev);
            if (!drec_key_in_bucket(ev.k, ev.kl, dir_ino, hash)) {
                break;
            }
            if (drec_key_name_matches(ev.k, ev.kl, name, name_len, bctx->case_insensitive)) {
                copy_drec_result(&ev, out_key, out_klen, out_val, io_vlen);
                apfs_cache_release(&vol->cache, slot);
                return 0;
            }
            if (i == 1u) {
                hit_left_edge = true;
            }
        }
        bool hit_right_edge = (pos == node->btn_nkeys);
        for (uint32_t i = pos; i < node->btn_nkeys; i++) {
            node_entry_view ev;
            node_get_entry(page, bctx, i, &ev);
            if (!drec_key_in_bucket(ev.k, ev.kl, dir_ino, hash)) {
                break;
            }
            if (drec_key_name_matches(ev.k, ev.kl, name, name_len, bctx->case_insensitive)) {
                copy_drec_result(&ev, out_key, out_klen, out_val, io_vlen);
                apfs_cache_release(&vol->cache, slot);
                return 0;
            }
            if (i + 1u == node->btn_nkeys) {
                hit_right_edge = true;
            }
        }
        bool is_root = (node->btn_flags & APFS_BTNODE_ROOT) != 0;
        apfs_cache_release(&vol->cache, slot);

        if ((!hit_left_edge && !hit_right_edge) || is_root) {
            return -ENOENT;
        }

        uint8_t sk[16];
        apfs_j_drec_hashed_key_t *sdk = (apfs_j_drec_hashed_key_t *)sk;
        sdk->hdr.obj_id_and_type = apfs_make_jkey(dir_ino, APFS_TYPE_DIR_REC);
        sdk->name_len_and_hash = (hash << APFS_J_DREC_HASH_SHIFT) | 1u;
        sk[12] = '\0';

        drec_fallback_ctx fctx = {
            .dir_ino = dir_ino,
            .target_hash = hash,
            .name = name,
            .name_len = name_len,
            .case_insensitive = bctx->case_insensitive,
            .found = false,
        };
        err = apfs_btree_scan(vol, bctx, sk, 13u, drec_fallback_cb, &fctx);
        if (err != 0) {
            return err;
        }
        if (!fctx.found) {
            return -ENOENT;
        }
        if (out_key && out_klen) {
            memcpy(out_key, fctx.key_buf, fctx.key_len);
            *out_klen = fctx.key_len;
        }
        if (out_val && io_vlen) {
            uint16_t c = fctx.val_len < *io_vlen ? fctx.val_len : *io_vlen;
            memcpy(out_val, fctx.val_buf, c);
            *io_vlen = fctx.val_len;
        }
        return 0;
    }
    return -EIO;
}

static int lookup_le_recursive(apfs_volume *vol, const apfs_btree_ctx *bctx, uint64_t oid, const void *key,
                               uint16_t klen, void *out_key, uint16_t *io_klen, void *val_buf, uint16_t *io_vlen) {
    uint64_t paddr = 0;
    int err = resolve_node_paddr(vol, bctx, oid, &paddr);
    if (err != 0) {
        return err;
    }
    uint8_t *page = nullptr;
    uint32_t slot = 0;
    err = apfs_cache_get(vol, paddr, true, &page, &slot);
    if (err != 0) {
        return err;
    }

    const apfs_btree_node_phys_t *node = (const apfs_btree_node_phys_t *)page;
    if (node->btn_nkeys == 0) {
        apfs_cache_release(&vol->cache, slot);
        return -ENOENT;
    }
    bool exact = false;
    uint32_t pos = node_search(page, bctx, key, klen, &exact);
    if ((node->btn_flags & APFS_BTNODE_LEAF) != 0) {
        uint32_t idx = exact ? pos : (pos > 0 ? pos - 1u : UINT32_MAX);
        if (idx == UINT32_MAX) {
            apfs_cache_release(&vol->cache, slot);
            return -ENOENT;
        }
        node_entry_view ev;
        node_get_entry(page, bctx, idx, &ev);
        memcpy(out_key, ev.k, ev.kl < *io_klen ? ev.kl : *io_klen);
        *io_klen = ev.kl;
        memcpy(val_buf, ev.v, ev.vl < *io_vlen ? ev.vl : *io_vlen);
        *io_vlen = ev.vl;
        apfs_cache_release(&vol->cache, slot);
        return 0;
    }
    uint32_t cidx = exact ? pos : (pos > 0 ? pos - 1u : 0u);
    node_entry_view ev;
    node_get_entry(page, bctx, cidx, &ev);
    uint64_t child_oid = 0;
    memcpy(&child_oid, ev.v, sizeof(child_oid));
    uint64_t prev_child_oid = 0;
    if (cidx > 0) {
        node_entry_view pev;
        node_get_entry(page, bctx, cidx - 1u, &pev);
        memcpy(&prev_child_oid, pev.v, sizeof(prev_child_oid));
    }
    apfs_cache_release(&vol->cache, slot);
    err = lookup_le_recursive(vol, bctx, child_oid, key, klen, out_key, io_klen, val_buf, io_vlen);
    if (err == -ENOENT && cidx > 0) {
        return lookup_le_recursive(vol, bctx, prev_child_oid, key, klen, out_key, io_klen, val_buf, io_vlen);
    }
    return err;
}

int apfs_btree_lookup_le(apfs_volume *vol, const apfs_btree_ctx *bctx, const void *key, uint16_t klen, void *out_key,
                         uint16_t *io_klen, void *val_buf, uint16_t *io_vlen) {
    return lookup_le_recursive(vol, bctx, bctx->root_oid, key, klen, out_key, io_klen, val_buf, io_vlen);
}

static int scan_recursive(apfs_volume *vol, const apfs_btree_ctx *bctx, uint64_t oid, const void *start_key,
                          uint16_t start_klen, bool use_start, apfs_btree_iter_fn cb, void *ctx) {
    uint64_t paddr = 0;
    int err = resolve_node_paddr(vol, bctx, oid, &paddr);
    if (err != 0) {
        return err;
    }
    uint8_t *page = nullptr;
    uint32_t slot = 0;
    err = apfs_cache_get(vol, paddr, true, &page, &slot);
    if (err != 0) {
        return err;
    }

    const apfs_btree_node_phys_t *node = (const apfs_btree_node_phys_t *)page;
    uint32_t nkeys = node->btn_nkeys;
    if (nkeys == 0) {
        apfs_cache_release(&vol->cache, slot);
        return 0;
    }
    uint32_t start_idx = 0;
    if (use_start && start_key) {
        bool exact = false;
        uint32_t pos = node_search(page, bctx, start_key, start_klen, &exact);
        if ((node->btn_flags & APFS_BTNODE_LEAF) != 0) {
            start_idx = pos;
        } else {
            start_idx = exact ? pos : (pos > 0 ? pos - 1u : 0u);
        }
    }
    if ((node->btn_flags & APFS_BTNODE_LEAF) != 0) {
        int res = 0;
        for (uint32_t i = start_idx; i < nkeys; i++) {
            node_entry_view ev;
            node_get_entry(page, bctx, i, &ev);
            res = cb(ev.k, ev.kl, ev.v, ev.vl, ctx);
            if (res != 0) {
                break;
            }
        }
        apfs_cache_release(&vol->cache, slot);
        return res;
    }
    if (vol->read_only) {
        uint32_t count = nkeys - start_idx;
        uint64_t stack_children[BTREE_MAX_KEYS_PER_NODE];
        uint64_t *children = stack_children;
        if (count > BTREE_MAX_KEYS_PER_NODE) {
            children = malloc((size_t)count * sizeof(*children));
            if (!children) {
                apfs_cache_release(&vol->cache, slot);
                return -ENOMEM;
            }
        }
        for (uint32_t i = 0; i < count; i++) {
            node_entry_view ev;
            node_get_entry(page, bctx, start_idx + i, &ev);
            memcpy(&children[i], ev.v, sizeof(children[i]));
        }
        apfs_cache_release(&vol->cache, slot);
        int res = 0;
        for (uint32_t i = 0; i < count; i++) {
            res = scan_recursive(vol, bctx, children[i], start_key, start_klen, use_start && i == 0, cb, ctx);
            if (res != 0) {
                break;
            }
        }
        if (children != stack_children) {
            free(children);
        }
        return res;
    }
    apfs_cache_pin(&vol->cache, slot);
    int res = 0;
    for (uint32_t i = start_idx; i < nkeys; i++) {
        node_entry_view ev;
        node_get_entry(page, bctx, i, &ev);
        uint64_t child_oid = 0;
        memcpy(&child_oid, ev.v, sizeof(child_oid));
        res = scan_recursive(vol, bctx, child_oid, start_key, start_klen, use_start && i == start_idx, cb, ctx);
        if (res != 0) {
            break;
        }
    }
    apfs_cache_unpin(&vol->cache, slot);
    return res;
}

int apfs_btree_scan(apfs_volume *vol, const apfs_btree_ctx *bctx, const void *start_key, uint16_t start_klen,
                    apfs_btree_iter_fn cb, void *ctx) {
    int r = scan_recursive(vol, bctx, bctx->root_oid, start_key, start_klen, start_key != nullptr, cb, ctx);
    return r > 0 ? 0 : r;
}

typedef struct {
    uint8_t *kbuf;
    uint8_t *vbuf;
    uint32_t k_off[BTREE_MAX_KEYS_PER_NODE + 1];
    uint16_t k_len[BTREE_MAX_KEYS_PER_NODE + 1];
    uint32_t v_off[BTREE_MAX_KEYS_PER_NODE + 1];
    uint16_t v_len[BTREE_MAX_KEYS_PER_NODE + 1];
    uint32_t nkeys;
    uint32_t kused;
    uint32_t vused;
} node_builder;

static void nb_init(node_builder *nb, uint8_t *kbuf, uint8_t *vbuf) {
    nb->kbuf = kbuf;
    nb->vbuf = vbuf;
    nb->nkeys = 0;
    nb->kused = 0;
    nb->vused = 0;
}

static int nb_unpack(node_builder *nb, const uint8_t *page, const apfs_btree_ctx *bctx) {
    const apfs_btree_node_phys_t *node = (const apfs_btree_node_phys_t *)page;
    if (node->btn_nkeys > BTREE_MAX_KEYS_PER_NODE) {
        return -EIO;
    }
    nb->nkeys = 0;
    nb->kused = 0;
    nb->vused = 0;
    for (uint32_t i = 0; i < node->btn_nkeys; i++) {
        node_entry_view ev;
        node_get_entry(page, bctx, i, &ev);
        if (nb->kused + ev.kl > 4096u || nb->vused + ev.vl > 4096u) {
            return -EIO;
        }
        nb->k_off[i] = nb->kused;
        nb->k_len[i] = ev.kl;
        memcpy(nb->kbuf + nb->kused, ev.k, ev.kl);
        nb->kused += ev.kl;
        nb->v_off[i] = nb->vused;
        nb->v_len[i] = ev.vl;
        if (ev.vl > 0) {
            memcpy(nb->vbuf + nb->vused, ev.v, ev.vl);
            nb->vused += ev.vl;
        }
        nb->nkeys++;
    }
    return 0;
}

static uint16_t calc_fixed_toc_len(bool is_root, bool is_leaf, apfs_btree_kind kind) {
    uint32_t avail = APFS_BLOCK_SIZE - (uint32_t)sizeof(apfs_btree_node_phys_t) -
                     (is_root ? (uint32_t)sizeof(apfs_btree_info_t) : 0u);
    uint32_t ksz = (uint32_t)sizeof(apfs_omap_key_t);
    uint32_t vsz = (is_leaf && kind == APFS_BTREE_OMAP) ? (uint32_t)sizeof(apfs_omap_val_t) : 8u;
    uint32_t max_keys = avail / ((uint32_t)sizeof(apfs_kvoff_t) + ksz + vsz);
    uint32_t toc_len = (max_keys * (uint32_t)sizeof(apfs_kvoff_t) + 63u) & ~63u;
    return (uint16_t)toc_len;
}

static bool nb_fits(const node_builder *nb, uint32_t start, uint32_t count, bool is_root, bool fixed, bool is_leaf,
                    apfs_btree_kind kind) {
    uint32_t toc_len = 0;
    if (fixed) {
        toc_len = calc_fixed_toc_len(is_root, is_leaf, kind);
        if (count * sizeof(apfs_kvoff_t) > toc_len) {
            return false;
        }
    } else {
        toc_len = count * (uint32_t)sizeof(apfs_kvloc_t);
        if (toc_len < 64u) {
            toc_len = 64u;
        }
    }
    uint32_t ktot = 0;
    uint32_t vtot = 0;
    for (uint32_t i = 0; i < count; i++) {
        ktot += nb->k_len[start + i];
        vtot += nb->v_len[start + i];
    }
    uint32_t vbase = APFS_BLOCK_SIZE - (is_root ? (uint32_t)sizeof(apfs_btree_info_t) : 0u);
    return (uint32_t)sizeof(apfs_btree_node_phys_t) + toc_len + ktot + vtot <= vbase;
}

static void nb_pack(const node_builder *nb, uint32_t start, uint32_t count, uint8_t *page, uint64_t oid, uint64_t xid,
                    uint32_t otype, uint32_t osubtype, uint16_t level, bool is_root, bool fixed, apfs_btree_kind kind,
                    const apfs_btree_info_t *btinfo) {
    memset(page, 0, APFS_BLOCK_SIZE);
    apfs_btree_node_phys_t *node = (apfs_btree_node_phys_t *)page;
    node->btn_o.o_oid = oid;
    node->btn_o.o_xid = xid;
    node->btn_o.o_type = otype;
    node->btn_o.o_subtype = osubtype;
    node->btn_flags = (is_root ? APFS_BTNODE_ROOT : 0u) | (level == 0 ? APFS_BTNODE_LEAF : 0u) |
                      (fixed ? APFS_BTNODE_FIXED_KV_SIZE : 0u);
    node->btn_level = level;
    node->btn_nkeys = count;

    uint32_t vbase = APFS_BLOCK_SIZE - (is_root ? (uint32_t)sizeof(apfs_btree_info_t) : 0u);
    uint16_t toc_len = 0;
    if (fixed) {
        toc_len = calc_fixed_toc_len(is_root, level == 0, kind);
    } else {
        uint32_t ktot = 0;
        uint32_t vtot = 0;
        for (uint32_t i = 0; i < count; i++) {
            ktot += nb->k_len[start + i];
            vtot += nb->v_len[start + i];
        }
        uint32_t max_toc = vbase - (uint32_t)sizeof(apfs_btree_node_phys_t) - ktot - vtot;
        uint32_t min_toc = count * (uint32_t)sizeof(apfs_kvloc_t);
        if (min_toc < 64u && 64u <= max_toc) {
            min_toc = 64u;
        }
        uint32_t spare = max_toc > min_toc ? (max_toc - min_toc) / 4u : 0u;
        if (spare > 128u) {
            spare = 128u;
        }
        uint32_t desired = (min_toc + spare) & ~7u;
        if (desired < min_toc) {
            desired = min_toc;
        }
        toc_len = (uint16_t)desired;
    }
    node->btn_table_space.off = 0;
    node->btn_table_space.len = toc_len;

    uint32_t kbase = (uint32_t)sizeof(apfs_btree_node_phys_t) + toc_len;
    uint32_t kcur = 0;
    uint32_t vcur = 0;

    for (uint32_t i = 0; i < count; i++) {
        uint32_t idx = start + i;
        uint16_t kl = nb->k_len[idx];
        uint16_t vl = nb->v_len[idx];
        memcpy(page + kbase + kcur, nb->kbuf + nb->k_off[idx], kl);
        if (vl > 0) {
            vcur += vl;
            memcpy(page + vbase - vcur, nb->vbuf + nb->v_off[idx], vl);
        }
        if (fixed) {
            apfs_kvoff_t kv = {.k = (uint16_t)kcur, .v = vl > 0 ? (uint16_t)vcur : APFS_BTOFFSET_INVALID};
            memcpy(page + sizeof(apfs_btree_node_phys_t) + i * sizeof(kv), &kv, sizeof(kv));
        } else {
            apfs_kvloc_t kv = {
                .k = {.off = (uint16_t)kcur, .len = kl},
                .v = {.off = vl > 0 ? (uint16_t)vcur : APFS_BTOFFSET_INVALID, .len = vl},
            };
            memcpy(page + sizeof(apfs_btree_node_phys_t) + i * sizeof(kv), &kv, sizeof(kv));
        }
        kcur += kl;
    }

    node->btn_free_space.off = (uint16_t)kcur;
    node->btn_free_space.len = (uint16_t)((vbase - vcur) - (kbase + kcur));
    node->btn_key_free_list.off = APFS_BTOFFSET_INVALID;
    node->btn_key_free_list.len = 0;
    node->btn_val_free_list.off = APFS_BTOFFSET_INVALID;
    node->btn_val_free_list.len = 0;
    if (is_root && btinfo) {
        memcpy(page + vbase, btinfo, sizeof(*btinfo));
    }
}

static void nb_insert_at(node_builder *nb, uint32_t pos, const void *key, uint16_t klen, const void *val,
                         uint16_t vlen) {
    for (uint32_t i = nb->nkeys; i > pos; i--) {
        nb->k_off[i] = nb->k_off[i - 1u];
        nb->k_len[i] = nb->k_len[i - 1u];
        nb->v_off[i] = nb->v_off[i - 1u];
        nb->v_len[i] = nb->v_len[i - 1u];
    }
    nb->k_off[pos] = nb->kused;
    nb->k_len[pos] = klen;
    memcpy(nb->kbuf + nb->kused, key, klen);
    nb->kused += klen;
    nb->v_off[pos] = nb->vused;
    nb->v_len[pos] = vlen;
    if (vlen > 0) {
        memcpy(nb->vbuf + nb->vused, val, vlen);
        nb->vused += vlen;
    }
    nb->nkeys++;
}

static void nb_replace_at(node_builder *nb, uint32_t pos, const void *key, uint16_t klen, const void *val,
                          uint16_t vlen) {
    nb->k_off[pos] = nb->kused;
    nb->k_len[pos] = klen;
    memcpy(nb->kbuf + nb->kused, key, klen);
    nb->kused += klen;
    nb->v_off[pos] = nb->vused;
    nb->v_len[pos] = vlen;
    if (vlen > 0) {
        memcpy(nb->vbuf + nb->vused, val, vlen);
        nb->vused += vlen;
    }
}

static void nb_delete_at(node_builder *nb, uint32_t pos) {
    for (uint32_t i = pos; i + 1u < nb->nkeys; i++) {
        nb->k_off[i] = nb->k_off[i + 1u];
        nb->k_len[i] = nb->k_len[i + 1u];
        nb->v_off[i] = nb->v_off[i + 1u];
        nb->v_len[i] = nb->v_len[i + 1u];
    }
    nb->nkeys--;
}

static uint32_t btree_storage_flag(const apfs_btree_ctx *bctx) {
    return bctx->is_virtual ? APFS_OBJ_VIRTUAL : APFS_OBJ_PHYSICAL;
}

static uint32_t btree_subtype(const apfs_btree_ctx *bctx) {
    switch (bctx->kind) {
    case APFS_BTREE_OMAP:
        return APFS_OBJECT_TYPE_OMAP;
    case APFS_BTREE_FSROOT:
        return APFS_OBJECT_TYPE_FSTREE;
    case APFS_BTREE_EXTENTREF:
        return APFS_OBJECT_TYPE_BLOCKREFTREE;
    case APFS_BTREE_SNAPMETA:
        return APFS_OBJECT_TYPE_SNAPMETATREE;
    default:
        return APFS_OBJECT_TYPE_SPACEMAN_FREE_QUEUE;
    }
}

static void account_vol_alloc(apfs_volume *vol, int64_t delta_blocks, bool is_vol_tree) {
    if (!is_vol_tree) {
        return;
    }
    if (delta_blocks > 0) {
        vol->vsb.apfs_fs_alloc_count += (uint64_t)delta_blocks;
        vol->vsb.apfs_total_blocks_alloced += (uint64_t)delta_blocks;
    } else if (delta_blocks < 0) {
        uint64_t d = (uint64_t)(-delta_blocks);
        if (vol->vsb.apfs_fs_alloc_count >= d) {
            vol->vsb.apfs_fs_alloc_count -= d;
        }
        vol->vsb.apfs_total_blocks_freed += d;
    }
    vol->vsb_dirty = true;
}

static int cow_node(apfs_volume *vol, apfs_btree_ctx *bctx, uint64_t oid, uint64_t old_paddr, bool is_vol_tree,
                    uint64_t *out_new_paddr, uint8_t **out_page, uint32_t *out_slot) {
    uint8_t *page = nullptr;
    uint32_t slot = 0;
    int err = apfs_cache_get(vol, old_paddr, true, &page, &slot);
    if (err != 0) {
        return err;
    }
    const apfs_obj_phys_t *hdr = (const apfs_obj_phys_t *)page;
    if (hdr->o_xid == vol->tx_xid) {
        *out_new_paddr = old_paddr;
        *out_page = page;
        *out_slot = slot;
        return 0;
    }

    uint8_t tmp[APFS_BLOCK_SIZE];
    memcpy(tmp, page, APFS_BLOCK_SIZE);

    uint64_t new_paddr = 0;
    err = apfs_sm_alloc_meta(vol, &new_paddr);
    if (err != 0) {
        return err;
    }
    err = apfs_sm_free_main(vol, old_paddr, 1u);
    if (err != 0) {
        return err;
    }
    if (is_vol_tree) {
        vol->vsb.apfs_total_blocks_alloced++;
        vol->vsb.apfs_total_blocks_freed++;
        vol->vsb_dirty = true;
    }

    uint8_t *new_page = nullptr;
    uint32_t new_slot = 0;
    err = apfs_cache_alloc_begin(vol, new_paddr, false, true, &new_page, &new_slot);
    if (err != 0) {
        return err;
    }
    apfs_obj_phys_t *nhdr = (apfs_obj_phys_t *)tmp;
    nhdr->o_xid = vol->tx_xid;
    if (!bctx->is_virtual) {
        nhdr->o_oid = new_paddr;
    }
    memcpy(new_page, tmp, APFS_BLOCK_SIZE);
    apfs_cache_end_write(&vol->cache, new_slot, true, true, vol->tx_xid);

    if (bctx->is_virtual) {
        err = vol_omap_set_oid(vol, oid, new_paddr);
        if (err != 0) {
            return err;
        }
        err = apfs_cache_get(vol, new_paddr, true, &new_page, &new_slot);
        if (err != 0) {
            return err;
        }
    }

    *out_new_paddr = new_paddr;
    *out_page = new_page;
    *out_slot = new_slot;
    return 0;
}

typedef struct {
    apfs_btree_path_entry entries[BTREE_MAX_DEPTH];
    int depth;
} btree_path;

static int descend_and_cow(apfs_volume *vol, apfs_btree_ctx *bctx, const void *key, uint16_t klen, bool is_vol_tree,
                           btree_path *path, bool *out_exact, uint8_t **out_leaf_page, uint32_t *out_leaf_slot) {
    path->depth = 0;
    uint64_t cur_oid = bctx->root_oid;
    for (int d = 0; d < BTREE_MAX_DEPTH; d++) {
        uint64_t old_paddr = 0;
        int err = resolve_node_paddr(vol, bctx, cur_oid, &old_paddr);
        if (err != 0) {
            return err;
        }
        uint64_t new_paddr = 0;
        uint8_t *page = nullptr;
        uint32_t slot = 0;
        err = cow_node(vol, bctx, cur_oid, old_paddr, is_vol_tree, &new_paddr, &page, &slot);
        if (err != 0) {
            return err;
        }
        if (!bctx->is_virtual && new_paddr != old_paddr) {
            if (d == 0) {
                bctx->root_oid = new_paddr;
            } else {
                uint8_t *ppage = nullptr;
                uint32_t pslot = 0;
                err = apfs_cache_get(vol, path->entries[d - 1].paddr, true, &ppage, &pslot);
                if (err != 0) {
                    return err;
                }
                node_entry_view pev;
                node_get_entry(ppage, bctx, path->entries[d - 1].idx, &pev);
                size_t v_offset = (size_t)(pev.v - ppage);
                apfs_cache_begin_write(&vol->cache, pslot);
                memcpy(ppage + v_offset, &new_paddr, sizeof(new_paddr));
                apfs_cache_end_write(&vol->cache, pslot, true, true, vol->tx_xid);
                err = apfs_cache_get(vol, new_paddr, true, &page, &slot);
                if (err != 0) {
                    return err;
                }
            }
            cur_oid = new_paddr;
        }

        const apfs_btree_node_phys_t *node = (const apfs_btree_node_phys_t *)page;
        bool exact = false;
        uint32_t pos = node->btn_nkeys > 0 ? node_search(page, bctx, key, klen, &exact) : 0u;
        bool is_leaf = (node->btn_flags & APFS_BTNODE_LEAF) != 0;

        path->entries[d].oid = cur_oid;
        path->entries[d].paddr = new_paddr;
        path->entries[d].idx = is_leaf ? pos : (exact ? pos : (pos > 0 ? pos - 1u : 0u));
        path->depth = d + 1;

        if (is_leaf) {
            *out_exact = exact;
            if (out_leaf_page) {
                *out_leaf_page = page;
            }
            if (out_leaf_slot) {
                *out_leaf_slot = slot;
            }
            return 0;
        }
        node_entry_view ev;
        node_get_entry(page, bctx, path->entries[d].idx, &ev);
        memcpy(&cur_oid, ev.v, sizeof(cur_oid));
    }
    return -EIO;
}

static int read_root_btinfo(apfs_volume *vol, const apfs_btree_ctx *bctx, apfs_btree_info_t *out) {
    uint64_t root_paddr = 0;
    int err = resolve_node_paddr(vol, bctx, bctx->root_oid, &root_paddr);
    if (err != 0) {
        return err;
    }
    uint8_t *rpage = nullptr;
    err = apfs_cache_get(vol, root_paddr, true, &rpage, nullptr);
    if (err != 0) {
        return err;
    }
    memcpy(out, rpage + APFS_BLOCK_SIZE - sizeof(*out), sizeof(*out));
    return 0;
}

static int write_root_btinfo(apfs_volume *vol, const apfs_btree_ctx *bctx, const apfs_btree_info_t *info) {
    uint64_t root_paddr = 0;
    int err = resolve_node_paddr(vol, bctx, bctx->root_oid, &root_paddr);
    if (err != 0) {
        return err;
    }
    uint8_t *rpage = nullptr;
    uint32_t rslot = 0;
    err = apfs_cache_get(vol, root_paddr, true, &rpage, &rslot);
    if (err != 0) {
        return err;
    }
    apfs_cache_begin_write(&vol->cache, rslot);
    memcpy(rpage + APFS_BLOCK_SIZE - sizeof(*info), info, sizeof(*info));
    apfs_cache_end_write(&vol->cache, rslot, true, true, vol->tx_xid);
    return 0;
}

static int load_btinfo(apfs_volume *vol, const apfs_btree_ctx *bctx, bool is_vol_tree, apfs_btree_info_t *out,
                       apfs_btinfo_cache **out_cache) {
    apfs_btinfo_cache *cache = select_btinfo_cache(vol, bctx, is_vol_tree);
    if (out_cache) {
        *out_cache = cache;
    }
    if (cache && cache->loaded) {
        *out = cache->info;
        return 0;
    }
    int err = read_root_btinfo(vol, bctx, out);
    if (err == 0 && cache) {
        cache->info = *out;
        cache->loaded = true;
        cache->dirty = false;
    }
    return err;
}

static int store_btinfo(apfs_volume *vol, const apfs_btree_ctx *bctx, apfs_btinfo_cache *cache,
                        const apfs_btree_info_t *info, bool root_written) {
    if (cache) {
        cache->info = *info;
        cache->loaded = true;
        cache->dirty = !root_written;
        return 0;
    }
    if (!root_written) {
        return write_root_btinfo(vol, bctx, info);
    }
    return 0;
}

int apfs_btree_flush_cached_info(apfs_volume *vol) {
    int err = 0;
    if (vol->bt_fsroot.loaded && vol->bt_fsroot.dirty) {
        apfs_btree_ctx fs_ctx;
        apfs_fs_init_bctx(vol, &fs_ctx, nullptr);
        err = write_root_btinfo(vol, &fs_ctx, &vol->bt_fsroot.info);
        if (err != 0) {
            return err;
        }
        vol->bt_fsroot.dirty = false;
    }
    if (vol->bt_extref.loaded && vol->bt_extref.dirty) {
        apfs_btree_ctx ext_ctx;
        apfs_fs_init_bctx(vol, nullptr, &ext_ctx);
        err = write_root_btinfo(vol, &ext_ctx, &vol->bt_extref.info);
        if (err != 0) {
            return err;
        }
        vol->bt_extref.dirty = false;
    }
    if (vol->bt_vol_omap.loaded && vol->bt_vol_omap.dirty) {
        apfs_btree_ctx om_ctx = {
            .kind = APFS_BTREE_OMAP,
            .root_oid = vol->vol_omap.om_tree_oid,
            .is_virtual = false,
            .fixed_kv = true,
        };
        err = write_root_btinfo(vol, &om_ctx, &vol->bt_vol_omap.info);
        if (err != 0) {
            return err;
        }
        vol->bt_vol_omap.dirty = false;
    }
    if (vol->bt_nx_omap.loaded && vol->bt_nx_omap.dirty) {
        apfs_btree_ctx nx_ctx = {
            .kind = APFS_BTREE_OMAP,
            .root_oid = vol->nx_omap.om_tree_oid,
            .is_virtual = false,
            .fixed_kv = true,
        };
        err = write_root_btinfo(vol, &nx_ctx, &vol->bt_nx_omap.info);
        if (err != 0) {
            return err;
        }
        vol->bt_nx_omap.dirty = false;
    }
    return 0;
}

static int refind_path_to_oid(apfs_volume *vol, const apfs_btree_ctx *bctx, const void *search_key,
                              uint16_t search_klen, uint64_t target_oid, btree_path *out) {
    out->depth = 0;
    uint64_t cur_oid = bctx->root_oid;
    for (int d = 0; d < BTREE_MAX_DEPTH; d++) {
        uint64_t paddr = 0;
        int err = resolve_node_paddr(vol, bctx, cur_oid, &paddr);
        if (err != 0) {
            return err;
        }
        uint8_t *page = nullptr;
        err = apfs_cache_get(vol, paddr, true, &page, nullptr);
        if (err != 0) {
            return err;
        }
        const apfs_btree_node_phys_t *node = (const apfs_btree_node_phys_t *)page;
        bool is_leaf = (node->btn_flags & APFS_BTNODE_LEAF) != 0;
        bool exact = false;
        uint32_t pos = node->btn_nkeys > 0 ? node_search(page, bctx, search_key, search_klen, &exact) : 0u;
        out->entries[d].oid = cur_oid;
        out->entries[d].paddr = paddr;
        out->entries[d].idx = is_leaf ? pos : (exact ? pos : (pos > 0 ? pos - 1u : 0u));
        out->depth = d + 1;
        if (cur_oid == target_oid) {
            return 0;
        }
        if (is_leaf) {
            return -ENOENT;
        }
        node_entry_view ev;
        node_get_entry(page, bctx, out->entries[d].idx, &ev);
        memcpy(&cur_oid, ev.v, sizeof(cur_oid));
    }
    return -EIO;
}

static bool find_split_mid(const node_builder *nb, bool is_leaf, const apfs_btree_ctx *bctx, uint32_t *out_mid) {
    uint32_t mid = nb->nkeys / 2u;
    if (mid == 0) {
        mid = 1u;
    }
    if (mid < nb->nkeys && nb_fits(nb, 0, mid, false, bctx->fixed_kv, is_leaf, bctx->kind) &&
        nb_fits(nb, mid, nb->nkeys - mid, false, bctx->fixed_kv, is_leaf, bctx->kind)) {
        *out_mid = mid;
        return true;
    }
    for (uint32_t cand = 1u; cand < nb->nkeys; cand++) {
        if (nb_fits(nb, 0, cand, false, bctx->fixed_kv, is_leaf, bctx->kind) &&
            nb_fits(nb, cand, nb->nkeys - cand, false, bctx->fixed_kv, is_leaf, bctx->kind)) {
            *out_mid = cand;
            return true;
        }
    }
    return false;
}

static int insert_into_parent(apfs_volume *vol, apfs_btree_ctx *bctx, btree_path *path, int level_idx,
                              const void *sep_key, uint16_t sep_klen, uint64_t right_oid, bool is_vol_tree,
                              apfs_btree_info_t *btinfo);

static int update_parent_min_key(apfs_volume *vol, apfs_btree_ctx *bctx, btree_path *path, int level_idx,
                                 const void *new_key, uint16_t new_klen, bool is_vol_tree, apfs_btree_info_t *btinfo) {
    if (level_idx < 0) {
        return 0;
    }
    uint8_t *page = nullptr;
    uint32_t slot = 0;
    int err = apfs_cache_get(vol, path->entries[level_idx].paddr, true, &page, &slot);
    if (err != 0) {
        return err;
    }
    const apfs_btree_node_phys_t *node = (const apfs_btree_node_phys_t *)page;
    bool is_root = (node->btn_flags & APFS_BTNODE_ROOT) != 0;
    uint16_t level = node->btn_level;
    uint32_t child_pos = path->entries[level_idx].idx;

    node_entry_view pev;
    node_get_entry(page, bctx, child_pos, &pev);
    if (pev.kl == new_klen) {
        apfs_cache_begin_write(&vol->cache, slot);
        memcpy((uint8_t *)pev.k, new_key, new_klen);
        apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);
        if (child_pos == 0 && level_idx > 0) {
            return update_parent_min_key(vol, bctx, path, level_idx - 1, new_key, new_klen, is_vol_tree, btinfo);
        }
        return 0;
    }

    uint8_t kbuf[8192];
    uint8_t vbuf[8192];
    node_builder nb;
    nb_init(&nb, kbuf, vbuf);
    err = nb_unpack(&nb, page, bctx);
    if (err != 0) {
        return err;
    }

    uint64_t child_oid = 0;
    memcpy(&child_oid, nb.vbuf + nb.v_off[child_pos], sizeof(child_oid));
    nb_replace_at(&nb, child_pos, new_key, new_klen, &child_oid, sizeof(child_oid));

    if (nb_fits(&nb, 0, nb.nkeys, is_root, bctx->fixed_kv, false, bctx->kind)) {
        uint8_t out_page[APFS_BLOCK_SIZE];
        nb_pack(&nb, 0, nb.nkeys, out_page, path->entries[level_idx].oid, vol->tx_xid,
                btree_storage_flag(bctx) | (is_root ? APFS_OBJECT_TYPE_BTREE : APFS_OBJECT_TYPE_BTREE_NODE),
                btree_subtype(bctx), level, is_root, bctx->fixed_kv, bctx->kind, is_root ? btinfo : nullptr);
        apfs_cache_begin_write(&vol->cache, slot);
        memcpy(page, out_page, APFS_BLOCK_SIZE);
        apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);
        if (child_pos == 0 && level_idx > 0) {
            return update_parent_min_key(vol, bctx, path, level_idx - 1, new_key, new_klen, is_vol_tree, btinfo);
        }
        return 0;
    }

    uint32_t mid = 0;
    if (!find_split_mid(&nb, false, bctx, &mid)) {
        return -ENOSPC;
    }
    uint64_t right_paddr = 0;
    err = apfs_sm_alloc_meta(vol, &right_paddr);
    if (err != 0) {
        return err;
    }
    account_vol_alloc(vol, 1, is_vol_tree);
    uint64_t right_oid = bctx->is_virtual ? vol->nx.nx_next_oid++ : right_paddr;
    if (bctx->is_virtual) {
        err = vol_omap_set_oid(vol, right_oid, right_paddr);
        if (err != 0) {
            return err;
        }
    }
    btinfo->bt_node_count++;

    uint8_t *rpage = nullptr;
    uint32_t rslot = 0;
    err = apfs_cache_alloc_begin(vol, right_paddr, false, true, &rpage, &rslot);
    if (err != 0) {
        return err;
    }
    nb_pack(&nb, mid, nb.nkeys - mid, rpage, right_oid, vol->tx_xid,
            btree_storage_flag(bctx) | APFS_OBJECT_TYPE_BTREE_NODE, btree_subtype(bctx), level, false, bctx->fixed_kv,
            bctx->kind, nullptr);
    apfs_cache_end_write(&vol->cache, rslot, true, true, vol->tx_xid);

    if (is_root) {
        uint64_t left_paddr = 0;
        err = apfs_sm_alloc_meta(vol, &left_paddr);
        if (err != 0) {
            return err;
        }
        account_vol_alloc(vol, 1, is_vol_tree);
        uint64_t left_oid = bctx->is_virtual ? vol->nx.nx_next_oid++ : left_paddr;
        if (bctx->is_virtual) {
            err = vol_omap_set_oid(vol, left_oid, left_paddr);
            if (err != 0) {
                return err;
            }
        }
        btinfo->bt_node_count++;

        uint8_t *lpage = nullptr;
        uint32_t lslot = 0;
        err = apfs_cache_alloc_begin(vol, left_paddr, false, true, &lpage, &lslot);
        if (err != 0) {
            return err;
        }
        nb_pack(&nb, 0, mid, lpage, left_oid, vol->tx_xid, btree_storage_flag(bctx) | APFS_OBJECT_TYPE_BTREE_NODE,
                btree_subtype(bctx), level, false, bctx->fixed_kv, bctx->kind, nullptr);
        apfs_cache_end_write(&vol->cache, lslot, true, true, vol->tx_xid);

        uint8_t rkbuf[1024], rvbuf[64];
        node_builder rnb;
        nb_init(&rnb, rkbuf, rvbuf);
        nb_insert_at(&rnb, 0, nb.kbuf + nb.k_off[0], nb.k_len[0], &left_oid, sizeof(left_oid));
        nb_insert_at(&rnb, 1, nb.kbuf + nb.k_off[mid], nb.k_len[mid], &right_oid, sizeof(right_oid));

        err = apfs_cache_get(vol, path->entries[0].paddr, true, &page, &slot);
        if (err != 0) {
            return err;
        }
        uint8_t rootbuf[APFS_BLOCK_SIZE];
        nb_pack(&rnb, 0, 2, rootbuf, path->entries[0].oid, vol->tx_xid,
                btree_storage_flag(bctx) | APFS_OBJECT_TYPE_BTREE, btree_subtype(bctx), level + 1u, true,
                bctx->fixed_kv, bctx->kind, btinfo);
        apfs_cache_begin_write(&vol->cache, slot);
        memcpy(page, rootbuf, APFS_BLOCK_SIZE);
        apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);
        return 0;
    }

    uint64_t left_node_oid = path->entries[level_idx].oid;
    err = apfs_cache_get(vol, path->entries[level_idx].paddr, true, &page, &slot);
    if (err != 0) {
        return err;
    }
    uint8_t lbuf[APFS_BLOCK_SIZE];
    nb_pack(&nb, 0, mid, lbuf, left_node_oid, vol->tx_xid, btree_storage_flag(bctx) | APFS_OBJECT_TYPE_BTREE_NODE,
            btree_subtype(bctx), level, false, bctx->fixed_kv, bctx->kind, nullptr);
    apfs_cache_begin_write(&vol->cache, slot);
    memcpy(page, lbuf, APFS_BLOCK_SIZE);
    apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);

    if (child_pos == 0 && level_idx > 0) {
        err = update_parent_min_key(vol, bctx, path, level_idx - 1, nb.kbuf + nb.k_off[0], nb.k_len[0], is_vol_tree,
                                    btinfo);
        if (err != 0) {
            return err;
        }
        btree_path fresh;
        err = refind_path_to_oid(vol, bctx, nb.kbuf + nb.k_off[0], nb.k_len[0], left_node_oid, &fresh);
        if (err != 0) {
            return err;
        }
        return insert_into_parent(vol, bctx, &fresh, fresh.depth - 2, nb.kbuf + nb.k_off[mid], nb.k_len[mid], right_oid,
                                  is_vol_tree, btinfo);
    }
    return insert_into_parent(vol, bctx, path, level_idx - 1, nb.kbuf + nb.k_off[mid], nb.k_len[mid], right_oid,
                              is_vol_tree, btinfo);
}

static int insert_into_parent(apfs_volume *vol, apfs_btree_ctx *bctx, btree_path *path, int level_idx,
                              const void *sep_key, uint16_t sep_klen, uint64_t right_oid, bool is_vol_tree,
                              apfs_btree_info_t *btinfo) {
    uint8_t *page = nullptr;
    uint32_t slot = 0;
    int err = apfs_cache_get(vol, path->entries[level_idx].paddr, true, &page, &slot);
    if (err != 0) {
        return err;
    }
    const apfs_btree_node_phys_t *node = (const apfs_btree_node_phys_t *)page;
    bool is_root = (node->btn_flags & APFS_BTNODE_ROOT) != 0;
    uint16_t level = node->btn_level;

    uint8_t kbuf[8192];
    uint8_t vbuf[8192];
    node_builder nb;
    nb_init(&nb, kbuf, vbuf);
    err = nb_unpack(&nb, page, bctx);
    if (err != 0) {
        return err;
    }

    uint32_t ins_pos = path->entries[level_idx].idx + 1u;
    if (ins_pos > nb.nkeys) {
        ins_pos = nb.nkeys;
    }
    nb_insert_at(&nb, ins_pos, sep_key, sep_klen, &right_oid, sizeof(right_oid));

    if (nb_fits(&nb, 0, nb.nkeys, is_root, bctx->fixed_kv, false, bctx->kind)) {
        uint8_t out_page[APFS_BLOCK_SIZE];
        nb_pack(&nb, 0, nb.nkeys, out_page, path->entries[level_idx].oid, vol->tx_xid,
                btree_storage_flag(bctx) | (is_root ? APFS_OBJECT_TYPE_BTREE : APFS_OBJECT_TYPE_BTREE_NODE),
                btree_subtype(bctx), level, is_root, bctx->fixed_kv, bctx->kind, is_root ? btinfo : nullptr);
        apfs_cache_begin_write(&vol->cache, slot);
        memcpy(page, out_page, APFS_BLOCK_SIZE);
        apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);
        return 0;
    }

    uint32_t mid = 0;
    if (!find_split_mid(&nb, false, bctx, &mid)) {
        return -ENOSPC;
    }
    uint64_t new_right_paddr = 0;
    err = apfs_sm_alloc_meta(vol, &new_right_paddr);
    if (err != 0) {
        return err;
    }
    account_vol_alloc(vol, 1, is_vol_tree);
    uint64_t new_right_oid = bctx->is_virtual ? vol->nx.nx_next_oid++ : new_right_paddr;
    if (bctx->is_virtual) {
        err = vol_omap_set_oid(vol, new_right_oid, new_right_paddr);
        if (err != 0) {
            return err;
        }
    }
    btinfo->bt_node_count++;

    uint8_t *rpage = nullptr;
    uint32_t rslot = 0;
    err = apfs_cache_alloc_begin(vol, new_right_paddr, false, true, &rpage, &rslot);
    if (err != 0) {
        return err;
    }
    nb_pack(&nb, mid, nb.nkeys - mid, rpage, new_right_oid, vol->tx_xid,
            btree_storage_flag(bctx) | APFS_OBJECT_TYPE_BTREE_NODE, btree_subtype(bctx), level, false, bctx->fixed_kv,
            bctx->kind, nullptr);
    apfs_cache_end_write(&vol->cache, rslot, true, true, vol->tx_xid);

    if (is_root) {
        uint64_t left_paddr = 0;
        err = apfs_sm_alloc_meta(vol, &left_paddr);
        if (err != 0) {
            return err;
        }
        account_vol_alloc(vol, 1, is_vol_tree);
        uint64_t left_oid = bctx->is_virtual ? vol->nx.nx_next_oid++ : left_paddr;
        if (bctx->is_virtual) {
            err = vol_omap_set_oid(vol, left_oid, left_paddr);
            if (err != 0) {
                return err;
            }
        }
        btinfo->bt_node_count++;

        uint8_t *lpage = nullptr;
        uint32_t lslot = 0;
        err = apfs_cache_alloc_begin(vol, left_paddr, false, true, &lpage, &lslot);
        if (err != 0) {
            return err;
        }
        nb_pack(&nb, 0, mid, lpage, left_oid, vol->tx_xid, btree_storage_flag(bctx) | APFS_OBJECT_TYPE_BTREE_NODE,
                btree_subtype(bctx), level, false, bctx->fixed_kv, bctx->kind, nullptr);
        apfs_cache_end_write(&vol->cache, lslot, true, true, vol->tx_xid);

        uint8_t rkbuf[1024], rvbuf[64];
        node_builder rnb;
        nb_init(&rnb, rkbuf, rvbuf);
        nb_insert_at(&rnb, 0, nb.kbuf + nb.k_off[0], nb.k_len[0], &left_oid, sizeof(left_oid));
        nb_insert_at(&rnb, 1, nb.kbuf + nb.k_off[mid], nb.k_len[mid], &new_right_oid, sizeof(new_right_oid));

        err = apfs_cache_get(vol, path->entries[0].paddr, true, &page, &slot);
        if (err != 0) {
            return err;
        }
        uint8_t rootbuf[APFS_BLOCK_SIZE];
        nb_pack(&rnb, 0, 2, rootbuf, path->entries[0].oid, vol->tx_xid,
                btree_storage_flag(bctx) | APFS_OBJECT_TYPE_BTREE, btree_subtype(bctx), level + 1u, true,
                bctx->fixed_kv, bctx->kind, btinfo);
        apfs_cache_begin_write(&vol->cache, slot);
        memcpy(page, rootbuf, APFS_BLOCK_SIZE);
        apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);
        return 0;
    }

    err = apfs_cache_get(vol, path->entries[level_idx].paddr, true, &page, &slot);
    if (err != 0) {
        return err;
    }
    uint8_t lbuf[APFS_BLOCK_SIZE];
    nb_pack(&nb, 0, mid, lbuf, path->entries[level_idx].oid, vol->tx_xid,
            btree_storage_flag(bctx) | APFS_OBJECT_TYPE_BTREE_NODE, btree_subtype(bctx), level, false, bctx->fixed_kv,
            bctx->kind, nullptr);
    apfs_cache_begin_write(&vol->cache, slot);
    memcpy(page, lbuf, APFS_BLOCK_SIZE);
    apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);

    return insert_into_parent(vol, bctx, path, level_idx - 1, nb.kbuf + nb.k_off[mid], nb.k_len[mid], new_right_oid,
                              is_vol_tree, btinfo);
}

static int btree_put_impl(apfs_volume *vol, apfs_btree_ctx *bctx, const void *key, uint16_t klen, const void *val,
                          uint16_t vlen, bool is_vol_tree) {
    btree_path path;
    bool exact = false;
    uint8_t *page = nullptr;
    uint32_t slot = 0;
    int err = descend_and_cow(vol, bctx, key, klen, is_vol_tree, &path, &exact, &page, &slot);
    if (err != 0) {
        return err;
    }

    int leaf_d = path.depth - 1;
    const apfs_btree_node_phys_t *node = (const apfs_btree_node_phys_t *)page;
    bool is_root = (node->btn_flags & APFS_BTNODE_ROOT) != 0;
    uint32_t pos = path.entries[leaf_d].idx;

    if (exact) {
        node_entry_view ev;
        node_get_entry(page, bctx, pos, &ev);
        if (ev.kl == klen && ev.vl == vlen) {
            apfs_cache_begin_write(&vol->cache, slot);
            if (klen > 0) {
                memcpy((uint8_t *)ev.k, key, klen);
            }
            if (vlen > 0) {
                memcpy((uint8_t *)ev.v, val, vlen);
            }
            apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);
            return 0;
        }
    }

    apfs_btree_info_t btinfo;
    apfs_btinfo_cache *bt_cache = nullptr;
    err = load_btinfo(vol, bctx, is_vol_tree, &btinfo, &bt_cache);
    if (err != 0) {
        return err;
    }

    if (!exact) {
        bool fixed = (node->btn_flags & APFS_BTNODE_FIXED_KV_SIZE) != 0;
        uint32_t entry_sz = fixed ? (uint32_t)sizeof(apfs_kvoff_t) : (uint32_t)sizeof(apfs_kvloc_t);
        uint32_t kbase =
            (uint32_t)sizeof(apfs_btree_node_phys_t) + node->btn_table_space.off + node->btn_table_space.len;
        uint32_t vbase = APFS_BLOCK_SIZE - (is_root ? (uint32_t)sizeof(apfs_btree_info_t) : 0u);
        if (node->btn_key_free_list.off == APFS_BTOFFSET_INVALID &&
            node->btn_val_free_list.off == APFS_BTOFFSET_INVALID && node->btn_key_free_list.len == 0 &&
            node->btn_val_free_list.len == 0 && node->btn_nkeys < BTREE_MAX_KEYS_PER_NODE &&
            (uint32_t)(node->btn_nkeys + 1u) * entry_sz <= node->btn_table_space.len &&
            node->btn_free_space.len >= (uint32_t)klen + (uint32_t)vlen && kbase <= vbase &&
            (uint32_t)node->btn_free_space.off + (uint32_t)node->btn_free_space.len <= vbase - kbase) {
            uint32_t k_off = node->btn_free_space.off;
            uint32_t v_cur = (vbase - kbase) - node->btn_free_space.off - node->btn_free_space.len;
            uint32_t v_off = v_cur + vlen;
            uint8_t *toc = page + sizeof(apfs_btree_node_phys_t) + node->btn_table_space.off;

            apfs_cache_begin_write(&vol->cache, slot);
            memcpy(page + kbase + k_off, key, klen);
            if (vlen > 0) {
                memcpy(page + vbase - v_off, val, vlen);
            }
            if (pos < node->btn_nkeys) {
                memmove(toc + (pos + 1u) * entry_sz, toc + pos * entry_sz, (node->btn_nkeys - pos) * entry_sz);
            }
            if (fixed) {
                apfs_kvoff_t kv = {.k = (uint16_t)k_off, .v = vlen > 0 ? (uint16_t)v_off : APFS_BTOFFSET_INVALID};
                memcpy(toc + pos * entry_sz, &kv, sizeof(kv));
            } else {
                apfs_kvloc_t kv = {
                    .k = {.off = (uint16_t)k_off, .len = klen},
                    .v = {.off = vlen > 0 ? (uint16_t)v_off : APFS_BTOFFSET_INVALID, .len = vlen},
                };
                memcpy(toc + pos * entry_sz, &kv, sizeof(kv));
            }
            apfs_btree_node_phys_t *wnode = (apfs_btree_node_phys_t *)page;
            wnode->btn_nkeys++;
            wnode->btn_free_space.off = (uint16_t)(k_off + klen);
            wnode->btn_free_space.len = (uint16_t)(wnode->btn_free_space.len - (klen + vlen));
            btinfo.bt_key_count++;
            if (klen > btinfo.bt_longest_key) {
                btinfo.bt_longest_key = klen;
            }
            if (vlen > btinfo.bt_longest_val) {
                btinfo.bt_longest_val = vlen;
            }
            if (is_root) {
                memcpy(page + vbase, &btinfo, sizeof(btinfo));
            }
            apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);

            if (!is_root && pos == 0) {
                err = update_parent_min_key(vol, bctx, &path, leaf_d - 1, key, klen, is_vol_tree, &btinfo);
                if (err != 0) {
                    return err;
                }
            }
            return store_btinfo(vol, bctx, bt_cache, &btinfo, is_root);
        }
    }

    uint8_t kbuf[8192];
    uint8_t vbuf[8192];
    node_builder nb;
    nb_init(&nb, kbuf, vbuf);
    err = nb_unpack(&nb, page, bctx);
    if (err != 0) {
        return err;
    }

    if (exact) {
        nb_replace_at(&nb, pos, key, klen, val, vlen);
    } else {
        nb_insert_at(&nb, pos, key, klen, val, vlen);
        btinfo.bt_key_count++;
    }
    if (klen > btinfo.bt_longest_key) {
        btinfo.bt_longest_key = klen;
    }
    if (vlen > btinfo.bt_longest_val) {
        btinfo.bt_longest_val = vlen;
    }

    if (nb_fits(&nb, 0, nb.nkeys, is_root, bctx->fixed_kv, true, bctx->kind)) {
        uint8_t out_page[APFS_BLOCK_SIZE];
        nb_pack(&nb, 0, nb.nkeys, out_page, path.entries[leaf_d].oid, vol->tx_xid,
                btree_storage_flag(bctx) | (is_root ? APFS_OBJECT_TYPE_BTREE : APFS_OBJECT_TYPE_BTREE_NODE),
                btree_subtype(bctx), 0, is_root, bctx->fixed_kv, bctx->kind, is_root ? &btinfo : nullptr);
        apfs_cache_begin_write(&vol->cache, slot);
        memcpy(page, out_page, APFS_BLOCK_SIZE);
        apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);
        if (!is_root && pos == 0) {
            err = update_parent_min_key(vol, bctx, &path, leaf_d - 1, nb.kbuf + nb.k_off[0], nb.k_len[0], is_vol_tree,
                                        &btinfo);
            if (err != 0) {
                return err;
            }
        }
        return store_btinfo(vol, bctx, bt_cache, &btinfo, is_root);
    }

    uint32_t mid = 0;
    if (!find_split_mid(&nb, true, bctx, &mid)) {
        return -ENOSPC;
    }

    uint64_t right_paddr = 0;
    err = apfs_sm_alloc_meta(vol, &right_paddr);
    if (err != 0) {
        return err;
    }
    account_vol_alloc(vol, 1, is_vol_tree);
    uint64_t right_oid = bctx->is_virtual ? vol->nx.nx_next_oid++ : right_paddr;
    if (bctx->is_virtual) {
        err = vol_omap_set_oid(vol, right_oid, right_paddr);
        if (err != 0) {
            return err;
        }
    }
    btinfo.bt_node_count++;

    uint8_t *rpage = nullptr;
    uint32_t rslot = 0;
    err = apfs_cache_alloc_begin(vol, right_paddr, false, true, &rpage, &rslot);
    if (err != 0) {
        return err;
    }
    nb_pack(&nb, mid, nb.nkeys - mid, rpage, right_oid, vol->tx_xid,
            btree_storage_flag(bctx) | APFS_OBJECT_TYPE_BTREE_NODE, btree_subtype(bctx), 0, false, bctx->fixed_kv,
            bctx->kind, nullptr);
    apfs_cache_end_write(&vol->cache, rslot, true, true, vol->tx_xid);

    if (is_root) {
        uint64_t left_paddr = 0;
        err = apfs_sm_alloc_meta(vol, &left_paddr);
        if (err != 0) {
            return err;
        }
        account_vol_alloc(vol, 1, is_vol_tree);
        uint64_t left_oid = bctx->is_virtual ? vol->nx.nx_next_oid++ : left_paddr;
        if (bctx->is_virtual) {
            err = vol_omap_set_oid(vol, left_oid, left_paddr);
            if (err != 0) {
                return err;
            }
        }
        btinfo.bt_node_count++;

        uint8_t *lpage = nullptr;
        uint32_t lslot = 0;
        err = apfs_cache_alloc_begin(vol, left_paddr, false, true, &lpage, &lslot);
        if (err != 0) {
            return err;
        }
        nb_pack(&nb, 0, mid, lpage, left_oid, vol->tx_xid, btree_storage_flag(bctx) | APFS_OBJECT_TYPE_BTREE_NODE,
                btree_subtype(bctx), 0, false, bctx->fixed_kv, bctx->kind, nullptr);
        apfs_cache_end_write(&vol->cache, lslot, true, true, vol->tx_xid);

        uint8_t rkbuf[1024], rvbuf[64];
        node_builder rnb;
        nb_init(&rnb, rkbuf, rvbuf);
        nb_insert_at(&rnb, 0, nb.kbuf + nb.k_off[0], nb.k_len[0], &left_oid, sizeof(left_oid));
        nb_insert_at(&rnb, 1, nb.kbuf + nb.k_off[mid], nb.k_len[mid], &right_oid, sizeof(right_oid));

        err = apfs_cache_get(vol, path.entries[0].paddr, true, &page, &slot);
        if (err != 0) {
            return err;
        }
        uint8_t rootbuf[APFS_BLOCK_SIZE];
        nb_pack(&rnb, 0, 2, rootbuf, path.entries[0].oid, vol->tx_xid,
                btree_storage_flag(bctx) | APFS_OBJECT_TYPE_BTREE, btree_subtype(bctx), 1u, true, bctx->fixed_kv,
                bctx->kind, &btinfo);
        apfs_cache_begin_write(&vol->cache, slot);
        memcpy(page, rootbuf, APFS_BLOCK_SIZE);
        apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);
        return store_btinfo(vol, bctx, bt_cache, &btinfo, true);
    }

    uint64_t left_leaf_oid = path.entries[leaf_d].oid;
    err = apfs_cache_get(vol, path.entries[leaf_d].paddr, true, &page, &slot);
    if (err != 0) {
        return err;
    }
    uint8_t lbuf[APFS_BLOCK_SIZE];
    nb_pack(&nb, 0, mid, lbuf, left_leaf_oid, vol->tx_xid, btree_storage_flag(bctx) | APFS_OBJECT_TYPE_BTREE_NODE,
            btree_subtype(bctx), 0, false, bctx->fixed_kv, bctx->kind, nullptr);
    apfs_cache_begin_write(&vol->cache, slot);
    memcpy(page, lbuf, APFS_BLOCK_SIZE);
    apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);

    if (pos == 0) {
        err = update_parent_min_key(vol, bctx, &path, leaf_d - 1, nb.kbuf + nb.k_off[0], nb.k_len[0], is_vol_tree,
                                    &btinfo);
        if (err != 0) {
            return err;
        }
        err = refind_path_to_oid(vol, bctx, nb.kbuf + nb.k_off[0], nb.k_len[0], left_leaf_oid, &path);
        if (err != 0) {
            return err;
        }
        leaf_d = path.depth - 1;
    }
    err = insert_into_parent(vol, bctx, &path, leaf_d - 1, nb.kbuf + nb.k_off[mid], nb.k_len[mid], right_oid,
                             is_vol_tree, &btinfo);
    if (err != 0) {
        return err;
    }
    return store_btinfo(vol, bctx, bt_cache, &btinfo, false);
}

static int remove_from_parent(apfs_volume *vol, apfs_btree_ctx *bctx, btree_path *path, int level_idx, bool is_vol_tree,
                              apfs_btree_info_t *btinfo) {
    uint8_t *page = nullptr;
    uint32_t slot = 0;
    int err = apfs_cache_get(vol, path->entries[level_idx].paddr, true, &page, &slot);
    if (err != 0) {
        return err;
    }
    const apfs_btree_node_phys_t *node = (const apfs_btree_node_phys_t *)page;
    bool is_root = (node->btn_flags & APFS_BTNODE_ROOT) != 0;
    uint16_t level = node->btn_level;
    uint32_t del_pos = path->entries[level_idx].idx;

    uint8_t kbuf[8192];
    uint8_t vbuf[8192];
    node_builder nb;
    nb_init(&nb, kbuf, vbuf);
    err = nb_unpack(&nb, page, bctx);
    if (err != 0) {
        return err;
    }
    nb_delete_at(&nb, del_pos);

    if (nb.nkeys == 0) {
        if (is_root) {
            uint8_t out_page[APFS_BLOCK_SIZE];
            nb_pack(&nb, 0, 0, out_page, path->entries[0].oid, vol->tx_xid,
                    btree_storage_flag(bctx) | APFS_OBJECT_TYPE_BTREE, btree_subtype(bctx), 0, true, bctx->fixed_kv,
                    bctx->kind, btinfo);
            apfs_cache_begin_write(&vol->cache, slot);
            memcpy(page, out_page, APFS_BLOCK_SIZE);
            apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);
            return 0;
        }
        err = apfs_sm_free_main(vol, path->entries[level_idx].paddr, 1u);
        if (err != 0) {
            return err;
        }
        account_vol_alloc(vol, -1, is_vol_tree);
        if (bctx->is_virtual) {
            err = vol_omap_del_oid(vol, path->entries[level_idx].oid);
            if (err != 0) {
                return err;
            }
        }
        btinfo->bt_node_count--;
        return remove_from_parent(vol, bctx, path, level_idx - 1, is_vol_tree, btinfo);
    }

    if (is_root && nb.nkeys == 1u) {
        uint64_t sole_oid = 0;
        memcpy(&sole_oid, nb.vbuf + nb.v_off[0], sizeof(sole_oid));
        uint64_t sole_paddr = 0;
        err = resolve_node_paddr(vol, bctx, sole_oid, &sole_paddr);
        if (err != 0) {
            return err;
        }
        uint8_t *cpage = nullptr;
        err = apfs_cache_get(vol, sole_paddr, true, &cpage, nullptr);
        if (err != 0) {
            return err;
        }
        uint8_t ckbuf[8192], cvbuf[8192];
        node_builder cnb;
        nb_init(&cnb, ckbuf, cvbuf);
        err = nb_unpack(&cnb, cpage, bctx);
        if (err != 0) {
            return err;
        }
        uint16_t clevel = ((const apfs_btree_node_phys_t *)cpage)->btn_level;
        if (nb_fits(&cnb, 0, cnb.nkeys, true, bctx->fixed_kv, clevel == 0, bctx->kind)) {
            btinfo->bt_node_count--;
            uint8_t rootbuf[APFS_BLOCK_SIZE];
            nb_pack(&cnb, 0, cnb.nkeys, rootbuf, path->entries[0].oid, vol->tx_xid,
                    btree_storage_flag(bctx) | APFS_OBJECT_TYPE_BTREE, btree_subtype(bctx), clevel, true,
                    bctx->fixed_kv, bctx->kind, btinfo);
            err = apfs_cache_get(vol, path->entries[0].paddr, true, &page, &slot);
            if (err != 0) {
                return err;
            }
            apfs_cache_begin_write(&vol->cache, slot);
            memcpy(page, rootbuf, APFS_BLOCK_SIZE);
            apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);

            err = apfs_sm_free_main(vol, sole_paddr, 1u);
            if (err != 0) {
                return err;
            }
            account_vol_alloc(vol, -1, is_vol_tree);
            if (bctx->is_virtual) {
                err = vol_omap_del_oid(vol, sole_oid);
                if (err != 0) {
                    return err;
                }
            }
            return 0;
        }
    }

    err = apfs_cache_get(vol, path->entries[level_idx].paddr, true, &page, &slot);
    if (err != 0) {
        return err;
    }
    uint8_t out_page[APFS_BLOCK_SIZE];
    nb_pack(&nb, 0, nb.nkeys, out_page, path->entries[level_idx].oid, vol->tx_xid,
            btree_storage_flag(bctx) | (is_root ? APFS_OBJECT_TYPE_BTREE : APFS_OBJECT_TYPE_BTREE_NODE),
            btree_subtype(bctx), level, is_root, bctx->fixed_kv, bctx->kind, is_root ? btinfo : nullptr);
    apfs_cache_begin_write(&vol->cache, slot);
    memcpy(page, out_page, APFS_BLOCK_SIZE);
    apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);

    if (del_pos == 0 && !is_root) {
        return update_parent_min_key(vol, bctx, path, level_idx - 1, nb.kbuf + nb.k_off[0], nb.k_len[0], is_vol_tree,
                                     btinfo);
    }
    return 0;
}

static int try_merge_with_right_sibling(apfs_volume *vol, apfs_btree_ctx *bctx, btree_path *path, int leaf_d,
                                        node_builder *lnb, bool is_vol_tree, apfs_btree_info_t *btinfo,
                                        bool *out_merged) {
    *out_merged = false;
    if (leaf_d <= 0) {
        return 0;
    }
    uint8_t *ppage = nullptr;
    int err = apfs_cache_get(vol, path->entries[leaf_d - 1].paddr, true, &ppage, nullptr);
    if (err != 0) {
        return err;
    }
    const apfs_btree_node_phys_t *pnode = (const apfs_btree_node_phys_t *)ppage;
    uint32_t my_idx = path->entries[leaf_d - 1].idx;
    if (my_idx + 1u >= pnode->btn_nkeys) {
        return 0;
    }
    node_entry_view rev;
    node_get_entry(ppage, bctx, my_idx + 1u, &rev);
    uint64_t right_oid = 0;
    memcpy(&right_oid, rev.v, sizeof(right_oid));
    uint64_t right_paddr = 0;
    err = resolve_node_paddr(vol, bctx, right_oid, &right_paddr);
    if (err != 0) {
        return err;
    }
    uint8_t *rpage = nullptr;
    err = apfs_cache_get(vol, right_paddr, true, &rpage, nullptr);
    if (err != 0) {
        return err;
    }
    uint8_t rkbuf[8192], rvbuf[8192];
    node_builder rnb;
    nb_init(&rnb, rkbuf, rvbuf);
    err = nb_unpack(&rnb, rpage, bctx);
    if (err != 0) {
        return err;
    }

    if (lnb->nkeys + rnb.nkeys > BTREE_MAX_KEYS_PER_NODE) {
        return 0;
    }
    uint32_t orig_n = lnb->nkeys;
    uint32_t orig_ku = lnb->kused;
    uint32_t orig_vu = lnb->vused;
    for (uint32_t i = 0; i < rnb.nkeys; i++) {
        nb_insert_at(lnb, lnb->nkeys, rnb.kbuf + rnb.k_off[i], rnb.k_len[i], rnb.vbuf + rnb.v_off[i], rnb.v_len[i]);
    }
    if (!nb_fits(lnb, 0, lnb->nkeys, false, bctx->fixed_kv, true, bctx->kind)) {
        lnb->nkeys = orig_n;
        lnb->kused = orig_ku;
        lnb->vused = orig_vu;
        return 0;
    }

    uint8_t *lpage = nullptr;
    uint32_t lslot = 0;
    err = apfs_cache_get(vol, path->entries[leaf_d].paddr, true, &lpage, &lslot);
    if (err != 0) {
        return err;
    }
    uint8_t out_page[APFS_BLOCK_SIZE];
    nb_pack(lnb, 0, lnb->nkeys, out_page, path->entries[leaf_d].oid, vol->tx_xid,
            btree_storage_flag(bctx) | APFS_OBJECT_TYPE_BTREE_NODE, btree_subtype(bctx), 0, false, bctx->fixed_kv,
            bctx->kind, nullptr);
    apfs_cache_begin_write(&vol->cache, lslot);
    memcpy(lpage, out_page, APFS_BLOCK_SIZE);
    apfs_cache_end_write(&vol->cache, lslot, true, true, vol->tx_xid);

    err = apfs_sm_free_main(vol, right_paddr, 1u);
    if (err != 0) {
        return err;
    }
    account_vol_alloc(vol, -1, is_vol_tree);
    if (bctx->is_virtual) {
        err = vol_omap_del_oid(vol, right_oid);
        if (err != 0) {
            return err;
        }
    }
    btinfo->bt_node_count--;

    btree_path rpath = *path;
    rpath.entries[leaf_d - 1].idx = my_idx + 1u;
    err = remove_from_parent(vol, bctx, &rpath, leaf_d - 1, is_vol_tree, btinfo);
    if (err != 0) {
        return err;
    }
    *out_merged = true;
    return 0;
}

static int btree_del_impl(apfs_volume *vol, apfs_btree_ctx *bctx, const void *key, uint16_t klen, void *old_val,
                          uint16_t *io_old_vlen, bool is_vol_tree) {
    btree_path path;
    bool exact = false;
    uint8_t *page = nullptr;
    uint32_t slot = 0;
    int err = descend_and_cow(vol, bctx, key, klen, is_vol_tree, &path, &exact, &page, &slot);
    if (err != 0) {
        return err;
    }
    if (!exact) {
        return -ENOENT;
    }

    apfs_btree_info_t btinfo;
    apfs_btinfo_cache *bt_cache = nullptr;
    err = load_btinfo(vol, bctx, is_vol_tree, &btinfo, &bt_cache);
    if (err != 0) {
        return err;
    }

    int leaf_d = path.depth - 1;
    const apfs_btree_node_phys_t *node = (const apfs_btree_node_phys_t *)page;
    bool is_root = (node->btn_flags & APFS_BTNODE_ROOT) != 0;
    uint32_t pos = path.entries[leaf_d].idx;

    uint8_t kbuf[8192];
    uint8_t vbuf[8192];
    node_builder nb;
    nb_init(&nb, kbuf, vbuf);
    err = nb_unpack(&nb, page, bctx);
    if (err != 0) {
        return err;
    }

    if (old_val && io_old_vlen) {
        uint16_t copy_len = nb.v_len[pos] < *io_old_vlen ? nb.v_len[pos] : *io_old_vlen;
        if (copy_len > 0) {
            memcpy(old_val, nb.vbuf + nb.v_off[pos], copy_len);
        }
        *io_old_vlen = nb.v_len[pos];
    }

    nb_delete_at(&nb, pos);
    if (btinfo.bt_key_count > 0) {
        btinfo.bt_key_count--;
    }

    if (nb.nkeys == 0 && !is_root) {
        err = apfs_sm_free_main(vol, path.entries[leaf_d].paddr, 1u);
        if (err != 0) {
            return err;
        }
        account_vol_alloc(vol, -1, is_vol_tree);
        if (bctx->is_virtual) {
            err = vol_omap_del_oid(vol, path.entries[leaf_d].oid);
            if (err != 0) {
                return err;
            }
        }
        btinfo.bt_node_count--;
        err = remove_from_parent(vol, bctx, &path, leaf_d - 1, is_vol_tree, &btinfo);
        if (err != 0) {
            return err;
        }
        return store_btinfo(vol, bctx, bt_cache, &btinfo, false);
    }

    uint64_t leaf_oid = path.entries[leaf_d].oid;
    uint8_t out_page[APFS_BLOCK_SIZE];
    nb_pack(&nb, 0, nb.nkeys, out_page, leaf_oid, vol->tx_xid,
            btree_storage_flag(bctx) | (is_root ? APFS_OBJECT_TYPE_BTREE : APFS_OBJECT_TYPE_BTREE_NODE),
            btree_subtype(bctx), 0, is_root, bctx->fixed_kv, bctx->kind, is_root ? &btinfo : nullptr);
    apfs_cache_begin_write(&vol->cache, slot);
    memcpy(page, out_page, APFS_BLOCK_SIZE);
    apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);

    if (!is_root) {
        if (pos == 0 && nb.nkeys > 0) {
            err = update_parent_min_key(vol, bctx, &path, leaf_d - 1, nb.kbuf + nb.k_off[0], nb.k_len[0], is_vol_tree,
                                        &btinfo);
            if (err != 0) {
                return err;
            }
        }
        if (nb.nkeys > 0 && nb.kused + nb.vused < 1024u) {
            if (pos == 0) {
                err = refind_path_to_oid(vol, bctx, nb.kbuf + nb.k_off[0], nb.k_len[0], leaf_oid, &path);
                if (err != 0) {
                    return err;
                }
                leaf_d = path.depth - 1;
            }
            bool merged = false;
            err = try_merge_with_right_sibling(vol, bctx, &path, leaf_d, &nb, is_vol_tree, &btinfo, &merged);
            if (err != 0) {
                return err;
            }
        }
        return store_btinfo(vol, bctx, bt_cache, &btinfo, false);
    }
    return store_btinfo(vol, bctx, bt_cache, &btinfo, true);
}

int apfs_btree_put(apfs_volume *vol, apfs_btree_ctx *bctx, const void *key, uint16_t klen, const void *val,
                   uint16_t vlen) {
    bool is_vol =
        bctx->kind == APFS_BTREE_FSROOT || bctx->kind == APFS_BTREE_EXTENTREF || bctx->kind == APFS_BTREE_SNAPMETA;
    return btree_put_impl(vol, bctx, key, klen, val, vlen, is_vol);
}

int apfs_btree_del(apfs_volume *vol, apfs_btree_ctx *bctx, const void *key, uint16_t klen, void *old_val,
                   uint16_t *io_old_vlen) {
    bool is_vol =
        bctx->kind == APFS_BTREE_FSROOT || bctx->kind == APFS_BTREE_EXTENTREF || bctx->kind == APFS_BTREE_SNAPMETA;
    return btree_del_impl(vol, bctx, key, klen, old_val, io_old_vlen, is_vol);
}

int apfs_omap_set(apfs_volume *vol, uint64_t *io_omap_tree_paddr, uint64_t oid, uint64_t new_paddr, bool is_vol_omap) {
    apfs_btree_ctx bctx = {
        .kind = APFS_BTREE_OMAP,
        .root_oid = *io_omap_tree_paddr,
        .is_virtual = false,
        .fixed_kv = true,
    };
    apfs_omap_key_t k = {.ok_oid = oid, .ok_xid = vol->tx_xid};
    apfs_omap_val_t v = {.ov_flags = 0, .ov_size = APFS_BLOCK_SIZE, .ov_paddr = (int64_t)new_paddr};

    btree_path path;
    bool exact = false;
    uint8_t *page = nullptr;
    uint32_t slot = 0;
    int err = descend_and_cow(vol, &bctx, &k, sizeof(k), is_vol_omap, &path, &exact, &page, &slot);
    *io_omap_tree_paddr = bctx.root_oid;
    if (err != 0) {
        return err;
    }

    int leaf_d = path.depth - 1;
    uint32_t pos = path.entries[leaf_d].idx;
    if (exact) {
        node_entry_view ev;
        node_get_entry(page, &bctx, pos, &ev);
        apfs_cache_begin_write(&vol->cache, slot);
        memcpy((uint8_t *)ev.v, &v, sizeof(v));
        apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);
        return 0;
    }
    if (pos > 0) {
        node_entry_view ev;
        node_get_entry(page, &bctx, pos - 1u, &ev);
        apfs_omap_key_t prev_k;
        memcpy(&prev_k, ev.k, sizeof(prev_k));
        if (prev_k.ok_oid == oid) {
            apfs_cache_begin_write(&vol->cache, slot);
            memcpy((uint8_t *)ev.k, &k, sizeof(k));
            memcpy((uint8_t *)ev.v, &v, sizeof(v));
            apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);
            if (pos - 1u == 0 && leaf_d > 0) {
                for (int d = leaf_d - 1; d >= 0; d--) {
                    uint8_t *ppage = nullptr;
                    uint32_t pslot = 0;
                    err = apfs_cache_get(vol, path.entries[d].paddr, true, &ppage, &pslot);
                    if (err != 0) {
                        return err;
                    }
                    node_entry_view pev;
                    node_get_entry(ppage, &bctx, path.entries[d].idx, &pev);
                    apfs_cache_begin_write(&vol->cache, pslot);
                    memcpy((uint8_t *)pev.k, &k, sizeof(k));
                    apfs_cache_end_write(&vol->cache, pslot, true, true, vol->tx_xid);
                    if (path.entries[d].idx != 0) {
                        break;
                    }
                }
            }
            return 0;
        }
    }

    err = btree_put_impl(vol, &bctx, &k, sizeof(k), &v, sizeof(v), is_vol_omap);
    *io_omap_tree_paddr = bctx.root_oid;
    return err;
}

int apfs_omap_del(apfs_volume *vol, uint64_t *io_omap_tree_paddr, uint64_t oid, bool is_vol_omap) {
    apfs_btree_ctx bctx = {
        .kind = APFS_BTREE_OMAP,
        .root_oid = *io_omap_tree_paddr,
        .is_virtual = false,
        .fixed_kv = true,
    };
    uint64_t old_paddr = 0;
    uint64_t old_xid = 0;
    int err = apfs_omap_lookup(vol, bctx.root_oid, oid, vol->tx_xid, &old_paddr, &old_xid);
    if (err != 0) {
        return err;
    }
    apfs_omap_key_t k = {.ok_oid = oid, .ok_xid = old_xid};
    err = btree_del_impl(vol, &bctx, &k, sizeof(k), nullptr, nullptr, is_vol_omap);
    *io_omap_tree_paddr = bctx.root_oid;
    return err;
}
