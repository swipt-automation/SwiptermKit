#include "apfs/apfs_internal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

// The extents of a stream cover it without gaps from 0 to its `alloced_size`, holes included, as Apple's implementation
// requires.
//
// The kernel maps the pages of a stream from the image, so the blocks of a page are in a row there and at the same
// place in a page. Only streams that are smaller than a page can be anywhere.

enum {
    BLOCK_MASK = APFS_BLOCK_SIZE - 1,
    MAX_RUN_BLOCKS = 256u,
    EXTENT_BATCH = 32u,
};

static uint64_t round_down(uint64_t offset) {
    return offset & ~(uint64_t)BLOCK_MASK;
}

static uint64_t round_up(uint64_t offset) {
    return round_down(offset + BLOCK_MASK);
}

static uint64_t page_start(uint64_t offset) {
    return offset & ~(uint64_t)(APFS_PAGE_SIZE - 1);
}

static uint64_t page_end(uint64_t offset) {
    return page_start(offset + APFS_PAGE_SIZE - 1);
}

static uint64_t extent_end(const apfs_extent *ext) {
    return ext->logical_offset + ext->length;
}

static int find_phys_extent(apfs_volume *vol, uint64_t paddr, uint64_t *out_start, apfs_j_phys_ext_val_t *out_val) {
    apfs_btree_ctx ctx;
    apfs_fs_init_bctx(vol, nullptr, &ctx);
    apfs_j_key_t target = {.obj_id_and_type = apfs_make_jkey(paddr, APFS_TYPE_EXTENT)};
    apfs_j_key_t key;
    uint16_t klen = sizeof(key);
    uint16_t vlen = sizeof(*out_val);
    int err = apfs_btree_lookup_le(vol, &ctx, &target, sizeof(target), &key, &klen, out_val, &vlen);
    if (err != 0) {
        return err == -ENOENT ? -EIO : err;
    }
    *out_start = apfs_jkey_oid(key.obj_id_and_type);
    if (apfs_jkey_type(key.obj_id_and_type) != APFS_TYPE_EXTENT ||
        paddr >= *out_start + (out_val->len_and_kind & APFS_PEXT_LEN_MASK)) {
        return -EIO;
    }
    return 0;
}

static void store_phys_root(apfs_volume *vol, const apfs_btree_ctx *ctx) {
    if (vol->vsb.apfs_extentref_tree_oid != ctx->root_oid) {
        vol->vsb.apfs_extentref_tree_oid = ctx->root_oid;
        vol->vsb_dirty = true;
    }
}

static int put_phys_extent(apfs_volume *vol, uint64_t paddr, uint64_t blocks, uint64_t owner, int32_t refs) {
    apfs_btree_ctx ctx;
    apfs_fs_init_bctx(vol, nullptr, &ctx);
    apfs_j_key_t key = {.obj_id_and_type = apfs_make_jkey(paddr, APFS_TYPE_EXTENT)};
    apfs_j_phys_ext_val_t val = {
        .len_and_kind = (blocks & APFS_PEXT_LEN_MASK) | ((uint64_t)APFS_KIND_NEW << APFS_PEXT_KIND_SHIFT),
        .owning_obj_id = owner,
        .refcnt = refs,
    };
    int err = apfs_btree_put(vol, &ctx, &key, sizeof(key), &val, sizeof(val));
    store_phys_root(vol, &ctx);
    return err;
}

static int delete_phys_extent(apfs_volume *vol, uint64_t paddr) {
    apfs_btree_ctx ctx;
    apfs_fs_init_bctx(vol, nullptr, &ctx);
    apfs_j_key_t key = {.obj_id_and_type = apfs_make_jkey(paddr, APFS_TYPE_EXTENT)};
    int err = apfs_btree_del(vol, &ctx, &key, sizeof(key), nullptr, nullptr);
    store_phys_root(vol, &ctx);
    return err;
}

static int adjust_block_refs(apfs_volume *vol, uint64_t paddr, uint64_t blocks, int32_t delta) {
    const uint64_t end = paddr + blocks;
    while (paddr < end) {
        uint64_t start = 0;
        apfs_j_phys_ext_val_t val;
        int err = find_phys_extent(vol, paddr, &start, &val);
        if (err != 0) {
            return err;
        }
        uint64_t phys_end = start + (val.len_and_kind & APFS_PEXT_LEN_MASK);
        uint64_t part_end = end < phys_end ? end : phys_end;
        uint64_t part_len = part_end - paddr;
        if (paddr > start) {
            err = put_phys_extent(vol, start, paddr - start, val.owning_obj_id, val.refcnt);
        }
        if (err == 0 && part_end < phys_end) {
            err = put_phys_extent(vol, part_end, phys_end - part_end, val.owning_obj_id, val.refcnt);
        }
        if (err != 0) {
            return err;
        }
        if (val.refcnt + delta > 0) {
            err = put_phys_extent(vol, paddr, part_len, val.owning_obj_id, val.refcnt + delta);
        } else {
            if (paddr == start) {
                err = delete_phys_extent(vol, paddr);
            }
            if (err == 0) {
                err = apfs_sm_free_main(vol, paddr, part_len);
            }
            vol->vsb.apfs_fs_alloc_count -= part_len;
            vol->vsb.apfs_total_blocks_freed += part_len;
            vol->vsb_dirty = true;
        }
        if (err != 0) {
            return err;
        }
        paddr = part_end;
    }
    return 0;
}

int apfs_stream_get_refs(apfs_volume *vol, uint64_t id, uint32_t *out) {
    apfs_btree_ctx ctx;
    apfs_fs_init_bctx(vol, &ctx, nullptr);
    apfs_j_key_t key = {.obj_id_and_type = apfs_make_jkey(id, APFS_TYPE_DSTREAM_ID)};
    apfs_j_dstream_id_val_t val;
    uint16_t vlen = sizeof(val);
    int err = apfs_btree_lookup(vol, &ctx, &key, sizeof(key), &val, &vlen);
    if (err == 0) {
        *out = val.refcnt;
    }
    return err;
}

int apfs_stream_set_refs(apfs_volume *vol, uint64_t id, uint32_t refs) {
    apfs_btree_ctx ctx;
    apfs_fs_init_bctx(vol, &ctx, nullptr);
    apfs_j_key_t key = {.obj_id_and_type = apfs_make_jkey(id, APFS_TYPE_DSTREAM_ID)};
    if (refs == 0) {
        return apfs_btree_del(vol, &ctx, &key, sizeof(key), nullptr, nullptr);
    }
    apfs_j_dstream_id_val_t val = {.refcnt = refs};
    return apfs_btree_put(vol, &ctx, &key, sizeof(key), &val, sizeof(val));
}

static int put_extent(apfs_volume *vol, uint64_t id, uint64_t offset, uint64_t length, uint64_t paddr) {
    apfs_btree_ctx ctx;
    apfs_fs_init_bctx(vol, &ctx, nullptr);
    apfs_j_file_extent_key_t key = {
        .hdr = {.obj_id_and_type = apfs_make_jkey(id, APFS_TYPE_FILE_EXTENT)},
        .logical_addr = offset,
    };
    apfs_j_file_extent_val_t val = {
        .len_and_flags = length & APFS_J_FILE_EXTENT_LEN_MASK,
        .phys_block_num = paddr,
    };
    return apfs_btree_put(vol, &ctx, &key, sizeof(key), &val, sizeof(val));
}

static int delete_extent(apfs_volume *vol, uint64_t id, uint64_t offset) {
    apfs_btree_ctx ctx;
    apfs_fs_init_bctx(vol, &ctx, nullptr);
    apfs_j_file_extent_key_t key = {
        .hdr = {.obj_id_and_type = apfs_make_jkey(id, APFS_TYPE_FILE_EXTENT)},
        .logical_addr = offset,
    };
    return apfs_btree_del(vol, &ctx, &key, sizeof(key), nullptr, nullptr);
}

// Finds the last extent that starts at `offset` or before it.
static int find_extent_le(apfs_volume *vol, uint64_t id, uint64_t offset, apfs_extent *out) {
    apfs_btree_ctx ctx;
    apfs_fs_init_bctx(vol, &ctx, nullptr);
    apfs_j_file_extent_key_t target = {
        .hdr = {.obj_id_and_type = apfs_make_jkey(id, APFS_TYPE_FILE_EXTENT)},
        .logical_addr = offset,
    };
    apfs_j_file_extent_key_t key;
    uint16_t klen = sizeof(key);
    apfs_j_file_extent_val_t val;
    uint16_t vlen = sizeof(val);
    int err = apfs_btree_lookup_le(vol, &ctx, &target, sizeof(target), &key, &klen, &val, &vlen);
    if (err != 0) {
        return err;
    }
    if (klen < sizeof(key) || vlen < sizeof(val) || key.hdr.obj_id_and_type != target.hdr.obj_id_and_type) {
        return -ENOENT;
    }
    *out = (apfs_extent){
        .logical_offset = key.logical_addr,
        .phys_block = val.phys_block_num,
        .length = val.len_and_flags & APFS_J_FILE_EXTENT_LEN_MASK,
    };
    return 0;
}

typedef struct {
    uint64_t jkey;
    uint64_t end;
    bool skip_holes;
    apfs_extent *out;
    size_t max;
    size_t count;
} collect_ctx;

static bool collect(collect_ctx *ctx, const apfs_extent *ext) {
    if (ext->phys_block != 0 || !ctx->skip_holes) {
        ctx->out[ctx->count++] = *ext;
    }
    return ctx->count < ctx->max && extent_end(ext) < ctx->end;
}

static int collect_cb(const void *raw_key, uint16_t klen, const void *raw_val, uint16_t vlen, void *raw_ctx) {
    collect_ctx *ctx = raw_ctx;
    apfs_j_file_extent_key_t key;
    apfs_j_file_extent_val_t val;
    if (klen < sizeof(key) || vlen < sizeof(val)) {
        return 1;
    }
    memcpy(&key, raw_key, sizeof(key));
    memcpy(&val, raw_val, sizeof(val));
    if (key.hdr.obj_id_and_type != ctx->jkey || key.logical_addr >= ctx->end) {
        return 1;
    }
    apfs_extent ext = {
        .logical_offset = key.logical_addr,
        .phys_block = val.phys_block_num,
        .length = val.len_and_flags & APFS_J_FILE_EXTENT_LEN_MASK,
    };
    return collect(ctx, &ext) ? 0 : 1;
}

int apfs_stream_get_extents(apfs_volume *vol, uint64_t id, uint64_t start, uint64_t end, bool skip_holes,
                            apfs_extent *out, size_t max, size_t *out_count) {
    *out_count = 0;
    if (start >= end || max == 0) {
        return 0;
    }
    collect_ctx ctx = {
        .jkey = apfs_make_jkey(id, APFS_TYPE_FILE_EXTENT),
        .end = end,
        .skip_holes = skip_holes,
        .out = out,
        .max = max,
    };
    if (start > 0) {
        apfs_extent ext;
        int err = find_extent_le(vol, id, start, &ext);
        if (err != 0 && err != -ENOENT) {
            return err;
        }
        if (err == 0 && extent_end(&ext) > start) {
            bool more = collect(&ctx, &ext);
            *out_count = ctx.count;
            if (!more) {
                return 0;
            }
            start = extent_end(&ext);
        }
    }
    apfs_btree_ctx fs_ctx;
    apfs_fs_init_bctx(vol, &fs_ctx, nullptr);
    apfs_j_file_extent_key_t key = {.hdr = {.obj_id_and_type = ctx.jkey}, .logical_addr = start};
    int err = apfs_btree_scan(vol, &fs_ctx, &key, sizeof(key), collect_cb, &ctx);
    *out_count = ctx.count;
    return err;
}

static int read_blocks(apfs_volume *vol, uint64_t id, uint8_t *dst, size_t count, uint64_t offset) {
    const uint64_t end = offset + count;
    uint64_t cur = offset;
    while (cur < end) {
        apfs_extent exts[EXTENT_BATCH];
        size_t len = 0;
        int err = apfs_stream_get_extents(vol, id, cur, end, true, exts, EXTENT_BATCH, &len);
        if (err != 0) {
            return err;
        }
        for (size_t i = 0; i < len; i++) {
            const apfs_extent *ext = &exts[i];
            if (ext->logical_offset > cur) {
                memset(dst + (cur - offset), 0, (size_t)(ext->logical_offset - cur));
                cur = ext->logical_offset;
            }
            uint64_t part_end = extent_end(ext) < end ? extent_end(ext) : end;
            while (cur < part_end) {
                uint64_t block = round_down(cur);
                uint64_t next = block + APFS_BLOCK_SIZE < part_end ? block + APFS_BLOCK_SIZE : part_end;
                uint8_t *page = nullptr;
                uint32_t slot = 0;
                err = apfs_cache_get_data(vol, ext->phys_block + (block - ext->logical_offset) / APFS_BLOCK_SIZE,
                                          (round_up(part_end) - block) / APFS_BLOCK_SIZE, &page, &slot);
                if (err != 0) {
                    return err;
                }
                memcpy(dst + (cur - offset), page + (cur - block), (size_t)(next - cur));
                apfs_cache_release(&vol->cache, slot);
                cur = next;
            }
        }
        if (len < EXTENT_BATCH) {
            memset(dst + (cur - offset), 0, (size_t)(end - cur));
            break;
        }
    }
    return 0;
}

ssize_t apfs_stream_read(apfs_volume *vol, const apfs_stream *stream, void *buf, size_t count, uint64_t offset) {
    if (offset >= stream->info.size) {
        return 0;
    }
    if (count > stream->info.size - offset) {
        count = (size_t)(stream->info.size - offset);
    }
    int err = read_blocks(vol, stream->id, buf, count, offset);
    return err != 0 ? err : (ssize_t)count;
}

static int remove_part(apfs_volume *vol, uint64_t id, const apfs_extent *ext, uint64_t start, uint64_t end) {
    int err = start > ext->logical_offset
                  ? put_extent(vol, id, ext->logical_offset, start - ext->logical_offset, ext->phys_block)
                  : delete_extent(vol, id, ext->logical_offset);
    if (err == 0 && end < extent_end(ext)) {
        uint64_t rest = ext->phys_block + (end - ext->logical_offset) / APFS_BLOCK_SIZE;
        err = put_extent(vol, id, end, extent_end(ext) - end, ext->phys_block != 0 ? rest : 0);
    }
    if (err == 0 && ext->phys_block != 0) {
        err = adjust_block_refs(vol, ext->phys_block + (start - ext->logical_offset) / APFS_BLOCK_SIZE,
                                (end - start) / APFS_BLOCK_SIZE, -1);
    }
    return err;
}

static int remove_range(apfs_volume *vol, apfs_stream *stream, uint64_t start, uint64_t end) {
    while (start < end) {
        apfs_extent exts[EXTENT_BATCH];
        size_t len = 0;
        int err = apfs_stream_get_extents(vol, stream->id, start, end, false, exts, EXTENT_BATCH, &len);
        if (err != 0) {
            return err;
        }
        for (size_t i = 0; i < len; i++) {
            uint64_t part_start = exts[i].logical_offset > start ? exts[i].logical_offset : start;
            uint64_t part_end = extent_end(&exts[i]) < end ? extent_end(&exts[i]) : end;
            err = remove_part(vol, stream->id, &exts[i], part_start, part_end);
            if (err != 0) {
                return err;
            }
            if (exts[i].phys_block == 0) {
                stream->sparse_bytes -= part_end - part_start;
            }
        }
        if (len < EXTENT_BATCH) {
            break;
        }
        start = extent_end(&exts[len - 1u]);
    }
    return 0;
}

static int append_hole(apfs_volume *vol, apfs_stream *stream, uint64_t end) {
    uint64_t start = stream->info.alloced_size;
    uint64_t length = end - start;
    stream->info.alloced_size = end;
    stream->sparse_bytes += length;
    if (start > 0) {
        apfs_extent last;
        int err = find_extent_le(vol, stream->id, start - 1u, &last);
        if (err != 0) {
            return err == -ENOENT ? -EIO : err;
        }
        if (last.phys_block == 0) {
            return put_extent(vol, stream->id, last.logical_offset, last.length + length, 0);
        }
    }
    return put_extent(vol, stream->id, start, length, 0);
}

static int add_blocks(apfs_volume *vol, uint64_t id, uint64_t offset, uint64_t paddr, uint64_t blocks) {
    if (offset > 0) {
        apfs_extent last;
        int err = find_extent_le(vol, id, offset - 1u, &last);
        if (err != 0 && err != -ENOENT) {
            return err;
        }
        if (err == 0 && last.phys_block != 0 && extent_end(&last) == offset &&
            last.phys_block + last.length / APFS_BLOCK_SIZE == paddr) {
            uint64_t start = 0;
            apfs_j_phys_ext_val_t val;
            err = find_phys_extent(vol, paddr - 1u, &start, &val);
            if (err != 0) {
                return err;
            }
            uint64_t len = val.len_and_kind & APFS_PEXT_LEN_MASK;
            if (val.refcnt == 1 && val.owning_obj_id == id && start + len == paddr) {
                err = put_extent(vol, id, last.logical_offset, last.length + blocks * APFS_BLOCK_SIZE, last.phys_block);
                return err != 0 ? err : put_phys_extent(vol, start, len + blocks, id, 1);
            }
        }
    }
    int err = put_extent(vol, id, offset, blocks * APFS_BLOCK_SIZE, paddr);
    return err != 0 ? err : put_phys_extent(vol, paddr, blocks, id, 1);
}

// Gets how many of the blocks belong to the open transaction and to this stream only, so that they can be overwritten.
static int count_writable(apfs_volume *vol, uint64_t paddr, uint64_t blocks, uint64_t *out) {
    *out = 0;
    bool is_new = false;
    uint64_t run = apfs_sm_tx_data_run(vol, paddr, blocks, &is_new);
    if (!is_new) {
        return 0;
    }
    uint64_t start = 0;
    apfs_j_phys_ext_val_t val;
    int err = find_phys_extent(vol, paddr, &start, &val);
    if (err == 0 && val.refcnt == 1) {
        uint64_t rest = start + (val.len_and_kind & APFS_PEXT_LEN_MASK) - paddr;
        *out = run < rest ? run : rest;
    }
    return err;
}

static int overwrite(apfs_volume *vol, uint64_t paddr, uint64_t start, const uint8_t *src, size_t count) {
    for (size_t done = 0; done < count;) {
        uint32_t in_block = (uint32_t)((start + done) & BLOCK_MASK);
        size_t len = APFS_BLOCK_SIZE - in_block < count - done ? APFS_BLOCK_SIZE - in_block : count - done;
        uint8_t *page = nullptr;
        uint32_t slot = 0;
        int err = apfs_cache_get(vol, paddr++, false, &page, &slot);
        if (err != 0) {
            return err;
        }
        apfs_cache_begin_write(&vol->cache, slot);
        memcpy(page + in_block, src + done, len);
        apfs_cache_end_write(&vol->cache, slot, true, false, vol->tx_xid);
        done += len;
    }
    return 0;
}

typedef struct {
    uint64_t start;
    uint64_t end;
    // The block that continues what is before `start` in the page, or 0.
    uint64_t next_block;
} new_range;

// Finds what new blocks for the range have to replace as well so that its pages remain in one piece.
static int complete_pages(apfs_volume *vol, const apfs_stream *stream, new_range *range) {
    apfs_extent exts[APFS_PAGE_BLOCKS];
    size_t len = 0;
    const uint64_t before = page_start(range->start);
    int err = apfs_stream_get_extents(vol, stream->id, before, range->start, true, exts, APFS_PAGE_BLOCKS, &len);
    if (err != 0) {
        return err;
    }
    const uint64_t start = range->start;
    for (size_t i = len; i > 0 && extent_end(&exts[i - 1u]) >= range->start; i--) {
        range->start = exts[i - 1u].logical_offset > before ? exts[i - 1u].logical_offset : before;
        const uint64_t next = exts[i - 1u].phys_block + (start - exts[i - 1u].logical_offset) / APFS_BLOCK_SIZE;
        const bool fits = next % APFS_PAGE_BLOCKS == start / APFS_BLOCK_SIZE % APFS_PAGE_BLOCKS;
        range->next_block = i == len && fits ? next : 0;
    }
    const uint64_t after = page_end(range->end);
    err = apfs_stream_get_extents(vol, stream->id, range->end, after, true, exts, APFS_PAGE_BLOCKS, &len);
    for (size_t i = 0; i < len && err == 0 && exts[i].logical_offset <= range->end; i++) {
        range->end = extent_end(&exts[i]) < after ? extent_end(&exts[i]) : after;
    }
    return err;
}

static int alloc_run(apfs_volume *vol, const apfs_stream *stream, new_range *range, uint64_t *out_paddr,
                     uint64_t *out_blocks) {
    const uint64_t start = range->start;
    const bool is_small = range->end < APFS_PAGE_SIZE && stream->info.alloced_size < APFS_PAGE_SIZE;
    apfs_block_place place = APFS_ANYWHERE;
    if (!is_small) {
        int err = complete_pages(vol, stream, range);
        if (err != 0) {
            return err;
        }
        const uint64_t replaced = range->start;
        if (range->next_block != 0) {
            range->start = start;
            err =
                apfs_sm_extend_data(vol, range->next_block, (range->end - range->start) / APFS_BLOCK_SIZE, out_blocks);
            if (err != 0 || *out_blocks > 0) {
                *out_paddr = range->next_block;
                return err;
            }
            range->start = replaced;
        }
        place = (apfs_block_place)(range->start / APFS_BLOCK_SIZE % APFS_PAGE_BLOCKS);
    }
    return apfs_sm_alloc_data(vol, (range->end - range->start) / APFS_BLOCK_SIZE, place, out_paddr, out_blocks);
}

// Writes what fits into one run of new blocks, and returns where it ends.
static int write_new_run(apfs_volume *vol, apfs_stream *stream, const uint8_t *src, uint64_t start, uint64_t end,
                         uint64_t *out_end) {
    const uint64_t limit = page_start(start) + MAX_RUN_BLOCKS * (uint64_t)APFS_BLOCK_SIZE;
    if (end > limit) {
        end = limit;
    }
    new_range range = {.start = round_down(start), .end = round_up(end)};
    uint64_t paddr = 0;
    uint64_t blocks = 0;
    int err = alloc_run(vol, stream, &range, &paddr, &blocks);
    if (err != 0) {
        return err;
    }
    vol->vsb.apfs_fs_alloc_count += blocks;
    vol->vsb.apfs_total_blocks_alloced += blocks;
    vol->vsb_dirty = true;

    const uint64_t first = range.start;
    const uint64_t run_end = first + blocks * APFS_BLOCK_SIZE;
    if (run_end < end) {
        end = run_end;
    }
    // The blocks that keep some of what they had.
    const uint64_t head_end = round_up(start);
    const uint64_t tail_start = round_down(end);
    uint8_t head[APFS_PAGE_SIZE];
    uint8_t tail[APFS_PAGE_SIZE];
    if (first < head_end) {
        err = read_blocks(vol, stream->id, head, (size_t)(head_end - first), first);
    }
    if (err == 0 && tail_start < run_end) {
        err = read_blocks(vol, stream->id, tail, (size_t)(run_end - tail_start), tail_start);
    }
    if (err == 0 && first < stream->info.alloced_size) {
        err = remove_range(vol, stream, first, run_end);
    }
    if (err != 0) {
        return err;
    }

    for (uint64_t block = first; block < run_end; block += APFS_BLOCK_SIZE) {
        uint8_t *page = nullptr;
        uint32_t slot = 0;
        err = apfs_cache_alloc_begin(vol, paddr + (block - first) / APFS_BLOCK_SIZE, false, false, &page, &slot);
        if (err != 0) {
            return err;
        }
        if (block < head_end) {
            memcpy(page, head + (block - first), APFS_BLOCK_SIZE);
        } else if (block >= tail_start) {
            memcpy(page, tail + (block - tail_start), APFS_BLOCK_SIZE);
        }
        uint64_t from = block > start ? block : start;
        uint64_t to = block + APFS_BLOCK_SIZE < end ? block + APFS_BLOCK_SIZE : end;
        if (from < to) {
            memcpy(page + (from - block), src + (from - start), (size_t)(to - from));
        }
        apfs_cache_end_write(&vol->cache, slot, true, false, vol->tx_xid);
    }
    if (run_end > stream->info.alloced_size) {
        stream->info.alloced_size = run_end;
    }
    *out_end = end;
    return add_blocks(vol, stream->id, first, paddr, blocks);
}

int apfs_stream_write(apfs_volume *vol, apfs_stream *stream, const void *buf, size_t count, uint64_t offset,
                      bool *out_moved) {
    const uint8_t *src = buf;
    const uint64_t end = offset + count;
    if (round_down(offset) > stream->info.alloced_size) {
        int err = append_hole(vol, stream, round_down(offset));
        if (err != 0) {
            return err;
        }
        *out_moved = true;
    }
    for (uint64_t cur = offset; cur < end;) {
        const uint64_t block = round_down(cur);
        apfs_extent ext;
        size_t found = 0;
        int err = 0;
        if (block < stream->info.alloced_size) {
            err = apfs_stream_get_extents(vol, stream->id, block, block + 1u, true, &ext, 1u, &found);
        }
        uint64_t writable = 0;
        uint64_t paddr = 0;
        if (err == 0 && found > 0) {
            uint64_t mapped_end = round_up(end) < extent_end(&ext) ? round_up(end) : extent_end(&ext);
            paddr = ext.phys_block + (block - ext.logical_offset) / APFS_BLOCK_SIZE;
            err = count_writable(vol, paddr, (mapped_end - block) / APFS_BLOCK_SIZE, &writable);
        }
        if (err != 0) {
            return err;
        }
        uint64_t next = block + writable * APFS_BLOCK_SIZE;
        if (writable > 0) {
            next = next < end ? next : end;
            err = overwrite(vol, paddr, cur, src + (cur - offset), (size_t)(next - cur));
        } else {
            err = write_new_run(vol, stream, src + (cur - offset), cur, end, &next);
            *out_moved = true;
        }
        if (err != 0) {
            return err;
        }
        cur = next;
    }
    if (end > stream->info.size) {
        stream->info.size = end;
    }
    stream->info.total_bytes_written += count;
    return 0;
}

static bool page_is_split(const apfs_extent *exts, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (exts[i].phys_block == 0) {
            return false;
        }
    }
    return len > 1u || (exts[0].phys_block - exts[0].logical_offset / APFS_BLOCK_SIZE) % APFS_PAGE_BLOCKS != 0;
}

int apfs_stream_find_split(apfs_volume *vol, const apfs_stream *stream, uint64_t *io_start, uint64_t *io_end) {
    const uint64_t end = page_start(*io_end < stream->info.alloced_size ? *io_end : stream->info.alloced_size);
    uint64_t first = page_end(*io_start);
    uint64_t last = first;
    while (last < end && last - first < MAX_RUN_BLOCKS * (uint64_t)APFS_BLOCK_SIZE) {
        apfs_extent exts[APFS_PAGE_BLOCKS];
        size_t len = 0;
        int err =
            apfs_stream_get_extents(vol, stream->id, last, last + APFS_PAGE_SIZE, false, exts, APFS_PAGE_BLOCKS, &len);
        if (err != 0 || len == 0) {
            return err != 0 ? err : -EIO;
        }
        if (page_is_split(exts, len)) {
            last += APFS_PAGE_SIZE;
        } else if (last > first) {
            break;
        } else {
            first = len == 1u ? page_start(extent_end(&exts[0])) : last + APFS_PAGE_SIZE;
            last = first;
        }
    }
    *io_start = first;
    *io_end = last;
    return 0;
}

int apfs_stream_join(apfs_volume *vol, apfs_stream *stream, uint64_t start, uint64_t end) {
    uint8_t *buf = malloc((size_t)(end - start));
    if (!buf) {
        return -ENOMEM;
    }
    int err = read_blocks(vol, stream->id, buf, (size_t)(end - start), start);
    for (uint64_t cur = start; cur < end && err == 0;) {
        err = write_new_run(vol, stream, buf + (cur - start), cur, end, &cur);
    }
    free(buf);
    return err;
}

int apfs_stream_extend(apfs_volume *vol, apfs_stream *stream, uint64_t size) {
    stream->info.size = size;
    return round_up(size) > stream->info.alloced_size ? append_hole(vol, stream, round_up(size)) : 0;
}

int apfs_stream_shrink(apfs_volume *vol, apfs_stream *stream, uint64_t size, uint32_t max_extents, bool *out_done) {
    *out_done = false;
    const uint64_t keep = round_up(size);
    while (stream->info.alloced_size > keep) {
        if (max_extents-- == 0) {
            return 0;
        }
        apfs_extent last;
        int err = find_extent_le(vol, stream->id, UINT64_MAX, &last);
        if (err != 0) {
            return err == -ENOENT ? -EIO : err;
        }
        uint64_t start = last.logical_offset > keep ? last.logical_offset : keep;
        err = remove_part(vol, stream->id, &last, start, extent_end(&last));
        if (err != 0) {
            return err;
        }
        if (last.phys_block == 0) {
            stream->sparse_bytes -= extent_end(&last) - start;
        }
        stream->info.alloced_size = start;
        if (stream->info.size > start) {
            stream->info.size = start;
        }
    }
    if (size < stream->info.size && size < keep) {
        static const uint8_t zeros[APFS_BLOCK_SIZE];
        apfs_extent ext;
        size_t found = 0;
        int err = apfs_stream_get_extents(vol, stream->id, size, size + 1u, true, &ext, 1u, &found);
        if (err == 0 && found > 0) {
            bool moved = false;
            err = apfs_stream_write(vol, stream, zeros, (size_t)(keep - size), size, &moved);
        }
        if (err != 0) {
            return err;
        }
    }
    stream->info.size = size;
    *out_done = true;
    return 0;
}

int apfs_stream_punch(apfs_volume *vol, apfs_stream *stream, uint64_t start, uint64_t end, uint64_t *out_end) {
    apfs_extent exts[EXTENT_BATCH];
    size_t len = 0;
    end = end < stream->info.alloced_size ? end : stream->info.alloced_size;
    *out_end = end;
    int err = apfs_stream_get_extents(vol, stream->id, start, end, false, exts, EXTENT_BATCH, &len);
    if (err != 0 || len == 0) {
        return err;
    }
    if (extent_end(&exts[len - 1u]) < end) {
        end = extent_end(&exts[len - 1u]);
        *out_end = end;
    }
    err = remove_range(vol, stream, start, end);
    if (err != 0) {
        return err;
    }
    stream->sparse_bytes += end - start;
    if (start > 0) {
        apfs_extent last;
        err = find_extent_le(vol, stream->id, start - 1u, &last);
        if (err != 0) {
            return err == -ENOENT ? -EIO : err;
        }
        start = last.phys_block == 0 ? last.logical_offset : start;
    }
    if (end < stream->info.alloced_size) {
        apfs_extent next;
        err = find_extent_le(vol, stream->id, end, &next);
        if (err != 0) {
            return err == -ENOENT ? -EIO : err;
        }
        if (next.phys_block == 0) {
            err = delete_extent(vol, stream->id, next.logical_offset);
            end = extent_end(&next);
        }
    }
    return err != 0 ? err : put_extent(vol, stream->id, start, end - start, 0);
}

int apfs_stream_copy(apfs_volume *vol, apfs_stream *stream, uint64_t size) {
    const uint64_t end = round_up(size);
    const uint64_t id = vol->vsb.apfs_next_obj_id++;
    vol->vsb_dirty = true;
    uint64_t copied = 0;
    uint64_t sparse = 0;
    while (copied < end) {
        apfs_extent exts[EXTENT_BATCH];
        size_t len = 0;
        int err = apfs_stream_get_extents(vol, stream->id, copied, end, false, exts, EXTENT_BATCH, &len);
        if (err != 0) {
            return err;
        }
        for (size_t i = 0; i < len; i++) {
            uint64_t start = exts[i].logical_offset;
            copied = extent_end(&exts[i]) < end ? extent_end(&exts[i]) : end;
            err = put_extent(vol, id, start, copied - start, exts[i].phys_block);
            if (err == 0 && exts[i].phys_block != 0) {
                err = adjust_block_refs(vol, exts[i].phys_block, (copied - start) / APFS_BLOCK_SIZE, 1);
            } else if (err == 0) {
                sparse += copied - start;
            }
            if (err != 0) {
                return err;
            }
        }
        if (len < EXTENT_BATCH) {
            break;
        }
    }
    stream->id = id;
    stream->sparse_bytes = sparse;
    stream->info.alloced_size = copied;
    if (stream->info.size > copied) {
        stream->info.size = copied;
    }
    return 0;
}

int apfs_stream_unshare(apfs_volume *vol, apfs_stream *stream, uint64_t size) {
    const uint64_t id = stream->id;
    uint32_t refs = 0;
    int err = apfs_stream_get_refs(vol, id, &refs);
    if (err != 0 || refs == 1u) {
        return err;
    }
    err = apfs_stream_copy(vol, stream, size);
    if (err == 0) {
        err = apfs_stream_set_refs(vol, stream->id, 1u);
    }
    return err != 0 ? err : apfs_stream_set_refs(vol, id, refs - 1u);
}
