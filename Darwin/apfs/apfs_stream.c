#include "apfs/apfs_internal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/uio.h>

// The extents of a stream cover it without gaps from 0 to its `alloced_size`, holes included, as Apple's implementation
// requires.
//
// The kernel maps the pages of a stream from the image, so the blocks of a page are in a row there and at the same
// place in a page. Only streams that are smaller than a page can be anywhere.
//
// Blocks that only one stream has are overwritten in place.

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

static uint64_t block_at(const apfs_extent *ext, uint64_t offset) {
    return ext->phys_block + (offset - ext->logical_offset) / APFS_BLOCK_SIZE;
}

static uint64_t image_offset(const apfs_extent *ext, uint64_t offset) {
    return ext->phys_block * APFS_BLOCK_SIZE + (offset - ext->logical_offset);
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
            if (delta < 0 && val.refcnt + delta == 1) {
                err = apfs_sm_keep_blocks(vol, paddr, part_len);
            }
            if (err == 0) {
                err = put_phys_extent(vol, paddr, part_len, val.owning_obj_id, val.refcnt + delta);
            }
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
            err = apfs_image_read(vol->fd, dst + (cur - offset), (size_t)(part_end - cur), image_offset(ext, cur));
            if (err != 0) {
                return err;
            }
            cur = part_end;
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

// Gets whether the first of these blocks belongs to this stream only and can be overwritten, and how many of them are
// the same in that.
static int find_writable(apfs_volume *vol, uint64_t id, uint64_t paddr, uint64_t blocks, bool *out_is_writable,
                         uint64_t *out_run) {
    *out_is_writable = false;
    uint64_t start = 0;
    apfs_j_phys_ext_val_t val;
    int err = find_phys_extent(vol, paddr, &start, &val);
    if (err != 0) {
        return err;
    }
    *out_run = MIN(blocks, start + (val.len_and_kind & APFS_PEXT_LEN_MASK) - paddr);
    if (val.refcnt == 1) {
        *out_run = apfs_sm_writable_run(vol, id, paddr, *out_run, out_is_writable);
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

static bool pinned_data(const apfs_volume *vol, uint64_t offset, size_t size) {
    const uint64_t first = offset / APFS_BLOCK_SIZE;
    return apfs_sm_is_pinned(vol, first, round_up(offset + size) / APFS_BLOCK_SIZE - first);
}

static int write_parts(const apfs_volume *vol, uint64_t offset, const struct iovec parts[static 3], size_t size) {
    if (parts[1].iov_base && pwritev(vol->fd, parts, 3, (off_t)offset) == (ssize_t)size) {
        return 0;
    }
    int err = 0;
    for (size_t i = 0; i < 3u && err == 0; i++) {
        const uint64_t end = offset + parts[i].iov_len;
        err = parts[i].iov_base ? apfs_image_write(vol->fd, parts[i].iov_base, parts[i].iov_len, offset)
                                : apfs_image_zero(vol->fd, offset, end, true);
        offset = end;
    }
    return err;
}

static int write_data(apfs_volume *vol, const apfs_stream *stream, uint64_t offset,
                      const struct iovec parts[static 3]) {
    const size_t size = parts[0].iov_len + parts[1].iov_len + parts[2].iov_len;
    int err = parts[1].iov_base && parts[1].iov_len == size ? apfs_image_write(vol->fd, parts[1].iov_base, size, offset)
                                                            : write_parts(vol, offset, parts, size);
    if (err == 0 && stream->is_file && parts[1].iov_base) {
        apfs_note_cached_write(vol, size);
    }
    return err == -ENOSPC ? apfs_op_host_full(vol, round_up(size) / APFS_BLOCK_SIZE) : err;
}

// Writes what fits into one run of new blocks, and returns where it ends. Without `src` that is zeros.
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
    // What the blocks keep.
    uint8_t head[APFS_PAGE_SIZE];
    uint8_t tail[APFS_PAGE_SIZE];
    const size_t head_size = (size_t)(start - first);
    const size_t tail_size = (size_t)(run_end - end);
    err = read_blocks(vol, stream->id, head, head_size, first);
    if (err == 0) {
        err = read_blocks(vol, stream->id, tail, tail_size, end);
    }
    if (err == 0) {
        err = write_data(
            vol, stream, paddr * APFS_BLOCK_SIZE,
            (struct iovec[]){{head, head_size}, {(void *)(uintptr_t)src, (size_t)(end - start)}, {tail, tail_size}});
    }
    if (err == 0 && first < stream->info.alloced_size) {
        err = remove_range(vol, stream, first, run_end);
    }
    if (err != 0) {
        return err;
    }

    if (run_end > stream->info.alloced_size) {
        stream->info.alloced_size = run_end;
    }
    *out_end = end;
    return add_blocks(vol, stream->id, first, paddr, blocks);
}

// Finds what is the first part of the range: blocks in one piece that can be overwritten, or otherwise where new ones
// have to go.
static int find_part(apfs_volume *vol, const apfs_stream *stream, uint64_t start, uint64_t end, bool *out_is_writable,
                     uint64_t *out_position, uint64_t *out_end) {
    *out_is_writable = false;
    *out_end = end;
    end = MIN(end, stream->info.alloced_size);
    for (uint64_t cur = start; cur < end;) {
        apfs_extent ext;
        size_t found = 0;
        int err = apfs_stream_get_extents(vol, stream->id, cur, end, true, &ext, 1u, &found);
        if (err != 0 || found == 0) {
            return err;
        }
        cur = MAX(cur, ext.logical_offset);
        const uint64_t block = round_down(cur);
        const uint64_t blocks = (MIN(round_up(end), extent_end(&ext)) - block) / APFS_BLOCK_SIZE;
        bool is_writable = false;
        uint64_t run = 0;
        err = find_writable(vol, stream->id, block_at(&ext, block), blocks, &is_writable, &run);
        if (err != 0) {
            return err;
        }
        const uint64_t run_end = MIN(block + run * APFS_BLOCK_SIZE, end);
        if (is_writable && cur == start) {
            *out_is_writable = true;
            *out_position = image_offset(&ext, cur);
            *out_end = run_end;
            return 0;
        }
        if (is_writable) {
            *out_end = cur;
            return 0;
        }
        cur = run_end;
    }
    return 0;
}

static int write_range(apfs_volume *vol, apfs_stream *stream, const uint8_t *src, uint64_t start, uint64_t end,
                       bool *out_moved) {
    for (uint64_t cur = start; cur < end;) {
        bool is_writable = false;
        uint64_t position = 0;
        uint64_t part_end = 0;
        int err = find_part(vol, stream, cur, end, &is_writable, &position, &part_end);
        if (err != 0) {
            return err;
        }
        const uint8_t *data = src + (cur - start);
        if (is_writable) {
            err = write_data(vol, stream, position,
                             (struct iovec[]){{}, {(void *)(uintptr_t)data, (size_t)(part_end - cur)}, {}});
            cur = part_end;
        } else {
            err = write_new_run(vol, stream, data, cur, part_end, &cur);
            *out_moved = true;
        }
        if (err != 0) {
            return err;
        }
    }
    return 0;
}

// Zeros what the stream has in the range, except for holes.
static int clear(apfs_volume *vol, apfs_stream *stream, uint64_t start, uint64_t end, bool *out_moved) {
    static const uint8_t zeros[APFS_PAGE_SIZE];
    end = MIN(end, stream->info.alloced_size);
    while (start < end) {
        apfs_extent ext;
        size_t found = 0;
        int err = apfs_stream_get_extents(vol, stream->id, start, end, true, &ext, 1u, &found);
        if (err != 0 || found == 0) {
            return err;
        }
        start = MAX(start, ext.logical_offset);
        bool is_writable = false;
        uint64_t position = 0;
        uint64_t part_end = 0;
        err = find_part(vol, stream, start, MIN(extent_end(&ext), end), &is_writable, &position, &part_end);
        if (err == 0 && is_writable) {
            const size_t size = (size_t)(part_end - start);
            err = apfs_image_zero(vol->fd, position, position + size, !pinned_data(vol, position, size));
            if (err == -ENOSPC) {
                return apfs_op_host_full(vol, round_up(size) / APFS_BLOCK_SIZE);
            }
        } else if (err == 0) {
            part_end = MIN(part_end, page_start(start) + APFS_PAGE_SIZE);
            err = write_range(vol, stream, zeros, start, part_end, out_moved);
        }
        if (err != 0) {
            return err;
        }
        start = part_end;
    }
    return 0;
}

// Programs can write to what follows the end of the file in the last page of a mapping, and blocks that are there for
// later can have anything in them.
static int clear_tail(apfs_volume *vol, apfs_stream *stream, uint64_t end, bool *out_moved) {
    const uint64_t start = stream->info.size;
    end = MIN(end, stream->info.alloced_size);
    if (start < end && end - start <= APFS_PAGE_SIZE) {
        uint8_t data[APFS_PAGE_SIZE];
        const size_t size = (size_t)(end - start);
        int err = read_blocks(vol, stream->id, data, size, start);
        if (err != 0 || (data[0] == 0 && memcmp(data, data + 1, size - 1u) == 0)) {
            return err;
        }
    }
    return clear(vol, stream, start, end, out_moved);
}

int apfs_stream_write(apfs_volume *vol, apfs_stream *stream, const void *buf, size_t count, uint64_t offset,
                      bool *out_moved) {
    int err = clear_tail(vol, stream, offset, out_moved);
    if (err == 0 && round_down(offset) > stream->info.alloced_size) {
        err = append_hole(vol, stream, round_down(offset));
        *out_moved = true;
    }
    if (err == 0) {
        err = write_range(vol, stream, buf, offset, offset + count, out_moved);
    }
    if (err != 0) {
        return err;
    }
    stream->info.size = MAX(stream->info.size, offset + count);
    stream->info.total_bytes_written += count;
    return 0;
}

static int map_run(apfs_volume *vol, const apfs_stream *stream, uint64_t page, uint64_t limit, apfs_map_kind kind,
                   bool can_move, apfs_extent *run) {
    apfs_extent exts[APFS_PAGE_BLOCKS];
    size_t len = 0;
    int err =
        apfs_stream_get_extents(vol, stream->id, page, page + APFS_PAGE_SIZE, false, exts, APFS_PAGE_BLOCKS, &len);
    if (err != 0 || len == 0) {
        return err != 0 ? err : -EIO;
    }
    *run = (apfs_extent){.logical_offset = page};
    const apfs_extent *ext = &exts[0];
    const uint64_t end = MIN(page_start(extent_end(ext)), limit);
    if (ext->phys_block != 0 && end > page && image_offset(ext, page) % APFS_PAGE_SIZE == 0) {
        uint64_t blocks = (end - page) / APFS_BLOCK_SIZE;
        const uint64_t block = block_at(ext, page);
        if (kind != APFS_MAP_PRIVATE) {
            bool writable = false;
            err = find_writable(vol, stream->id, block, blocks, &writable, &blocks);
            if (err != 0 || !writable) {
                return err;
            }
        }
        run->phys_block = block;
        run->length = page_start(blocks * APFS_BLOCK_SIZE);
    } else if (!can_move || (kind == APFS_MAP_PRIVATE && page + APFS_PAGE_SIZE > stream->info.alloced_size)) {
        run->length = MAX(APFS_PAGE_SIZE, end - page);
    } else if (kind != APFS_MAP_FAULT) {
        for (size_t i = 0; i < len; i++) {
            if (exts[i].phys_block == 0) {
                const uint64_t hole_end = MIN(page_start(extent_end(&exts[i])), limit);
                run->length = MAX(APFS_PAGE_SIZE, hole_end - page);
            }
        }
    }
    return 0;
}

static int apfs_stream_move(apfs_volume *vol, apfs_stream *stream, uint64_t start, uint64_t end) {
    uint8_t *buf = malloc((size_t)(end - start));
    if (!buf) {
        return -ENOMEM;
    }
    int err = 0;
    while (start < end && err == 0) {
        apfs_extent ext;
        size_t found = 0;
        err = apfs_stream_get_extents(vol, stream->id, start, end, true, &ext, 1u, &found);
        const uint64_t data = found > 0 ? MAX(page_start(ext.logical_offset), start) : end;
        if (err != 0) {
            break;
        }
        if (data > start) {
            err = write_new_run(vol, stream, nullptr, start, data, &start);
            continue;
        }
        const uint64_t data_end = MIN(page_end(extent_end(&ext)), end);
        const size_t size = (size_t)(data_end - start);
        ssize_t n = apfs_stream_read(vol, stream, buf, size, start);
        if (n < 0) {
            err = (int)n;
            break;
        }
        memset(buf + n, 0, size - (size_t)n);
        for (uint64_t from = start; start < data_end && err == 0;) {
            err = write_new_run(vol, stream, buf + (start - from), start, data_end, &start);
        }
    }
    free(buf);
    return err;
}

int apfs_stream_align(apfs_volume *vol, apfs_stream *stream, apfs_map_request request, bool can_move, apfs_extent *out,
                      size_t capacity, apfs_map_batch *batch, bool *out_moved) {
    const bool shared = request.kind != APFS_MAP_PRIVATE;
    const uint64_t file_end = page_end(stream->info.size);
    const uint64_t file_pages = file_end / APFS_PAGE_SIZE;
    uint64_t next = MIN(request.start, file_pages) * APFS_PAGE_SIZE;
    uint64_t end = MIN(request.end, file_pages) * APFS_PAGE_SIZE;
    *batch = (apfs_map_batch){};
    if (request.kind == APFS_MAP_FAULT) {
        if (request.fault < request.start || request.fault >= MIN(request.end, file_pages)) {
            return -EFAULT;
        }
        const uint64_t fault = request.fault * APFS_PAGE_SIZE;
        apfs_extent ext;
        int err = find_extent_le(vol, stream->id, fault, &ext);
        if (err != 0) {
            return err;
        }
        next = MAX(next, MIN(fault, page_end(ext.logical_offset)));
        if (extent_end(&ext) < stream->info.size) {
            end = MIN(end, MAX(fault + APFS_PAGE_SIZE, page_start(extent_end(&ext))));
        }
    }
    if (shared && next < end) {
        const uint64_t id = stream->id;
        int err = apfs_stream_unshare(vol, stream, stream->info.size);
        if (err != 0) {
            return err;
        }
        *out_moved = stream->id != id;
    }
    uint64_t remaining = MAX_RUN_BLOCKS * (uint64_t)APFS_BLOCK_SIZE;
    uint64_t moved_end = 0;
    uint64_t limit = end;
    while (next < limit && batch->count < capacity) {
        const uint64_t page = next;
        apfs_extent run;
        int err = map_run(vol, stream, page, limit, request.kind, can_move, &run);
        if (err != 0) {
            return err;
        }
        if (run.length != 0) {
            if (run.phys_block != 0) {
                out[batch->count++] = run;
            }
            next += run.length;
            continue;
        }
        if (!shared && !*out_moved) {
            err = apfs_stream_unshare(vol, stream, stream->info.size);
            if (err != 0) {
                return err;
            }
        }
        const uint64_t pages = MIN(capacity - batch->count, remaining / APFS_PAGE_SIZE);
        const uint64_t stop = MIN(limit, page + pages * APFS_PAGE_SIZE);
        moved_end = page + APFS_PAGE_SIZE;
        while (moved_end < stop) {
            err = map_run(vol, stream, moved_end, stop, request.kind, can_move, &run);
            if (err != 0) {
                return err;
            }
            if (run.length != 0) {
                break;
            }
            moved_end += APFS_PAGE_SIZE;
        }
        err = apfs_stream_move(vol, stream, page, moved_end);
        if (err != 0) {
            return err;
        }
        *out_moved = true;
        remaining -= moved_end - page;
        if (remaining == 0) {
            limit = moved_end;
        }
    }
    batch->next = next / APFS_PAGE_SIZE;
    batch->done = next >= end;
    if (shared && batch->count != 0 && extent_end(&out[batch->count - 1]) == file_end && moved_end != file_end) {
        return apfs_stream_clear_last_page(vol, stream, out_moved);
    }
    return 0;
}

int apfs_stream_clear_last_page(apfs_volume *vol, apfs_stream *stream, bool *out_moved) {
    return clear_tail(vol, stream, page_end(stream->info.size), out_moved);
}

int apfs_stream_extend(apfs_volume *vol, apfs_stream *stream, uint64_t size) {
    bool moved = false;
    int err = clear_tail(vol, stream, page_end(size), &moved);
    if (err == 0 && round_up(size) > stream->info.alloced_size) {
        err = append_hole(vol, stream, round_up(size));
    }
    stream->info.size = size;
    return err;
}

int apfs_stream_trim(apfs_volume *vol, apfs_stream *stream, uint64_t size, uint32_t max_extents, bool *out_done) {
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
        uint64_t start = MAX(last.logical_offset, keep);
        err = remove_part(vol, stream->id, &last, start, extent_end(&last));
        if (err != 0) {
            return err;
        }
        if (last.phys_block == 0) {
            stream->sparse_bytes -= extent_end(&last) - start;
        }
        stream->info.alloced_size = start;
        stream->info.size = MIN(stream->info.size, start);
    }
    stream->info.size = MIN(stream->info.size, size);
    *out_done = true;
    return 0;
}

int apfs_stream_clear(apfs_volume *vol, apfs_stream *stream, uint64_t start, uint64_t end) {
    bool moved = false;
    return clear(vol, stream, start, end, &moved);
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

// Shared mappings go on writing to the blocks of the stream that they have, so the copy gets others.
static int copy_mapped(apfs_volume *vol, const apfs_stream *stream, apfs_stream *copy, uint64_t end) {
    int err = 0;
    while (copy->info.alloced_size < end && err == 0) {
        const uint64_t start = copy->info.alloced_size;
        const uint64_t part_end = MIN(end, page_start(start) + MAX_RUN_BLOCKS * (uint64_t)APFS_BLOCK_SIZE);
        uint8_t *buf = malloc((size_t)(part_end - start));
        if (!buf) {
            return -ENOMEM;
        }
        err = read_blocks(vol, stream->id, buf, (size_t)(part_end - start), start);
        bool moved = false;
        if (err == 0) {
            err = write_range(vol, copy, buf, start, part_end, &moved);
        }
        free(buf);
    }
    return err;
}

static int share_blocks(apfs_volume *vol, apfs_stream *copy, const apfs_extent *ext, uint64_t end) {
    const uint64_t start = copy->info.alloced_size;
    const uint64_t paddr = block_at(ext, start);
    copy->info.alloced_size = end;
    int err = put_extent(vol, copy->id, start, end - start, paddr);
    return err != 0 ? err : adjust_block_refs(vol, paddr, (end - start) / APFS_BLOCK_SIZE, 1);
}

int apfs_stream_copy(apfs_volume *vol, apfs_stream *stream, uint64_t size) {
    const uint64_t end = round_up(size);
    apfs_stream copy = {.id = vol->vsb.apfs_next_obj_id++, .info = stream->info, .is_file = stream->is_file};
    copy.info.alloced_size = 0;
    vol->vsb_dirty = true;
    while (copy.info.alloced_size < end) {
        apfs_extent exts[EXTENT_BATCH];
        size_t len = 0;
        int err =
            apfs_stream_get_extents(vol, stream->id, copy.info.alloced_size, end, false, exts, EXTENT_BATCH, &len);
        for (size_t i = 0; i < len && err == 0; i++) {
            const uint64_t ext_end = MIN(extent_end(&exts[i]), end);
            if (exts[i].phys_block == 0) {
                err = append_hole(vol, &copy, ext_end);
            }
            while (copy.info.alloced_size < ext_end && err == 0) {
                const uint64_t start = copy.info.alloced_size;
                bool is_mapped = false;
                const uint64_t run =
                    apfs_sm_mapped_run(vol, block_at(&exts[i], start), (ext_end - start) / APFS_BLOCK_SIZE, &is_mapped);
                const uint64_t run_end = start + run * APFS_BLOCK_SIZE;
                err =
                    is_mapped ? copy_mapped(vol, stream, &copy, run_end) : share_blocks(vol, &copy, &exts[i], run_end);
            }
        }
        if (err != 0) {
            return err;
        }
        if (len < EXTENT_BATCH) {
            break;
        }
    }
    copy.info.size = MIN(copy.info.size, copy.info.alloced_size);
    *stream = copy;
    return 0;
}

int apfs_stream_drop_ref(apfs_volume *vol, uint64_t id, uint32_t refs) {
    if (refs == 2u) {
        apfs_sm_keep_stream(vol, id);
    }
    return apfs_stream_set_refs(vol, id, refs - 1u);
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
    return err != 0 ? err : apfs_stream_drop_ref(vol, id, refs);
}
