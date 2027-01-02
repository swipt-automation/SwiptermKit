#include "apfs/apfs_internal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

enum {
    GROWTH_MIN_BLOCKS = 65536u,
    GROWTH_MAX_BLOCKS = 4194304u,
};

int apfs_failed(apfs_volume *vol, int err) {
    if (vol->error == 0 || vol->error == -ENOSPC) {
        vol->error = err;
    }
    return vol->error;
}

int apfs_op_begin(apfs_volume *vol, bool uses_reserve) {
    if (vol->read_only) {
        return -EROFS;
    }
    int err = apfs_error(vol);
    if (err != 0) {
        return err;
    }
    apfs_op *op = &vol->op;
    op->active = true;
    op->uses_reserve = uses_reserve;
    op->shortage = APFS_SHORTAGE_NONE;
    op->moved_ino = 0;
    op->alloc_count = 0;

    op->next_oid = vol->nx.nx_next_oid;
    op->vsb = vol->vsb;
    op->nx_omap = vol->nx_omap;
    op->vol_omap = vol->vol_omap;
    op->vol_paddr = vol->vol_paddr;
    op->nx_omap_paddr = vol->nx_omap_paddr;
    op->vol_omap_paddr = vol->vol_omap_paddr;
    op->bt_fsroot = vol->bt_fsroot;
    op->bt_extref = vol->bt_extref;
    op->bt_vol_omap = vol->bt_vol_omap;
    op->bt_nx_omap = vol->bt_nx_omap;
    op->dirty_tx = vol->dirty_tx;
    op->nx_omap_dirty = vol->nx_omap_dirty;
    op->vol_omap_dirty = vol->vol_omap_dirty;
    op->vsb_dirty = vol->vsb_dirty;
    op->reap_count = vol->reap_count;
    const apfs_sfq_list *freed = &vol->sm.sfq_main;
    op->sfq_len = freed->len;
    op->sfq_last_count = freed->len > 0 ? freed->items[freed->len - 1u].count : 0;
    op->sfq_blocks = vol->sm.sfq_main_blocks;

    apfs_cache_undo_begin(&vol->cache);
    return 0;
}

static int undo(apfs_volume *vol) {
    apfs_op *op = &vol->op;
    vol->nx.nx_next_oid = op->next_oid;
    vol->vsb = op->vsb;
    vol->nx_omap = op->nx_omap;
    vol->vol_omap = op->vol_omap;
    vol->vol_paddr = op->vol_paddr;
    vol->nx_omap_paddr = op->nx_omap_paddr;
    vol->vol_omap_paddr = op->vol_omap_paddr;
    vol->bt_fsroot = op->bt_fsroot;
    vol->bt_extref = op->bt_extref;
    vol->bt_vol_omap = op->bt_vol_omap;
    vol->bt_nx_omap = op->bt_nx_omap;
    vol->dirty_tx = op->dirty_tx;
    vol->nx_omap_dirty = op->nx_omap_dirty;
    vol->vol_omap_dirty = op->vol_omap_dirty;
    vol->vsb_dirty = op->vsb_dirty;
    vol->reap_count = op->reap_count;
    apfs_sfq_list *freed = &vol->sm.sfq_main;
    freed->len = op->sfq_len;
    if (freed->len > 0) {
        freed->items[freed->len - 1u].count = op->sfq_last_count;
    }
    vol->sm.sfq_main_blocks = op->sfq_blocks;

    int err = apfs_cache_undo(vol);
    for (size_t i = 0; i < op->alloc_count; i++) {
        apfs_sm_undo_alloc(vol, op->allocs[i].paddr, op->allocs[i].count);
    }
    if (op->alloc_count > 0) {
        memset(vol->omap_cache, 0, sizeof(vol->omap_cache));
    }
    return err;
}

static int request_commit(apfs_volume *vol, bool wait) {
    return vol->hooks.request_commit ? vol->hooks.request_commit(vol->hooks_ctx, wait) : apfs_commit(vol, false);
}

int apfs_op_host_full(apfs_volume *vol, uint64_t blocks) {
    vol->op.shortage = APFS_SHORTAGE_HOST;
    vol->op.host_blocks = blocks;
    return -ENOSPC;
}

static void request_trim(apfs_volume *vol) {
    if (vol->hooks.request_trim) {
        vol->hooks.request_trim(vol->hooks_ctx, vol->op.host_blocks);
    } else {
        apfs_trim_for_space(vol, nullptr, vol->op.host_blocks);
    }
}

static bool grow(apfs_volume *vol) {
    uint64_t total = vol->sm.total_blocks;
    if (total >= vol->limit_blocks) {
        return false;
    }
    uint64_t step = total / 2u;
    if (step < GROWTH_MIN_BLOCKS) {
        step = GROWTH_MIN_BLOCKS;
    } else if (step > GROWTH_MAX_BLOCKS) {
        step = GROWTH_MAX_BLOCKS;
    }
    uint64_t target = (total + step) / APFS_BLOCKS_PER_CHUNK * APFS_BLOCKS_PER_CHUNK;
    if (target > vol->limit_blocks) {
        target = vol->limit_blocks;
    }
    int err = apfs_sm_grow(vol, target);
    if (err == -ENOSPC && vol->op.shortage == APFS_SHORTAGE_HOST) {
        request_trim(vol);
        err = apfs_sm_grow(vol, target);
    }
    return err == 0;
}

static bool make_space(apfs_volume *vol) {
    if (vol->making_space) {
        return false;
    }
    vol->making_space = true;
    apfs_op *op = &vol->op;
    const bool trim = op->shortage == APFS_SHORTAGE_HOST && !op->trimmed;
    bool made = false;
    if (trim) {
        request_trim(vol);
        made = true;
    } else if (vol->durable_xid < vol->committed_xid &&
               (op->shortage == APFS_SHORTAGE_CHECKPOINT || vol->reclaim.entries > 0)) {
        made = request_commit(vol, true) == 0;
    } else if (op->shortage == APFS_SHORTAGE_CHECKPOINT) {
        if (!op->reclaimed) {
            op->reclaimed = true;
            made = request_commit(vol, true) == 0;
        }
    } else if (!op->reclaimed && vol->sm.sfq_main_blocks >= vol->sm.reserve) {
        op->reclaimed = true;
        made = request_commit(vol, true) == 0;
    } else if (op->shortage == APFS_SHORTAGE_IMAGE && grow(vol)) {
        op->reclaimed = false;
        made = true;
    } else if (!op->reclaimed && vol->sm.sfq_main_blocks > 0) {
        op->reclaimed = true;
        made = request_commit(vol, true) == 0;
    } else {
        uint64_t before = vol->sm.free_blocks;
        while (apfs_reap_pending(vol) && vol->sm.sfq_main_blocks < vol->sm.reserve) {
            if (apfs_reap_step(vol) != 0) {
                break;
            }
        }
        made = vol->sm.sfq_main_blocks > 0 && request_commit(vol, true) == 0 && vol->sm.free_blocks > before;
    }
    op->trimmed = trim;
    vol->making_space = false;
    return made;
}

static void store_when_due(apfs_volume *vol) {
    const apfs_cache *cache = &vol->cache;
    const apfs_spaceman_state *sm = &vol->sm;
    if (vol->making_space) {
        return;
    }
    if ((sm->free_blocks < sm->reserve / 4u && sm->sfq_main_blocks >= sm->reserve / 8u) ||
        cache->dirty_count >= cache->slot_count / 4u || sm->sfq_main.len - sm->sfq_main_committed >= sm->sfq_tx_limit) {
        (void)request_commit(vol, false);
    }
}

int apfs_op_close(apfs_volume *vol, int err) {
    vol->op.active = false;
    int undo_err = err != 0 ? undo(vol) : 0;
    apfs_cache_undo_end(&vol->cache);
    if (undo_err != 0) {
        return apfs_failed(vol, undo_err == -ENOSPC ? -EIO : undo_err);
    }
    return err;
}

bool apfs_op_end(apfs_volume *vol, int *io_err) {
    apfs_op *op = &vol->op;
    if (!op->active) {
        return false;
    }
    if (*io_err == 0 && !apfs_sm_checkpoint_fits(vol)) {
        op->shortage = APFS_SHORTAGE_CHECKPOINT;
        *io_err = -ENOSPC;
    }
    *io_err = apfs_op_close(vol, *io_err);
    if (*io_err == 0) {
        if (op->moved_ino != 0 && vol->hooks.on_extents_changed) {
            vol->hooks.on_extents_changed(vol->hooks_ctx, op->moved_ino);
        }
        store_when_due(vol);
    } else if (*io_err == -ENOSPC && op->shortage != APFS_SHORTAGE_NONE) {
        if (make_space(vol)) {
            return true;
        }
        *io_err = apfs_error(vol) ?: *io_err;
    }
    if (!vol->making_space) {
        op->reclaimed = false;
        op->trimmed = false;
    }
    return false;
}

int apfs_op_add_alloc(apfs_volume *vol, uint64_t paddr, uint64_t count) {
    apfs_op *op = &vol->op;
    if (op->alloc_count == op->alloc_cap) {
        size_t cap = op->alloc_cap ? op->alloc_cap * 2u : 64u;
        apfs_block_run *allocs = realloc(op->allocs, cap * sizeof(*allocs));
        if (!allocs) {
            return -ENOMEM;
        }
        op->allocs = allocs;
        op->alloc_cap = cap;
    }
    op->allocs[op->alloc_count++] = (apfs_block_run){.paddr = paddr, .count = count};
    return 0;
}

int apfs_reap_add(apfs_volume *vol, apfs_ino_t ino) {
    if (vol->reap_count == vol->reap_cap) {
        size_t cap = vol->reap_cap ? vol->reap_cap * 2u : 8u;
        apfs_ino_t *reap = realloc(vol->reap, cap * sizeof(*reap));
        if (!reap) {
            return -ENOMEM;
        }
        vol->reap = reap;
        vol->reap_cap = cap;
    }
    vol->reap[vol->reap_count++] = ino;
    return 0;
}

bool apfs_reap_pending(const apfs_volume *vol) {
    return vol->reap_count > 0;
}

void apfs_op_destroy(apfs_volume *vol) {
    free(vol->op.allocs);
    free(vol->reap);
}
