#include "apfs/apfs_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum {
    DEFAULT_VOLUME_BLOCKS = 65536u,
    WRITEBACK_THRESHOLD = 16u << 20,
};

uint64_t apfs_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

void apfs_random_uuid(uint8_t uuid[16]) {
    arc4random_buf(uuid, 16);
    uuid[6] = (uint8_t)((uuid[6] & 0x0Fu) | 0x40u);
    uuid[8] = (uint8_t)((uuid[8] & 0x3Fu) | 0x80u);
}

static int pwrite_block(int fd, uint64_t paddr, const void *buf) {
    return apfs_image_write(fd, buf, APFS_BLOCK_SIZE, paddr * APFS_BLOCK_SIZE);
}

static int pread_block(int fd, uint64_t paddr, void *buf) {
    return apfs_image_read(fd, buf, APFS_BLOCK_SIZE, paddr * APFS_BLOCK_SIZE);
}

static int sync_fd(int fd, bool full_sync) {
    if (fcntl(fd, full_sync ? F_FULLFSYNC : F_BARRIERFSYNC) == 0) {
        return 0;
    }
    if ((errno == ENOTSUP || errno == ENOTTY || errno == EINVAL) && fsync(fd) == 0) {
        return 0;
    }
    return errno == ENOSPC ? -EIO : -errno;
}

static bool is_zero_uuid(const uint8_t uuid[16]) {
    uint8_t acc = 0;
    for (size_t i = 0; i < 16u; i++) {
        acc |= uuid[i];
    }
    return acc == 0;
}

static void stamp_cksum(void *block) {
    uint64_t ck = apfs_fletcher64(block, APFS_BLOCK_SIZE);
    memcpy(block, &ck, sizeof(ck));
}

static void init_empty_btree(uint8_t *page, uint64_t oid, uint64_t xid, uint32_t otype, uint32_t osubtype,
                             uint16_t btn_flags, uint32_t bt_flags, uint32_t ksz, uint32_t vsz) {
    memset(page, 0, APFS_BLOCK_SIZE);
    apfs_btree_node_phys_t *n = (apfs_btree_node_phys_t *)page;
    n->btn_o.o_oid = oid;
    n->btn_o.o_xid = xid;
    n->btn_o.o_type = otype;
    n->btn_o.o_subtype = osubtype;
    n->btn_flags = btn_flags;
    n->btn_level = 0;
    n->btn_nkeys = 0;
    uint32_t vbase = APFS_BLOCK_SIZE - (uint32_t)sizeof(apfs_btree_info_t);
    uint16_t toc_len = 64u;
    if (btn_flags & APFS_BTNODE_FIXED_KV_SIZE) {
        uint32_t avail = vbase - (uint32_t)sizeof(apfs_btree_node_phys_t);
        uint32_t max_keys = avail / ((uint32_t)sizeof(apfs_kvoff_t) + ksz + vsz);
        toc_len = (uint16_t)((max_keys * (uint32_t)sizeof(apfs_kvoff_t) + 63u) & ~63u);
    }
    n->btn_table_space.off = 0;
    n->btn_table_space.len = toc_len;
    n->btn_free_space.off = 0;
    n->btn_free_space.len = (uint16_t)(vbase - sizeof(apfs_btree_node_phys_t) - toc_len);
    n->btn_key_free_list.off = APFS_BTOFFSET_INVALID;
    n->btn_val_free_list.off = APFS_BTOFFSET_INVALID;
    apfs_btree_info_t info = {
        .bt_fixed = {.bt_flags = bt_flags, .bt_node_size = APFS_BLOCK_SIZE, .bt_key_size = ksz, .bt_val_size = vsz},
        .bt_longest_key = ksz,
        .bt_longest_val = vsz,
        .bt_key_count = 0,
        .bt_node_count = 1u,
    };
    memcpy(page + vbase, &info, sizeof(info));
    stamp_cksum(page);
}

static void init_single_omap_btree(uint8_t *page, uint64_t paddr, uint64_t xid, uint64_t map_oid, uint64_t map_paddr) {
    memset(page, 0, APFS_BLOCK_SIZE);
    apfs_btree_node_phys_t *n = (apfs_btree_node_phys_t *)page;
    n->btn_o.o_oid = paddr;
    n->btn_o.o_xid = xid;
    n->btn_o.o_type = APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_BTREE;
    n->btn_o.o_subtype = APFS_OBJECT_TYPE_OMAP;
    n->btn_flags = APFS_BTNODE_ROOT | APFS_BTNODE_LEAF | APFS_BTNODE_FIXED_KV_SIZE;
    n->btn_level = 0;
    n->btn_nkeys = 1u;
    n->btn_table_space.off = 0;
    n->btn_table_space.len = 448u;
    uint32_t kbase = (uint32_t)sizeof(apfs_btree_node_phys_t) + 448u;
    uint32_t vbase = APFS_BLOCK_SIZE - (uint32_t)sizeof(apfs_btree_info_t);

    apfs_omap_key_t k = {.ok_oid = map_oid, .ok_xid = xid};
    apfs_omap_val_t v = {.ov_flags = 0, .ov_size = APFS_BLOCK_SIZE, .ov_paddr = (int64_t)map_paddr};
    memcpy(page + kbase, &k, sizeof(k));
    memcpy(page + vbase - sizeof(v), &v, sizeof(v));
    apfs_kvoff_t kv = {.k = 0, .v = (uint16_t)sizeof(v)};
    memcpy(page + sizeof(apfs_btree_node_phys_t), &kv, sizeof(kv));

    n->btn_free_space.off = (uint16_t)sizeof(k);
    n->btn_free_space.len = (uint16_t)((vbase - sizeof(v)) - (kbase + sizeof(k)));
    n->btn_key_free_list.off = APFS_BTOFFSET_INVALID;
    n->btn_val_free_list.off = APFS_BTOFFSET_INVALID;

    apfs_btree_info_t info = {
        .bt_fixed =
            {
                .bt_flags = APFS_BTREE_SEQUENTIAL_INSERT | APFS_BTREE_PHYSICAL,
                .bt_node_size = APFS_BLOCK_SIZE,
                .bt_key_size = sizeof(apfs_omap_key_t),
                .bt_val_size = sizeof(apfs_omap_val_t),
            },
        .bt_longest_key = sizeof(apfs_omap_key_t),
        .bt_longest_val = sizeof(apfs_omap_val_t),
        .bt_key_count = 1u,
        .bt_node_count = 1u,
    };
    memcpy(page + vbase, &info, sizeof(info));
    stamp_cksum(page);
}

static size_t build_dir_inode_val(uint8_t *buf, uint64_t ino, uint64_t parent_id, const char *name, uint16_t mode,
                                  uint64_t now) {
    size_t nlen = strlen(name) + 1u;
    size_t naligned = (nlen + 7u) & ~7u;
    size_t total = sizeof(apfs_j_inode_val_t) + sizeof(apfs_xf_blob_t) + sizeof(apfs_x_field_t) + naligned;
    memset(buf, 0, total);
    apfs_j_inode_val_t *iv = (apfs_j_inode_val_t *)buf;
    iv->parent_id = parent_id;
    iv->private_id = ino;
    iv->create_time = now;
    iv->mod_time = now;
    iv->change_time = now;
    iv->access_time = now;
    iv->internal_flags = APFS_INODE_NO_RSRC_FORK;
    iv->nchildren = 0;
    iv->mode = mode;

    apfs_xf_blob_t *xf = (apfs_xf_blob_t *)(buf + sizeof(apfs_j_inode_val_t));
    xf->xf_num_exts = 1u;
    xf->xf_used_data = (uint16_t)naligned;
    apfs_x_field_t *f = (apfs_x_field_t *)(buf + sizeof(apfs_j_inode_val_t) + sizeof(apfs_xf_blob_t));
    f->x_type = APFS_INO_EXT_TYPE_NAME;
    f->x_flags = APFS_XF_DO_NOT_COPY;
    f->x_size = (uint16_t)nlen;
    memcpy((uint8_t *)(f + 1), name, nlen);
    return total;
}

static void init_initial_fsroot(uint8_t *page, uint64_t root_oid, uint64_t xid, bool case_insensitive, uint64_t now) {
    memset(page, 0, APFS_BLOCK_SIZE);
    apfs_btree_node_phys_t *n = (apfs_btree_node_phys_t *)page;
    n->btn_o.o_oid = root_oid;
    n->btn_o.o_xid = xid;
    n->btn_o.o_type = APFS_OBJ_VIRTUAL | APFS_OBJECT_TYPE_BTREE;
    n->btn_o.o_subtype = APFS_OBJECT_TYPE_FSTREE;
    n->btn_flags = APFS_BTNODE_ROOT | APFS_BTNODE_LEAF;
    n->btn_level = 0;
    n->btn_nkeys = 4u;
    n->btn_table_space.off = 0;
    n->btn_table_space.len = 64u;

    uint32_t kbase = (uint32_t)sizeof(apfs_btree_node_phys_t) + n->btn_table_space.len;
    uint32_t vbase = APFS_BLOCK_SIZE - (uint32_t)sizeof(apfs_btree_info_t);
    uint32_t kcur = 0;
    uint32_t vcur = 0;
    uint32_t max_k = 0;
    uint32_t max_v = 0;

    const char *dnames[2] = {"private-dir", "root"};
    uint64_t dfids[2] = {APFS_PRIV_DIR_INO, APFS_ROOT_INO};
    for (int i = 0; i < 2; i++) {
        size_t slen = strlen(dnames[i]);
        uint16_t kl = (uint16_t)(sizeof(apfs_j_drec_hashed_key_t) + slen + 1u);
        uint8_t kbuf[64];
        apfs_j_drec_hashed_key_t *dk = (apfs_j_drec_hashed_key_t *)kbuf;
        dk->hdr.obj_id_and_type = apfs_make_jkey(APFS_ROOT_DIR_PARENT, APFS_TYPE_DIR_REC);
        uint32_t h = apfs_name_hash(dnames[i], slen, case_insensitive);
        dk->name_len_and_hash = (uint32_t)((slen + 1u) & APFS_J_DREC_LEN_MASK) | (h << APFS_J_DREC_HASH_SHIFT);
        memcpy(dk->name, dnames[i], slen + 1u);

        apfs_j_drec_val_t dv = {.file_id = dfids[i], .date_added = now, .flags = 4u};
        uint16_t vl = sizeof(dv);
        memcpy(page + kbase + kcur, kbuf, kl);
        vcur += vl;
        memcpy(page + vbase - vcur, &dv, vl);
        apfs_kvloc_t kv = {.k = {.off = (uint16_t)kcur, .len = kl}, .v = {.off = (uint16_t)vcur, .len = vl}};
        memcpy(page + sizeof(apfs_btree_node_phys_t) + (size_t)i * sizeof(kv), &kv, sizeof(kv));
        kcur += kl;
        if (kl > max_k) {
            max_k = kl;
        }
        if (vl > max_v) {
            max_v = vl;
        }
    }

    const char *inames[2] = {"root", "private-dir"};
    uint64_t inos[2] = {APFS_ROOT_INO, APFS_PRIV_DIR_INO};
    uint16_t imodes[2] = {0040755u, 0040644u};
    for (int i = 0; i < 2; i++) {
        apfs_j_key_t ik = {.obj_id_and_type = apfs_make_jkey(inos[i], APFS_TYPE_INODE)};
        uint16_t kl = sizeof(ik);
        uint8_t vbuf[256];
        uint16_t vl = (uint16_t)build_dir_inode_val(vbuf, inos[i], APFS_ROOT_DIR_PARENT, inames[i], imodes[i], now);
        memcpy(page + kbase + kcur, &ik, kl);
        vcur += vl;
        memcpy(page + vbase - vcur, vbuf, vl);
        apfs_kvloc_t kv = {.k = {.off = (uint16_t)kcur, .len = kl}, .v = {.off = (uint16_t)vcur, .len = vl}};
        memcpy(page + sizeof(apfs_btree_node_phys_t) + (size_t)(i + 2) * sizeof(kv), &kv, sizeof(kv));
        kcur += kl;
        if (kl > max_k) {
            max_k = kl;
        }
        if (vl > max_v) {
            max_v = vl;
        }
    }

    n->btn_free_space.off = (uint16_t)kcur;
    n->btn_free_space.len = (uint16_t)((vbase - vcur) - (kbase + kcur));
    n->btn_key_free_list.off = APFS_BTOFFSET_INVALID;
    n->btn_val_free_list.off = APFS_BTOFFSET_INVALID;

    apfs_btree_info_t info = {
        .bt_fixed =
            {
                .bt_flags = APFS_BTREE_SEQUENTIAL_INSERT | APFS_BTREE_KV_NONALIGNED,
                .bt_node_size = APFS_BLOCK_SIZE,
                .bt_key_size = 0,
                .bt_val_size = 0,
            },
        .bt_longest_key = max_k,
        .bt_longest_val = max_v,
        .bt_key_count = 4u,
        .bt_node_count = 1u,
    };
    memcpy(page + vbase, &info, sizeof(info));
    stamp_cksum(page);
}

int apfs_format(int fd, const apfs_format_options *opts) {
    uint64_t total_blocks = opts->volume_size_bytes / APFS_BLOCK_SIZE;
    if (total_blocks == 0) {
        total_blocks = DEFAULT_VOLUME_BLOCKS;
    }
    if (total_blocks < 1024u || total_blocks > (uint64_t)APFS_MAX_CHUNKS * APFS_BLOCKS_PER_CHUNK) {
        return -EINVAL;
    }
    uint32_t chunk_count = (uint32_t)((total_blocks + APFS_BLOCKS_PER_CHUNK - 1u) / APFS_BLOCKS_PER_CHUNK);
    uint32_t cib_count = (chunk_count + APFS_CHUNKS_PER_CIB - 1u) / APFS_CHUNKS_PER_CIB;

    if (ftruncate(fd, (off_t)(total_blocks * APFS_BLOCK_SIZE)) != 0) {
        return -errno;
    }

    uint32_t xp_desc_blocks = total_blocks >= 65536u ? 32u : 16u;
    uint32_t xp_data_blocks = (uint32_t)(total_blocks / 16u);
    if (xp_data_blocks < 128u) {
        xp_data_blocks = 128u;
    }
    if (xp_data_blocks > 1024u) {
        xp_data_blocks = 1024u;
    }
    uint64_t xp_desc_base = 1u;
    uint64_t xp_data_base = xp_desc_base + xp_desc_blocks;
    uint64_t ip_bm_base = xp_data_base + xp_data_blocks;
    uint32_t ip_bm_blocks = APFS_IP_BM_TX_MULT;
    uint64_t ip_base = ip_bm_base + ip_bm_blocks;
    // Apple fsck_apfs requires sm_ip_block_count == (chunk_count + cib_count) * 3.
    uint32_t ip_block_count = (chunk_count + cib_count) * 3u;
    uint64_t meta_start = ip_base + ip_block_count;
    uint64_t initial_alloc = meta_start + 8u;
    if (initial_alloc >= total_blocks || initial_alloc > APFS_BLOCKS_PER_CHUNK) {
        return -ENOSPC;
    }

    uint64_t vol_omap_paddr = meta_start + 0u;
    uint64_t vol_omap_tree_paddr = meta_start + 1u;
    uint64_t extentref_paddr = meta_start + 2u;
    uint64_t snap_meta_paddr = meta_start + 3u;
    uint64_t fsroot_paddr = meta_start + 4u;
    uint64_t vsb_paddr = meta_start + 5u;
    uint64_t nx_omap_paddr = meta_start + 6u;
    uint64_t nx_omap_tree_paddr = meta_start + 7u;

    const uint64_t xid = 1u;
    const uint64_t spaceman_oid = 1024u;
    const uint64_t reaper_oid = 1025u;
    const uint64_t vol_oid = 1026u;
    const uint64_t sfq_ip_oid = 1027u;
    const uint64_t fsroot_oid = 1028u;
    const uint64_t sfq_main_oid = 1029u;
    uint64_t now = opts->timestamp_ns != 0 ? opts->timestamp_ns : apfs_now_ns();

    uint8_t nx_uuid[16];
    uint8_t vol_uuid[16];
    if (is_zero_uuid(opts->container_uuid)) {
        apfs_random_uuid(nx_uuid);
    } else {
        memcpy(nx_uuid, opts->container_uuid, sizeof(nx_uuid));
    }
    if (is_zero_uuid(opts->volume_uuid)) {
        apfs_random_uuid(vol_uuid);
    } else {
        memcpy(vol_uuid, opts->volume_uuid, sizeof(vol_uuid));
    }

    uint8_t block[APFS_BLOCK_SIZE];
    int err = 0;

    memset(block, 0, sizeof(block));
    uint32_t ip_used = cib_count + 1u;
    for (uint32_t i = 0; i < ip_used; i++) {
        block[i >> 3] |= (uint8_t)(1u << (i & 7u));
    }
    if ((err = pwrite_block(fd, ip_bm_base, block)) != 0) {
        return err;
    }

    uint64_t chunk0_bm_paddr = ip_base + cib_count;
    memset(block, 0, sizeof(block));
    for (uint64_t b = 0; b < initial_alloc; b++) {
        block[b >> 3] |= (uint8_t)(1u << (b & 7u));
    }
    if ((err = pwrite_block(fd, chunk0_bm_paddr, block)) != 0) {
        return err;
    }

    for (uint32_t i = 0; i < cib_count; i++) {
        memset(block, 0, sizeof(block));
        uint64_t cib_paddr = ip_base + i;
        apfs_chunk_info_block_t *cib = (apfs_chunk_info_block_t *)block;
        cib->cib_o.o_oid = cib_paddr;
        cib->cib_o.o_xid = xid;
        cib->cib_o.o_type = APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_SPACEMAN_CIB;
        cib->cib_index = i;
        uint32_t first_c = i * APFS_CHUNKS_PER_CIB;
        uint32_t cnt = chunk_count - first_c;
        if (cnt > APFS_CHUNKS_PER_CIB) {
            cnt = APFS_CHUNKS_PER_CIB;
        }
        cib->cib_chunk_info_count = cnt;
        for (uint32_t j = 0; j < cnt; j++) {
            uint32_t cidx = first_c + j;
            uint64_t caddr = (uint64_t)cidx * APFS_BLOCKS_PER_CHUNK;
            uint32_t cblks = (total_blocks - caddr >= APFS_BLOCKS_PER_CHUNK) ? APFS_BLOCKS_PER_CHUNK
                                                                             : (uint32_t)(total_blocks - caddr);
            apfs_chunk_info_t ci = {
                .ci_xid = xid,
                .ci_addr = caddr,
                .ci_block_count = cblks,
                .ci_free_count = (cidx == 0) ? (cblks - (uint32_t)initial_alloc) : cblks,
                .ci_bitmap_addr = (cidx == 0) ? chunk0_bm_paddr : 0u,
            };
            cib->cib_chunk_info[j] = ci;
        }
        stamp_cksum(block);
        if ((err = pwrite_block(fd, cib_paddr, block)) != 0) {
            return err;
        }
    }

    memset(block, 0, sizeof(block));
    apfs_omap_phys_t *vom = (apfs_omap_phys_t *)block;
    vom->om_o.o_oid = vol_omap_paddr;
    vom->om_o.o_xid = xid;
    vom->om_o.o_type = APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_OMAP;
    vom->om_tree_type = APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_BTREE;
    vom->om_snapshot_tree_type = APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_BTREE;
    vom->om_tree_oid = vol_omap_tree_paddr;
    stamp_cksum(block);
    if ((err = pwrite_block(fd, vol_omap_paddr, block)) != 0) {
        return err;
    }
    init_single_omap_btree(block, vol_omap_tree_paddr, xid, fsroot_oid, fsroot_paddr);
    if ((err = pwrite_block(fd, vol_omap_tree_paddr, block)) != 0) {
        return err;
    }

    init_empty_btree(block, extentref_paddr, xid, APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_BTREE,
                     APFS_OBJECT_TYPE_BLOCKREFTREE, APFS_BTNODE_ROOT | APFS_BTNODE_LEAF,
                     APFS_BTREE_SEQUENTIAL_INSERT | APFS_BTREE_PHYSICAL | APFS_BTREE_KV_NONALIGNED, 0, 0);
    if ((err = pwrite_block(fd, extentref_paddr, block)) != 0) {
        return err;
    }
    init_empty_btree(block, snap_meta_paddr, xid, APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_BTREE,
                     APFS_OBJECT_TYPE_SNAPMETATREE, APFS_BTNODE_ROOT | APFS_BTNODE_LEAF,
                     APFS_BTREE_SEQUENTIAL_INSERT | APFS_BTREE_PHYSICAL | APFS_BTREE_KV_NONALIGNED, 0, 0);
    if ((err = pwrite_block(fd, snap_meta_paddr, block)) != 0) {
        return err;
    }
    init_initial_fsroot(block, fsroot_oid, xid, !opts->case_sensitive, now);
    if ((err = pwrite_block(fd, fsroot_paddr, block)) != 0) {
        return err;
    }

    memset(block, 0, sizeof(block));
    apfs_superblock_t *vsb = (apfs_superblock_t *)block;
    vsb->apfs_o.o_oid = vol_oid;
    vsb->apfs_o.o_xid = xid;
    vsb->apfs_o.o_type = APFS_OBJ_VIRTUAL | APFS_OBJECT_TYPE_FS;
    vsb->apfs_magic = APFS_VOL_MAGIC;
    vsb->apfs_fs_index = 0;
    vsb->apfs_features = APFS_FEATURE_HARDLINK_MAP_RECORDS;
    vsb->apfs_incompatible_features =
        opts->case_sensitive ? APFS_INCOMPAT_NORMALIZATION_INSENSITIVE : APFS_INCOMPAT_CASE_INSENSITIVE;
    vsb->apfs_fs_alloc_count = 5u;
    vsb->apfs_root_tree_type = APFS_OBJ_VIRTUAL | APFS_OBJECT_TYPE_BTREE;
    vsb->apfs_extentref_tree_type = APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_BTREE;
    vsb->apfs_snap_meta_tree_type = APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_BTREE;
    vsb->apfs_omap_oid = vol_omap_paddr;
    vsb->apfs_root_tree_oid = fsroot_oid;
    vsb->apfs_extentref_tree_oid = extentref_paddr;
    vsb->apfs_snap_meta_tree_oid = snap_meta_paddr;
    vsb->apfs_next_obj_id = APFS_MIN_USER_INO;
    vsb->apfs_total_blocks_alloced = 5u;
    memcpy(vsb->apfs_vol_uuid, vol_uuid, 16);
    vsb->apfs_last_mod_time = now;
    vsb->apfs_fs_flags = APFS_FS_UNENCRYPTED;
    memcpy(vsb->apfs_formatted_by.id, "swipterm-apfs", 14);
    vsb->apfs_formatted_by.timestamp = now;
    vsb->apfs_formatted_by.last_xid = xid;
    const char *vname = (opts->volume_name && opts->volume_name[0]) ? opts->volume_name : "Data";
    size_t vlen = strlen(vname);
    if (vlen > 255u) {
        vlen = 255u;
    }
    memcpy(vsb->apfs_volname, vname, vlen);
    vsb->apfs_next_doc_id = 3u;
    stamp_cksum(block);
    if ((err = pwrite_block(fd, vsb_paddr, block)) != 0) {
        return err;
    }

    memset(block, 0, sizeof(block));
    apfs_omap_phys_t *nom = (apfs_omap_phys_t *)block;
    nom->om_o.o_oid = nx_omap_paddr;
    nom->om_o.o_xid = xid;
    nom->om_o.o_type = APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_OMAP;
    nom->om_flags = APFS_OMAP_MANUALLY_MANAGED;
    nom->om_tree_type = APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_BTREE;
    nom->om_snapshot_tree_type = APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_BTREE;
    nom->om_tree_oid = nx_omap_tree_paddr;
    stamp_cksum(block);
    if ((err = pwrite_block(fd, nx_omap_paddr, block)) != 0) {
        return err;
    }
    init_single_omap_btree(block, nx_omap_tree_paddr, xid, vol_oid, vsb_paddr);
    if ((err = pwrite_block(fd, nx_omap_tree_paddr, block)) != 0) {
        return err;
    }

    memset(block, 0, sizeof(block));
    apfs_spaceman_phys_t *sm = (apfs_spaceman_phys_t *)block;
    sm->sm_o.o_oid = spaceman_oid;
    sm->sm_o.o_xid = xid;
    sm->sm_o.o_type = APFS_OBJ_EPHEMERAL | APFS_OBJECT_TYPE_SPACEMAN;
    sm->sm_block_size = APFS_BLOCK_SIZE;
    sm->sm_blocks_per_chunk = APFS_BLOCKS_PER_CHUNK;
    sm->sm_chunks_per_cib = APFS_CHUNKS_PER_CIB;
    sm->sm_cibs_per_cab = APFS_CIBS_PER_CAB;

    uint32_t xid_off = (uint32_t)sizeof(apfs_spaceman_phys_t);
    uint32_t bm_off = xid_off + 8u;
    uint32_t fnext_off = bm_off + 8u;
    uint32_t main_addr_off = fnext_off + ip_bm_blocks * (uint32_t)sizeof(uint16_t);
    uint32_t tier2_addr_off = main_addr_off + cib_count * (uint32_t)sizeof(uint64_t);

    sm->sm_dev[APFS_SD_MAIN].dev_block_count = total_blocks;
    sm->sm_dev[APFS_SD_MAIN].dev_chunk_count = chunk_count;
    sm->sm_dev[APFS_SD_MAIN].dev_cib_count = cib_count;
    sm->sm_dev[APFS_SD_MAIN].dev_cab_count = 0;
    sm->sm_dev[APFS_SD_MAIN].dev_free_count = total_blocks - initial_alloc;
    sm->sm_dev[APFS_SD_MAIN].dev_addr_offset = main_addr_off;
    sm->sm_dev[APFS_SD_TIER2].dev_addr_offset = tier2_addr_off;

    sm->sm_flags = APFS_SM_FLAG_VERSIONED;
    sm->sm_ip_bm_tx_multiplier = APFS_IP_BM_TX_MULT;
    sm->sm_ip_block_count = ip_block_count;
    sm->sm_ip_bm_size_in_blocks = 1u;
    sm->sm_ip_bm_block_count = ip_bm_blocks;
    sm->sm_ip_bm_base = (int64_t)ip_bm_base;
    sm->sm_ip_base = (int64_t)ip_base;
    sm->sm_fq[APFS_SFQ_IP].sfq_tree_oid = sfq_ip_oid;
    sm->sm_fq[APFS_SFQ_IP].sfq_tree_node_limit = apfs_sfq_ip_node_limit(ip_block_count);
    sm->sm_fq[APFS_SFQ_MAIN].sfq_tree_oid = sfq_main_oid;
    sm->sm_fq[APFS_SFQ_MAIN].sfq_tree_node_limit = apfs_sfq_main_node_limit(total_blocks);
    sm->sm_ip_bm_free_head = 1u;
    sm->sm_ip_bm_free_tail = (uint16_t)(ip_bm_blocks - 1u);
    sm->sm_ip_bm_xid_offset = xid_off;
    sm->sm_ip_bitmap_offset = bm_off;
    sm->sm_ip_bm_free_next_offset = fnext_off;
    sm->sm_version = 1u;
    sm->sm_struct_size = (uint32_t)sizeof(apfs_spaceman_phys_t);

    uint16_t zero16 = 0;
    memcpy(block + xid_off, &xid, sizeof(xid));
    memcpy(block + bm_off, &zero16, sizeof(zero16));
    uint16_t fnext[APFS_IP_BM_TX_MULT];
    fnext[0] = APFS_SM_IP_BM_INDEX_INVALID;
    for (uint16_t i = 1u; i < ip_bm_blocks - 1u; i++) {
        fnext[i] = (uint16_t)(i + 1u);
    }
    fnext[ip_bm_blocks - 1u] = APFS_SM_IP_BM_INDEX_INVALID;
    memcpy(block + fnext_off, fnext, ip_bm_blocks * sizeof(uint16_t));
    for (uint32_t i = 0; i < cib_count; i++) {
        uint64_t cp = ip_base + i;
        memcpy(block + main_addr_off + i * sizeof(uint64_t), &cp, sizeof(cp));
    }
    stamp_cksum(block);
    if ((err = pwrite_block(fd, xp_data_base + 0u, block)) != 0) {
        return err;
    }

    memset(block, 0, sizeof(block));
    apfs_nx_reaper_phys_t *rp = (apfs_nx_reaper_phys_t *)block;
    rp->nr_o.o_oid = reaper_oid;
    rp->nr_o.o_xid = xid;
    rp->nr_o.o_type = APFS_OBJ_EPHEMERAL | APFS_OBJECT_TYPE_NX_REAPER;
    rp->nr_next_reap_id = 1u;
    rp->nr_flags = APFS_NR_BHM_FLAG;
    rp->nr_state_buffer_size = APFS_BLOCK_SIZE - (uint32_t)sizeof(apfs_nx_reaper_phys_t);
    stamp_cksum(block);
    if ((err = pwrite_block(fd, xp_data_base + 1u, block)) != 0) {
        return err;
    }

    init_empty_btree(block, sfq_ip_oid, xid, APFS_OBJ_EPHEMERAL | APFS_OBJECT_TYPE_BTREE,
                     APFS_OBJECT_TYPE_SPACEMAN_FREE_QUEUE,
                     APFS_BTNODE_ROOT | APFS_BTNODE_LEAF | APFS_BTNODE_FIXED_KV_SIZE,
                     APFS_BTREE_SEQUENTIAL_INSERT | APFS_BTREE_ALLOW_GHOSTS | APFS_BTREE_EPHEMERAL,
                     sizeof(apfs_sfq_key_t), sizeof(uint64_t));
    if ((err = pwrite_block(fd, xp_data_base + 2u, block)) != 0) {
        return err;
    }
    init_empty_btree(block, sfq_main_oid, xid, APFS_OBJ_EPHEMERAL | APFS_OBJECT_TYPE_BTREE,
                     APFS_OBJECT_TYPE_SPACEMAN_FREE_QUEUE,
                     APFS_BTNODE_ROOT | APFS_BTNODE_LEAF | APFS_BTNODE_FIXED_KV_SIZE,
                     APFS_BTREE_SEQUENTIAL_INSERT | APFS_BTREE_ALLOW_GHOSTS | APFS_BTREE_EPHEMERAL,
                     sizeof(apfs_sfq_key_t), sizeof(uint64_t));
    if ((err = pwrite_block(fd, xp_data_base + 3u, block)) != 0) {
        return err;
    }

    memset(block, 0, sizeof(block));
    apfs_checkpoint_map_phys_t *cpm = (apfs_checkpoint_map_phys_t *)block;
    cpm->cpm_o.o_oid = xp_desc_base;
    cpm->cpm_o.o_xid = xid;
    cpm->cpm_o.o_type = APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_CHECKPOINT_MAP;
    cpm->cpm_flags = APFS_CHECKPOINT_MAP_LAST;
    cpm->cpm_count = 4u;
    cpm->cpm_map[0] = (apfs_checkpoint_mapping_t){
        .cpm_type = APFS_OBJ_EPHEMERAL | APFS_OBJECT_TYPE_SPACEMAN,
        .cpm_size = APFS_BLOCK_SIZE,
        .cpm_oid = spaceman_oid,
        .cpm_paddr = xp_data_base + 0u,
    };
    cpm->cpm_map[1] = (apfs_checkpoint_mapping_t){
        .cpm_type = APFS_OBJ_EPHEMERAL | APFS_OBJECT_TYPE_NX_REAPER,
        .cpm_size = APFS_BLOCK_SIZE,
        .cpm_oid = reaper_oid,
        .cpm_paddr = xp_data_base + 1u,
    };
    cpm->cpm_map[2] = (apfs_checkpoint_mapping_t){
        .cpm_type = APFS_OBJ_EPHEMERAL | APFS_OBJECT_TYPE_BTREE,
        .cpm_subtype = APFS_OBJECT_TYPE_SPACEMAN_FREE_QUEUE,
        .cpm_size = APFS_BLOCK_SIZE,
        .cpm_oid = sfq_ip_oid,
        .cpm_paddr = xp_data_base + 2u,
    };
    cpm->cpm_map[3] = (apfs_checkpoint_mapping_t){
        .cpm_type = APFS_OBJ_EPHEMERAL | APFS_OBJECT_TYPE_BTREE,
        .cpm_subtype = APFS_OBJECT_TYPE_SPACEMAN_FREE_QUEUE,
        .cpm_size = APFS_BLOCK_SIZE,
        .cpm_oid = sfq_main_oid,
        .cpm_paddr = xp_data_base + 3u,
    };
    stamp_cksum(block);
    if ((err = pwrite_block(fd, xp_desc_base + 0u, block)) != 0) {
        return err;
    }

    memset(block, 0, sizeof(block));
    apfs_nx_superblock_t *nx = (apfs_nx_superblock_t *)block;
    nx->nx_o.o_oid = APFS_OID_NX_SUPERBLOCK;
    nx->nx_o.o_xid = xid;
    nx->nx_o.o_type = APFS_OBJ_EPHEMERAL | APFS_OBJECT_TYPE_NX_SUPERBLOCK;
    nx->nx_magic = APFS_NX_MAGIC;
    nx->nx_block_size = APFS_BLOCK_SIZE;
    nx->nx_block_count = total_blocks;
    nx->nx_incompatible_features = APFS_NX_INCOMPAT_VERSION2;
    memcpy(nx->nx_uuid, nx_uuid, 16);
    nx->nx_next_oid = 1030u;
    nx->nx_next_xid = xid + 1u;
    nx->nx_xp_desc_blocks = xp_desc_blocks;
    nx->nx_xp_data_blocks = xp_data_blocks;
    nx->nx_xp_desc_base = (int64_t)xp_desc_base;
    nx->nx_xp_data_base = (int64_t)xp_data_base;
    nx->nx_xp_desc_next = 2u;
    nx->nx_xp_data_next = 4u;
    nx->nx_xp_desc_index = 0;
    nx->nx_xp_desc_len = 2u;
    nx->nx_xp_data_index = 0;
    nx->nx_xp_data_len = 4u;
    nx->nx_spaceman_oid = spaceman_oid;
    nx->nx_omap_oid = nx_omap_paddr;
    nx->nx_reaper_oid = reaper_oid;
    nx->nx_max_file_systems = 1u;
    nx->nx_fs_oid[0] = vol_oid;
    nx->nx_ephemeral_info[0] = 0x0000000300040001ULL;
    stamp_cksum(block);
    if ((err = pwrite_block(fd, xp_desc_base + 1u, block)) != 0) {
        return err;
    }
    if ((err = pwrite_block(fd, 0, block)) != 0) {
        return err;
    }
    memset(block, 0, sizeof(block));
    for (uint32_t i = 2u; i < xp_desc_blocks; i++) {
        if ((err = pwrite_block(fd, xp_desc_base + i, block)) != 0) {
            return err;
        }
    }
    const uint64_t gaps[][2] = {
        {xp_data_base + 4u, ip_bm_base},
        {ip_base + ip_used, meta_start},
    };
    for (size_t g = 0; g < sizeof(gaps) / sizeof(gaps[0]); g++) {
        uint64_t s = (gaps[g][0] + 3u) & ~3ULL;
        uint64_t e = gaps[g][1] & ~3ULL;
        if (e > s) {
            struct fpunchhole ph = {
                .fp_offset = (off_t)(s * APFS_BLOCK_SIZE),
                .fp_length = (off_t)((e - s) * APFS_BLOCK_SIZE),
            };
            (void)fcntl(fd, F_PUNCHHOLE, &ph);
        }
    }
    return sync_fd(fd, true);
}

static bool verify_ephemeral_mapping(int fd, const apfs_nx_superblock_t *cand, const apfs_checkpoint_mapping_t *m,
                                     uint64_t xid) {
    uint64_t data_base = (uint64_t)cand->nx_xp_data_base;
    uint32_t data_blocks = cand->nx_xp_data_blocks;
    if (m->cpm_size == 0 || (m->cpm_size % APFS_BLOCK_SIZE) != 0 || m->cpm_size > 65536u) {
        return false;
    }
    if (m->cpm_paddr < data_base || m->cpm_paddr >= data_base + data_blocks) {
        return false;
    }
    uint32_t nblocks = m->cpm_size / APFS_BLOCK_SIZE;
    if (nblocks > data_blocks) {
        return false;
    }
    if (nblocks == 1u) {
        uint8_t dblk[APFS_BLOCK_SIZE];
        if (pread_block(fd, m->cpm_paddr, dblk) != 0 || !apfs_fletcher64_verify(dblk, APFS_BLOCK_SIZE)) {
            return false;
        }
        const apfs_obj_phys_t *dob = (const apfs_obj_phys_t *)dblk;
        return dob->o_oid == m->cpm_oid && dob->o_xid <= xid;
    }
    uint8_t *mbuf = malloc(m->cpm_size);
    if (!mbuf) {
        return false;
    }
    uint32_t idx = (uint32_t)(m->cpm_paddr - data_base);
    bool ok = true;
    for (uint32_t i = 0; i < nblocks; i++) {
        if (pread_block(fd, data_base + (idx + i) % data_blocks, mbuf + (size_t)i * APFS_BLOCK_SIZE) != 0) {
            ok = false;
            break;
        }
    }
    if (ok) {
        const apfs_obj_phys_t *dob = (const apfs_obj_phys_t *)mbuf;
        ok = apfs_fletcher64_verify(mbuf, m->cpm_size) && dob->o_oid == m->cpm_oid && dob->o_xid <= xid;
    }
    free(mbuf);
    return ok;
}

static bool validate_checkpoint_candidate(int fd, const apfs_nx_superblock_t *cand, uint32_t cand_slot,
                                          const uint8_t *expected_uuid, apfs_mapping_list *mappings) {
    mappings->len = 0;
    if (cand->nx_magic != APFS_NX_MAGIC || cand->nx_block_size != APFS_BLOCK_SIZE || cand->nx_block_count == 0) {
        return false;
    }
    if (expected_uuid && memcmp(cand->nx_uuid, expected_uuid, 16u) != 0) {
        return false;
    }
    if ((cand->nx_incompatible_features & ~APFS_NX_INCOMPAT_VERSION2) != 0) {
        return false;
    }
    uint32_t desc_blocks = cand->nx_xp_desc_blocks;
    uint32_t data_blocks = cand->nx_xp_data_blocks;
    if ((desc_blocks & 0x80000000u) != 0 || (data_blocks & 0x80000000u) != 0) {
        return false;
    }
    if (desc_blocks == 0 || data_blocks == 0 || cand->nx_xp_desc_base <= 0 || cand->nx_xp_data_base <= 0) {
        return false;
    }
    uint64_t desc_base = (uint64_t)cand->nx_xp_desc_base;
    uint64_t data_base = (uint64_t)cand->nx_xp_data_base;
    if (desc_base > cand->nx_block_count || desc_blocks > cand->nx_block_count - desc_base ||
        data_base > cand->nx_block_count || data_blocks > cand->nx_block_count - data_base) {
        return false;
    }
    if (desc_base + desc_blocks > data_base && data_base + data_blocks > desc_base) {
        return false;
    }
    if (cand->nx_xp_desc_len < 2u || cand->nx_xp_desc_len > desc_blocks || cand->nx_xp_desc_index >= desc_blocks ||
        (cand->nx_xp_desc_index + cand->nx_xp_desc_len - 1u) % desc_blocks != cand_slot) {
        return false;
    }
    uint64_t xid = cand->nx_o.o_xid;
    bool saw_last = false;

    uint8_t blk[APFS_BLOCK_SIZE];
    for (uint32_t j = 0; j + 1u < cand->nx_xp_desc_len; j++) {
        uint32_t idx = (cand->nx_xp_desc_index + j) % desc_blocks;
        if (pread_block(fd, desc_base + idx, blk) != 0) {
            return false;
        }
        if (!apfs_fletcher64_verify(blk, APFS_BLOCK_SIZE)) {
            return false;
        }
        const apfs_checkpoint_map_phys_t *cpm = (const apfs_checkpoint_map_phys_t *)blk;
        if ((cpm->cpm_o.o_type & APFS_OBJ_TYPE_MASK) != APFS_OBJECT_TYPE_CHECKPOINT_MAP || cpm->cpm_o.o_xid != xid) {
            return false;
        }
        if (cpm->cpm_count > (APFS_BLOCK_SIZE - sizeof(*cpm)) / sizeof(apfs_checkpoint_mapping_t)) {
            return false;
        }
        for (uint32_t k = 0; k < cpm->cpm_count; k++) {
            const apfs_checkpoint_mapping_t *m = &cpm->cpm_map[k];
            if (!verify_ephemeral_mapping(fd, cand, m, xid)) {
                return false;
            }
            if (apfs_mapping_add(mappings, m) != 0) {
                return false;
            }
        }
        if (cpm->cpm_flags & APFS_CHECKPOINT_MAP_LAST) {
            saw_last = true;
        }
    }
    if (!saw_last || apfs_mapping_find(mappings, cand->nx_spaceman_oid) == 0 ||
        apfs_mapping_find(mappings, cand->nx_reaper_oid) == 0) {
        return false;
    }
    if (cand->nx_omap_oid == 0 || cand->nx_omap_oid >= cand->nx_block_count) {
        return false;
    }
    if (pread_block(fd, cand->nx_omap_oid, blk) != 0 || !apfs_fletcher64_verify(blk, APFS_BLOCK_SIZE)) {
        return false;
    }
    const apfs_omap_phys_t *nom = (const apfs_omap_phys_t *)blk;
    if (nom->om_o.o_oid != cand->nx_omap_oid || (nom->om_o.o_type & APFS_OBJ_TYPE_MASK) != APFS_OBJECT_TYPE_OMAP ||
        nom->om_o.o_xid > xid || nom->om_tree_oid == 0 || nom->om_tree_oid >= cand->nx_block_count) {
        return false;
    }
    uint8_t tr_blk[APFS_BLOCK_SIZE];
    return pread_block(fd, nom->om_tree_oid, tr_blk) == 0 && apfs_fletcher64_verify(tr_blk, APFS_BLOCK_SIZE);
}

static uint64_t block_cksum(const void *block) {
    uint64_t ck = 0;
    memcpy(&ck, block, sizeof(ck));
    return ck;
}

static int load_volume(apfs_volume *vol, const apfs_mapping_list *mappings) {
    if (!vol->read_only && vol->nx.nx_readonly_compatible_features != 0) {
        return -EROFS;
    }
    int err = apfs_sm_load(vol, apfs_mapping_find(mappings, vol->nx.nx_spaceman_oid), mappings);
    if (err != 0) {
        return err;
    }
    uint8_t *page = nullptr;
    uint32_t slot = 0;
    if (!vol->read_only) {
        err = apfs_cache_get(vol, apfs_mapping_find(mappings, vol->nx.nx_reaper_oid), true, &page, &slot);
        if (err != 0) {
            return err;
        }
        memcpy(&vol->reaper, page, sizeof(vol->reaper));
        apfs_cache_release(&vol->cache, slot);
    }

    vol->nx_omap_paddr = vol->nx.nx_omap_oid;
    err = apfs_cache_get(vol, vol->nx_omap_paddr, true, &page, &slot);
    if (err != 0) {
        return err;
    }
    memcpy(&vol->nx_omap, page, sizeof(vol->nx_omap));
    apfs_cache_release(&vol->cache, slot);

    uint32_t max_fs = vol->nx.nx_max_file_systems;
    if (max_fs > APFS_NX_MAX_FILE_SYSTEMS) {
        max_fs = APFS_NX_MAX_FILE_SYSTEMS;
    }
    vol->vol_oid = 0;
    for (uint32_t i = 0; i < max_fs; i++) {
        if (vol->nx.nx_fs_oid[i] != 0) {
            vol->vol_oid = vol->nx.nx_fs_oid[i];
            break;
        }
    }
    if (vol->vol_oid == 0) {
        return -ENOENT;
    }
    err = apfs_omap_lookup(vol, vol->nx_omap.om_tree_oid, vol->vol_oid, vol->committed_xid, &vol->vol_paddr, nullptr);
    if (err != 0) {
        return err;
    }
    err = apfs_cache_get(vol, vol->vol_paddr, true, &page, &slot);
    if (err != 0) {
        return err;
    }
    memcpy(&vol->vsb, page, sizeof(vol->vsb));
    apfs_cache_release(&vol->cache, slot);
    if (vol->vsb.apfs_magic != APFS_VOL_MAGIC) {
        return -EIO;
    }
    if ((vol->vsb.apfs_fs_flags & APFS_FS_UNENCRYPTED) == 0) {
        return -ENOTSUP;
    }
    if ((vol->vsb.apfs_incompatible_features &
         ~(APFS_INCOMPAT_CASE_INSENSITIVE | APFS_INCOMPAT_NORMALIZATION_INSENSITIVE)) != 0) {
        return -ENOTSUP;
    }
    if (!vol->read_only && (vol->vsb.apfs_readonly_compatible_features != 0 || vol->vsb.apfs_num_snapshots != 0)) {
        return -EROFS;
    }
    vol->case_insensitive = (vol->vsb.apfs_incompatible_features & APFS_INCOMPAT_CASE_INSENSITIVE) != 0;

    vol->vol_omap_paddr = vol->vsb.apfs_omap_oid;
    err = apfs_cache_get(vol, vol->vol_omap_paddr, true, &page, &slot);
    if (err != 0) {
        return err;
    }
    memcpy(&vol->vol_omap, page, sizeof(vol->vol_omap));
    apfs_cache_release(&vol->cache, slot);
    if (!vol->read_only && vol->vol_omap.om_snap_count != 0) {
        return -EROFS;
    }

    return vol->read_only ? 0 : apfs_fs_collect_orphans(vol);
}

// Host APFS holds the image's shared I/O lock while a barrier pushes dirty pages. An exclusive write waits for
// the whole batch.
void apfs_note_cached_write(apfs_volume *vol, size_t size) {
    apfs_writeback *wb = &vol->writeback;
    uint64_t before = atomic_fetch_add_explicit(&wb->bytes, size, memory_order_relaxed);
    if (before < WRITEBACK_THRESHOLD && before + size >= WRITEBACK_THRESHOLD) {
        pthread_mutex_lock(&wb->lock);
        pthread_cond_signal(&wb->changed);
        pthread_mutex_unlock(&wb->lock);
    }
}

static void *writeback_loop(void *context) {
    apfs_volume *vol = context;
    apfs_writeback *wb = &vol->writeback;
    pthread_setname_np("darwin-volume-writeback");
    pthread_mutex_lock(&wb->lock);
    while (!wb->closing) {
        if (wb->paused || wb->committing ||
            atomic_load_explicit(&wb->bytes, memory_order_relaxed) < WRITEBACK_THRESHOLD) {
            pthread_cond_wait(&wb->changed, &wb->lock);
            continue;
        }
        atomic_store_explicit(&wb->bytes, 0, memory_order_relaxed);
        wb->running = true;
        pthread_mutex_unlock(&wb->lock);
        int err = fsync(vol->fd) == 0 ? 0 : errno == ENOSPC ? -EIO : -errno;
        if (err != 0) {
            atomic_store_explicit(&wb->error, err, memory_order_relaxed);
            if (vol->hooks.on_failed) {
                vol->hooks.on_failed(vol->hooks_ctx);
            }
        }
        pthread_mutex_lock(&wb->lock);
        wb->running = false;
        pthread_cond_broadcast(&wb->changed);
    }
    pthread_mutex_unlock(&wb->lock);
    return nullptr;
}

void apfs_set_writeback_paused(apfs_volume *vol, bool paused) {
    apfs_writeback *wb = &vol->writeback;
    pthread_mutex_lock(&wb->lock);
    wb->paused = paused;
    if (paused) {
        while (wb->running) {
            pthread_cond_wait(&wb->changed, &wb->lock);
        }
    } else if (atomic_load_explicit(&wb->bytes, memory_order_relaxed) >= WRITEBACK_THRESHOLD) {
        pthread_cond_signal(&wb->changed);
    }
    pthread_mutex_unlock(&wb->lock);
}

void apfs_abandon(apfs_volume *vol) {
    apfs_writeback *wb = &vol->writeback;
    if (wb->thread) {
        pthread_mutex_lock(&wb->lock);
        wb->closing = true;
        pthread_cond_signal(&wb->changed);
        pthread_mutex_unlock(&wb->lock);
        pthread_join(wb->thread, nullptr);
        pthread_cond_destroy(&wb->changed);
        pthread_mutex_destroy(&wb->lock);
    }
    apfs_sm_destroy(vol);
    apfs_cache_destroy(&vol->cache);
    apfs_op_destroy(vol);
    free(vol);
}

static void set_superblock(apfs_volume *vol);

int apfs_open(int fd, const apfs_open_options *opts, apfs_volume **out) {
    *out = nullptr;

    uint8_t b0[APFS_BLOCK_SIZE];
    int err = pread_block(fd, 0, b0);
    if (err != 0) {
        return err;
    }
    apfs_nx_superblock_t boot_nx;
    bool have_boot = false;
    if (apfs_fletcher64_verify(b0, APFS_BLOCK_SIZE)) {
        memcpy(&boot_nx, b0, sizeof(boot_nx));
        if (boot_nx.nx_magic == APFS_NX_MAGIC && boot_nx.nx_block_size == APFS_BLOCK_SIZE) {
            have_boot = true;
        }
    }
    bool boot_stale = !have_boot;
    if (!have_boot) {
        uint8_t probe[APFS_BLOCK_SIZE];
        for (uint64_t p = 1u; p <= 32u; p++) {
            if (pread_block(fd, p, probe) != 0 || !apfs_fletcher64_verify(probe, APFS_BLOCK_SIZE)) {
                continue;
            }
            const apfs_obj_phys_t *o = (const apfs_obj_phys_t *)probe;
            if ((o->o_type & APFS_OBJ_TYPE_MASK) != APFS_OBJECT_TYPE_NX_SUPERBLOCK) {
                continue;
            }
            apfs_nx_superblock_t cand;
            memcpy(&cand, probe, sizeof(cand));
            if (cand.nx_magic == APFS_NX_MAGIC && cand.nx_block_size == APFS_BLOCK_SIZE) {
                boot_nx = cand;
                have_boot = true;
                break;
            }
        }
        if (!have_boot) {
            return -EIO;
        }
    }
    if ((boot_nx.nx_xp_desc_blocks & 0x80000000u) != 0 || (boot_nx.nx_xp_data_blocks & 0x80000000u) != 0) {
        return -ENOTSUP;
    }
    uint32_t desc_blocks = boot_nx.nx_xp_desc_blocks;
    if (desc_blocks == 0 || desc_blocks > 65536u || boot_nx.nx_xp_desc_base <= 0 ||
        (uint64_t)boot_nx.nx_xp_desc_base > boot_nx.nx_block_count ||
        desc_blocks > boot_nx.nx_block_count - (uint64_t)boot_nx.nx_xp_desc_base) {
        return -EIO;
    }

    apfs_nx_superblock_t best_nx;
    uint64_t best_xid = 0;
    uint64_t best_cksum = 0;
    apfs_mapping_list best_mappings = {};
    apfs_mapping_list mappings = {};
    const uint8_t *expected_uuid = boot_stale ? nullptr : boot_nx.nx_uuid;
    uint8_t blk[APFS_BLOCK_SIZE];
    for (uint32_t i = 0; i < desc_blocks; i++) {
        if (pread_block(fd, (uint64_t)boot_nx.nx_xp_desc_base + i, blk) != 0) {
            continue;
        }
        if (!apfs_fletcher64_verify(blk, APFS_BLOCK_SIZE)) {
            continue;
        }
        const apfs_obj_phys_t *o = (const apfs_obj_phys_t *)blk;
        if ((o->o_type & APFS_OBJ_TYPE_MASK) != APFS_OBJECT_TYPE_NX_SUPERBLOCK) {
            continue;
        }
        if (o->o_xid <= best_xid) {
            continue;
        }
        apfs_nx_superblock_t cand;
        memcpy(&cand, blk, sizeof(cand));
        if (validate_checkpoint_candidate(fd, &cand, i, expected_uuid, &mappings)) {
            best_nx = cand;
            best_xid = o->o_xid;
            best_cksum = block_cksum(blk);
            apfs_mapping_list previous = best_mappings;
            best_mappings = mappings;
            mappings = previous;
        }
    }
    free(mappings.items);
    if (best_xid == 0) {
        free(best_mappings.items);
        return -EIO;
    }

    if (!opts->read_only) {
        uint8_t zero_blk[APFS_BLOCK_SIZE];
        memset(zero_blk, 0, sizeof(zero_blk));
        for (uint32_t i = 0; i < desc_blocks; i++) {
            uint64_t p = (uint64_t)boot_nx.nx_xp_desc_base + i;
            if (pread_block(fd, p, blk) != 0) {
                continue;
            }
            bool all_zero = true;
            for (size_t z = 0; z < APFS_BLOCK_SIZE; z += 8u) {
                uint64_t w = 0;
                memcpy(&w, blk + z, 8u);
                if (w != 0) {
                    all_zero = false;
                    break;
                }
            }
            if (all_zero) {
                continue;
            }
            bool valid = apfs_fletcher64_verify(blk, APFS_BLOCK_SIZE);
            uint64_t ox = 0;
            memcpy(&ox, blk + 16, sizeof(ox));
            if (!valid || ox > best_xid) {
                (void)pwrite_block(fd, p, zero_blk);
            }
        }
        // The last checkpoint can be one that a process left behind before it was durable.
        err = sync_fd(fd, false);
        if (err != 0) {
            free(best_mappings.items);
            return err;
        }
    }

    apfs_volume *vol = calloc(1u, sizeof(*vol));
    if (!vol) {
        free(best_mappings.items);
        return -ENOMEM;
    }
    vol->fd = fd;
    vol->read_only = opts->read_only;
    vol->hooks = opts->hooks;
    vol->hooks_ctx = opts->hooks_ctx;
    vol->nx = best_nx;
    vol->nx_cksum = best_cksum;
    set_superblock(vol);
    vol->boot_block_count = boot_nx.nx_block_count;
    vol->boot_stale = boot_stale || boot_nx.nx_block_count != best_nx.nx_block_count;
    vol->committed_xid = best_xid;
    vol->durable_xid = best_xid;
    vol->tx_xid = best_xid + 1u;
    vol->limit_blocks = vol->read_only ? vol->nx.nx_block_count : opts->max_size_bytes / APFS_BLOCK_SIZE;
    if (vol->limit_blocks > (uint64_t)APFS_MAX_CHUNKS * APFS_BLOCKS_PER_CHUNK) {
        vol->limit_blocks = (uint64_t)APFS_MAX_CHUNKS * APFS_BLOCKS_PER_CHUNK;
    }
    if (vol->limit_blocks < vol->nx.nx_block_count) {
        vol->limit_blocks = vol->nx.nx_block_count;
    }
    for (size_t i = 0; i < sizeof(vol->omap_locks) / sizeof(vol->omap_locks[0]); i++) {
        vol->omap_locks[i] = OS_UNFAIR_LOCK_INIT;
    }

    err = apfs_cache_init(&vol->cache, fd, opts->cache_slots, vol->read_only);
    if (err == 0) {
        err = load_volume(vol, &best_mappings);
    }
    free(best_mappings.items);
    if (err == 0 && vol->boot_stale && !vol->read_only) {
        err = sync_fd(fd, false) ?: pwrite_block(fd, 0, vol->superblock);
        if (err == 0) {
            vol->boot_block_count = vol->superblock_block_count;
            vol->boot_stale = false;
        } else if (err == -ENOSPC) {
            apfs_failed(vol, err);
            err = 0;
        }
    }
    if (err == 0 && !vol->read_only) {
        apfs_writeback *wb = &vol->writeback;
        pthread_mutex_init(&wb->lock, nullptr);
        pthread_cond_init(&wb->changed, nullptr);
        err = -pthread_create(&wb->thread, nullptr, writeback_loop, vol);
        if (err != 0) {
            wb->thread = nullptr;
            pthread_cond_destroy(&wb->changed);
            pthread_mutex_destroy(&wb->lock);
        }
    }
    if (err != 0) {
        apfs_abandon(vol);
        return err;
    }
    *out = vol;
    return 0;
}

static int write_meta_page(apfs_volume *vol, uint64_t paddr, const void *content, size_t size) {
    uint8_t *page = nullptr;
    uint32_t slot = 0;
    int err = apfs_cache_alloc_begin(vol, paddr, true, &page, &slot);
    if (err != 0) {
        return err;
    }
    memcpy(page, content, size);
    apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);
    return 0;
}

static int replace_meta_block(apfs_volume *vol, uint64_t *io_paddr) {
    uint64_t paddr = 0;
    int err = apfs_sm_alloc_meta(vol, &paddr);
    if (err == 0) {
        err = apfs_sm_free_main(vol, *io_paddr, 1u);
    }
    if (err == 0) {
        *io_paddr = paddr;
    }
    return err;
}

// Writes the superblock of the volume and what refers to it.
static int store_volume(apfs_volume *vol) {
    int err = apfs_btree_flush_cached_info(vol);
    if (err != 0) {
        return err;
    }
    if (vol->vol_omap_dirty) {
        err = replace_meta_block(vol, &vol->vol_omap_paddr);
        if (err != 0) {
            return err;
        }
        vol->vsb.apfs_total_blocks_alloced++;
        vol->vsb.apfs_total_blocks_freed++;
        vol->vol_omap.om_o.o_oid = vol->vol_omap_paddr;
        vol->vol_omap.om_o.o_xid = vol->tx_xid;
        vol->vsb.apfs_omap_oid = vol->vol_omap_paddr;
        vol->vsb_dirty = true;
        err = write_meta_page(vol, vol->vol_omap_paddr, &vol->vol_omap, sizeof(vol->vol_omap));
        if (err != 0) {
            return err;
        }
        vol->vol_omap_dirty = false;
    }
    if (vol->vsb_dirty || vol->dirty_tx) {
        err = replace_meta_block(vol, &vol->vol_paddr);
        if (err != 0) {
            return err;
        }
        uint64_t now = apfs_now_ns();
        vol->vsb.apfs_o.o_oid = vol->vol_oid;
        vol->vsb.apfs_o.o_xid = vol->tx_xid;
        vol->vsb.apfs_last_mod_time = now;
        memcpy(vol->vsb.apfs_modified_by[0].id, "swipterm-apfs", 14);
        vol->vsb.apfs_modified_by[0].timestamp = now;
        vol->vsb.apfs_modified_by[0].last_xid = vol->tx_xid;
        err = write_meta_page(vol, vol->vol_paddr, &vol->vsb, sizeof(vol->vsb));
        if (err != 0) {
            return err;
        }
        err = apfs_omap_set(vol, &vol->nx_omap.om_tree_oid, vol->vol_oid, vol->vol_paddr, false);
        if (err != 0) {
            return err;
        }
        vol->nx_omap_dirty = true;
        vol->vsb_dirty = false;
    }
    err = apfs_btree_flush_cached_info(vol);
    if (err != 0) {
        return err;
    }
    if (vol->nx_omap_dirty) {
        err = replace_meta_block(vol, &vol->nx_omap_paddr);
        if (err != 0) {
            return err;
        }
        vol->nx_omap.om_o.o_oid = vol->nx_omap_paddr;
        vol->nx_omap.om_o.o_xid = vol->tx_xid;
        err = write_meta_page(vol, vol->nx_omap_paddr, &vol->nx_omap, sizeof(vol->nx_omap));
        if (err != 0) {
            return err;
        }
        vol->nx_omap_dirty = false;
    }
    return 0;
}

static int store_checkpoint(apfs_volume *vol) {
    int err = apfs_sm_prepare_commit(vol);
    if (err != 0) {
        return err;
    }
    apfs_nx_superblock_t nx = vol->nx;
    apfs_mapping_list mappings = {};
    uint32_t data_cur = nx.nx_xp_data_next;
    nx.nx_xp_data_index = data_cur;
    err = apfs_sm_emit_ephemeral(vol, &data_cur, &mappings);
    nx.nx_xp_data_next = data_cur;
    nx.nx_xp_data_len = (uint32_t)mappings.len;

    // Apple nx_checkpoint_load_data requires cpm_map[] entries in exact sequential xp_data ring order.
    enum { MAPS_PER_CPM = (APFS_BLOCK_SIZE - sizeof(apfs_checkpoint_map_phys_t)) / sizeof(apfs_checkpoint_mapping_t) };

    uint32_t desc_cur = nx.nx_xp_desc_next;
    nx.nx_xp_desc_index = desc_cur;
    nx.nx_xp_desc_len = 1u;
    for (size_t pos = 0; err == 0 && pos < mappings.len; pos += MAPS_PER_CPM) {
        size_t count = mappings.len - pos < MAPS_PER_CPM ? mappings.len - pos : MAPS_PER_CPM;
        uint64_t paddr = (uint64_t)nx.nx_xp_desc_base + desc_cur;
        uint8_t *page = nullptr;
        uint32_t slot = 0;
        err = apfs_cache_alloc_begin(vol, paddr, true, &page, &slot);
        if (err != 0) {
            break;
        }
        apfs_checkpoint_map_phys_t *cpm = (apfs_checkpoint_map_phys_t *)page;
        cpm->cpm_o.o_oid = paddr;
        cpm->cpm_o.o_xid = vol->tx_xid;
        cpm->cpm_o.o_type = APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_CHECKPOINT_MAP;
        cpm->cpm_flags = pos + count == mappings.len ? APFS_CHECKPOINT_MAP_LAST : 0u;
        cpm->cpm_count = (uint32_t)count;
        memcpy(cpm->cpm_map, &mappings.items[pos], count * sizeof(*mappings.items));
        apfs_cache_end_write(&vol->cache, slot, true, true, vol->tx_xid);
        desc_cur = (desc_cur + 1u) % nx.nx_xp_desc_blocks;
        nx.nx_xp_desc_len++;
    }
    free(mappings.items);
    if (err != 0) {
        return err;
    }

    nx.nx_xp_desc_next = (desc_cur + 1u) % nx.nx_xp_desc_blocks;
    nx.nx_next_oid = vol->nx.nx_next_oid;
    nx.nx_omap_oid = vol->nx_omap_paddr;
    nx.nx_o.o_xid = vol->tx_xid;
    nx.nx_next_xid = vol->tx_xid + 1u;
    vol->nx = nx;
    return 0;
}

static void set_superblock(apfs_volume *vol) {
    const apfs_nx_superblock_t *nx = &vol->nx;
    memset(vol->superblock, 0, sizeof(vol->superblock));
    memcpy(vol->superblock, nx, sizeof(*nx));
    stamp_cksum(vol->superblock);
    vol->superblock_paddr =
        (uint64_t)nx->nx_xp_desc_base + (nx->nx_xp_desc_index + nx->nx_xp_desc_len - 1u) % nx->nx_xp_desc_blocks;
    vol->superblock_block_count = nx->nx_block_count;
}

static int seal(apfs_volume *vol) {
    int err = apfs_op_begin(vol, true);
    if (err != 0) {
        return err;
    }
    err = apfs_op_close(vol, store_volume(vol)) ?: store_checkpoint(vol);
    if (err != 0) {
        return apfs_failed(vol, err);
    }
    apfs_cache_seal(&vol->cache);
    set_superblock(vol);
    vol->superblock_pending = true;
    vol->committed_xid = vol->tx_xid;
    vol->tx_xid++;
    vol->dirty_tx = false;
    vol->boot_stale = vol->superblock_block_count != vol->boot_block_count;
    apfs_sm_finish_commit(vol);
    return 0;
}

static bool has_open_changes(const apfs_volume *vol) {
    return vol->dirty_tx || vol->vsb_dirty || vol->vol_omap_dirty || vol->nx_omap_dirty || vol->cache.dirty_count > 0;
}

apfs_xid_t apfs_last_change(const apfs_volume *vol) {
    return has_open_changes(vol) ? vol->tx_xid : vol->committed_xid;
}

bool apfs_is_committed(const apfs_volume *vol, apfs_xid_t xid) {
    return vol->durable_xid >= xid;
}

int apfs_commit_begin(apfs_volume *vol, bool exclusive) {
    if (vol->read_only) {
        return -EROFS;
    }
    int failure = apfs_error(vol);
    if (failure != 0 && failure != -ENOSPC) {
        return failure;
    }
    vol->error = 0;
    if (vol->durable_xid < vol->committed_xid || vol->reclaim.blocks) {
        return 0;
    }
    if (has_open_changes(vol) || (exclusive && apfs_sm_has_dirty(vol))) {
        int err = seal(vol);
        if (err != 0) {
            return err;
        }
    }
    apfs_sm_prepare_reclaim(vol);
    return 0;
}

static apfs_commit_result sync_sealed(apfs_volume *vol, bool full_sync) {
    apfs_commit_result result = {.error = atomic_load_explicit(&vol->writeback.error, memory_order_relaxed)};
    if (result.error != 0) {
        return result;
    }
    if (vol->superblock_pending) {
        result.error = sync_fd(vol->fd, false) ?: pwrite_block(vol->fd, vol->superblock_paddr, vol->superblock);
        if (result.error != 0) {
            return result;
        }
        result.superblock_written = true;
    }
    result.error = sync_fd(vol->fd, full_sync && !vol->boot_stale);
    if (result.error == 0 && vol->boot_stale) {
        result.error = pwrite_block(vol->fd, 0, vol->superblock) ?: sync_fd(vol->fd, full_sync);
    }
    return result;
}

apfs_commit_result apfs_commit_write(apfs_volume *vol, bool full_sync) {
    if (vol->superblock_pending) {
        int err = apfs_cache_write_sealed(&vol->cache);
        if (err != 0) {
            return (apfs_commit_result){.error = err};
        }
    }
    // What the thread is writing is neither on disk yet nor part of another sync, which would not fail with it.
    apfs_writeback *wb = &vol->writeback;
    pthread_mutex_lock(&wb->lock);
    wb->committing = true;
    while (wb->running) {
        pthread_cond_wait(&wb->changed, &wb->lock);
    }
    atomic_store_explicit(&wb->bytes, 0, memory_order_relaxed);
    pthread_mutex_unlock(&wb->lock);
    apfs_commit_result result = sync_sealed(vol, full_sync);
    pthread_mutex_lock(&wb->lock);
    wb->committing = false;
    pthread_cond_signal(&wb->changed);
    pthread_mutex_unlock(&wb->lock);
    return result;
}

int apfs_commit_end(apfs_volume *vol, apfs_commit_result result) {
    if (result.superblock_written) {
        vol->nx_cksum = block_cksum(vol->superblock);
        vol->superblock_pending = false;
    }
    if (result.error != 0) {
        return apfs_failed(vol, result.error);
    }
    vol->boot_block_count = vol->superblock_block_count;
    vol->boot_stale = false;
    apfs_sm_set_durable(vol);
    apfs_cache_release_sealed(&vol->cache);
    apfs_sm_finish_reclaim(vol);
    return 0;
}

int apfs_commit(apfs_volume *vol, bool full_sync) {
    apfs_xid_t xid = apfs_last_change(vol);
    int err;
    do {
        err = apfs_commit_begin(vol, true);
        if (err != 0) {
            return err;
        }
        vol->boot_stale |= full_sync;
        apfs_commit_result result = apfs_commit_write(vol, full_sync);
        err = apfs_commit_end(vol, result);
    } while (err == 0 && !apfs_is_committed(vol, xid));
    return err;
}

int apfs_error(const apfs_volume *vol) {
    return atomic_load_explicit(&vol->writeback.error, memory_order_relaxed) ?: vol->error;
}

int apfs_check_unchanged(const apfs_volume *vol) {
    const apfs_xid_t written_xid = vol->committed_xid - (vol->superblock_pending ? 1u : 0u);
    uint8_t block[APFS_BLOCK_SIZE];
    bool found = false;
    for (uint32_t i = 0; i < vol->nx.nx_xp_desc_blocks; i++) {
        int err = pread_block(vol->fd, (uint64_t)vol->nx.nx_xp_desc_base + i, block);
        if (err != 0) {
            return err;
        }
        const apfs_obj_phys_t *obj = (const apfs_obj_phys_t *)block;
        if ((obj->o_type & APFS_OBJ_TYPE_MASK) != APFS_OBJECT_TYPE_NX_SUPERBLOCK || obj->o_xid < written_xid ||
            !apfs_fletcher64_verify(block, APFS_BLOCK_SIZE)) {
            continue;
        }
        if (obj->o_xid > written_xid) {
            return -ESTALE;
        }
        found = found || block_cksum(block) == vol->nx_cksum;
    }
    return found ? 0 : -ESTALE;
}

int apfs_close(apfs_volume *vol) {
    int err = 0;
    if (!vol->read_only) {
        apfs_set_writeback_paused(vol, true);
        err = apfs_commit(vol, true);
        if (err == 0 && apfs_sm_has_dirty(vol)) {
            err = apfs_commit(vol, true);
        }
    }
    apfs_abandon(vol);
    return err;
}

size_t apfs_shrink_cache(apfs_volume *vol, uint32_t target_clean_slots) {
    return apfs_cache_shrink(vol, target_clean_slots);
}

bool apfs_has_changes(const apfs_volume *vol) {
    return has_open_changes(vol) || vol->durable_xid < vol->committed_xid;
}

bool apfs_is_case_sensitive(const apfs_volume *vol) {
    return !vol->case_insensitive;
}

void apfs_get_volume_uuid(const apfs_volume *vol, uint8_t uuid_out[16]) {
    memcpy(uuid_out, vol->vsb.apfs_vol_uuid, 16);
}

int apfs_statfs(apfs_volume *vol, apfs_statfs_info *out) {
    const apfs_spaceman_state *sm = &vol->sm;
    uint64_t unused = sm->free_blocks + sm->sfq_main_blocks + (vol->limit_blocks - sm->total_blocks);
    *out = (apfs_statfs_info){
        .block_size = APFS_BLOCK_SIZE,
        .total_blocks = vol->limit_blocks,
        .free_blocks = vol->read_only ? 0 : (unused > sm->reserve ? unused - sm->reserve : 0),
        .used_blocks = vol->limit_blocks - unused,
        .num_files = vol->vsb.apfs_num_files,
        .num_dirs = vol->vsb.apfs_num_dirs,
        .num_symlinks = vol->vsb.apfs_num_symlinks,
        .num_other = vol->vsb.apfs_num_other_fsobjects,
    };
    apfs_get_volume_uuid(vol, out->uuid);
    return 0;
}
