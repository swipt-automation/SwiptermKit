#include "apfs/apfs_internal.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>

static const char k_symlink_xattr[] = "com.apple.fs.symlink";
static const char k_resource_fork_xattr[] = "com.apple.ResourceFork";
static const char k_security_xattr[] = "com.apple.system.Security";

enum {
    MAX_WRITE_SIZE = 1048576u,
    // What one operation removes from a file, and what it removes without leaving the rest for later.
    MAX_STEP_EXTENTS = 512u,
    MAX_INLINE_EXTENTS = 64u,
    MAX_EMBEDDED_XATTR_SIZE = 1600u,
};

static const uint64_t k_max_file_size = 1ULL << 55;

void apfs_fs_init_bctx(apfs_volume *vol, apfs_btree_ctx *fs_ctx, apfs_btree_ctx *ext_ctx) {
    if (fs_ctx) {
        *fs_ctx = (apfs_btree_ctx){
            .kind = APFS_BTREE_FSROOT,
            .root_oid = vol->vsb.apfs_root_tree_oid,
            .is_virtual = true,
            .case_insensitive = vol->case_insensitive,
        };
    }
    if (ext_ctx) {
        *ext_ctx = (apfs_btree_ctx){
            .kind = APFS_BTREE_EXTENTREF,
            .root_oid = vol->vsb.apfs_extentref_tree_oid,
        };
    }
}

static uint8_t mode_to_dtype(uint16_t mode) {
    switch (mode & S_IFMT) {
    case S_IFREG:
        return DT_REG;
    case S_IFDIR:
        return DT_DIR;
    case S_IFLNK:
        return DT_LNK;
    case S_IFIFO:
        return DT_FIFO;
    case S_IFSOCK:
        return DT_SOCK;
    case S_IFCHR:
        return DT_CHR;
    case S_IFBLK:
        return DT_BLK;
    default:
        return DT_UNKNOWN;
    }
}

static int check_name(const char *name, size_t len) {
    if (len == 0 || (len == 1u && name[0] == '.') || (len == 2u && name[0] == '.' && name[1] == '.') ||
        memchr(name, '/', len) || memchr(name, '\0', len)) {
        return -EINVAL;
    }
    return len > APFS_NAME_MAX ? -ENAMETOOLONG : 0;
}

static bool is_internal_xattr(const char *name) {
    return strcmp(name, k_symlink_xattr) == 0;
}

static uint64_t new_object_id(apfs_volume *vol) {
    vol->vsb_dirty = true;
    return vol->vsb.apfs_next_obj_id++;
}

static int get_record(apfs_volume *vol, const void *key, uint16_t klen, void *val, uint16_t *io_vlen) {
    apfs_btree_ctx ctx;
    apfs_fs_init_bctx(vol, &ctx, nullptr);
    return apfs_btree_lookup(vol, &ctx, key, klen, val, io_vlen);
}

static int put_record(apfs_volume *vol, const void *key, uint16_t klen, const void *val, uint16_t vlen) {
    apfs_btree_ctx ctx;
    apfs_fs_init_bctx(vol, &ctx, nullptr);
    return apfs_btree_put(vol, &ctx, key, klen, val, vlen);
}

static int delete_record(apfs_volume *vol, const void *key, uint16_t klen) {
    apfs_btree_ctx ctx;
    apfs_fs_init_bctx(vol, &ctx, nullptr);
    return apfs_btree_del(vol, &ctx, key, klen, nullptr, nullptr);
}

static int scan_records(apfs_volume *vol, const void *key, uint16_t klen, apfs_btree_iter_fn cb, void *cb_ctx) {
    apfs_btree_ctx ctx;
    apfs_fs_init_bctx(vol, &ctx, nullptr);
    return apfs_btree_scan(vol, &ctx, key, klen, cb, cb_ctx);
}

enum {
    MAX_ENTRY_KEY_SIZE = sizeof(apfs_j_drec_hashed_key_t) + APFS_NAME_MAX + 1,
};

typedef struct {
    uint8_t key[MAX_ENTRY_KEY_SIZE];
    uint16_t key_len;
    apfs_ino_t ino;
    uint64_t date_added;
    uint64_t sibling_id;
    uint8_t dtype;
} dir_entry;

static uint16_t build_entry_key(uint8_t *buf, apfs_ino_t dir_ino, const char *name, size_t len, bool case_insensitive,
                                uint32_t *out_hash) {
    apfs_j_drec_hashed_key_t *key = (apfs_j_drec_hashed_key_t *)buf;
    key->hdr.obj_id_and_type = apfs_make_jkey(dir_ino, APFS_TYPE_DIR_REC);
    *out_hash = apfs_name_hash(name, len, case_insensitive);
    key->name_len_and_hash = (uint32_t)((len + 1u) & APFS_J_DREC_LEN_MASK) | (*out_hash << APFS_J_DREC_HASH_SHIFT);
    memcpy(key->name, name, len);
    key->name[len] = '\0';
    return (uint16_t)(sizeof(*key) + len + 1u);
}

static const char *entry_name(const dir_entry *entry, size_t *out_len) {
    const char *name = (const char *)entry->key + sizeof(apfs_j_drec_hashed_key_t);
    *out_len = strnlen(name, entry->key_len - sizeof(apfs_j_drec_hashed_key_t));
    return name;
}

static uint64_t drec_get_sibling_id(const uint8_t *vbuf, uint16_t vlen) {
    if (vlen <= sizeof(apfs_j_drec_val_t) + sizeof(apfs_xf_blob_t)) {
        return 0;
    }
    apfs_xf_blob_t xf;
    memcpy(&xf, vbuf + sizeof(apfs_j_drec_val_t), sizeof(xf));
    size_t hdr_off = sizeof(apfs_j_drec_val_t) + sizeof(apfs_xf_blob_t);
    size_t data_off = hdr_off + (size_t)xf.xf_num_exts * sizeof(apfs_x_field_t);
    for (uint16_t i = 0; i < xf.xf_num_exts; i++) {
        apfs_x_field_t f;
        memcpy(&f, vbuf + hdr_off + (size_t)i * sizeof(f), sizeof(f));
        if (f.x_type == APFS_DREC_EXT_TYPE_SIBLING_ID && f.x_size == 8u && data_off + 8u <= vlen) {
            uint64_t sid = 0;
            memcpy(&sid, vbuf + data_off, sizeof(sid));
            return sid;
        }
        data_off += (size_t)(f.x_size + 7u) & ~7u;
    }
    return 0;
}

static int find_entry(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, dir_entry *out) {
    apfs_btree_ctx ctx;
    apfs_fs_init_bctx(vol, &ctx, nullptr);
    uint8_t key[MAX_ENTRY_KEY_SIZE];
    uint32_t hash = 0;
    uint16_t klen = build_entry_key(key, dir_ino, name, len, vol->case_insensitive, &hash);
    uint8_t buf[128];
    uint16_t vlen = sizeof(buf);
    int err =
        apfs_btree_lookup_drec(vol, &ctx, key, klen, dir_ino, hash, name, len, out->key, &out->key_len, buf, &vlen);
    if (err != 0) {
        return err;
    }
    apfs_j_drec_val_t val;
    if (vlen < sizeof(val)) {
        return -EIO;
    }
    memcpy(&val, buf, sizeof(val));
    out->ino = val.file_id;
    out->date_added = val.date_added;
    out->dtype = (uint8_t)(val.flags & 0x0Fu);
    out->sibling_id = drec_get_sibling_id(buf, vlen);
    return 0;
}

static int put_entry(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, apfs_ino_t ino,
                     uint64_t date_added, uint8_t dtype, uint64_t sibling_id) {
    uint8_t key[MAX_ENTRY_KEY_SIZE];
    uint32_t hash = 0;
    uint16_t klen = build_entry_key(key, dir_ino, name, len, vol->case_insensitive, &hash);
    uint8_t buf[sizeof(apfs_j_drec_val_t) + sizeof(apfs_xf_blob_t) + sizeof(apfs_x_field_t) + sizeof(sibling_id)];
    apfs_j_drec_val_t val = {.file_id = ino, .date_added = date_added, .flags = dtype};
    uint16_t vlen = sizeof(val);
    memcpy(buf, &val, sizeof(val));
    if (sibling_id != 0) {
        apfs_xf_blob_t fields = {.xf_num_exts = 1u, .xf_used_data = sizeof(sibling_id)};
        apfs_x_field_t field = {
            .x_type = APFS_DREC_EXT_TYPE_SIBLING_ID,
            .x_flags = APFS_XF_DO_NOT_COPY,
            .x_size = sizeof(sibling_id),
        };
        memcpy(buf + vlen, &fields, sizeof(fields));
        memcpy(buf + vlen + sizeof(fields), &field, sizeof(field));
        memcpy(buf + vlen + sizeof(fields) + sizeof(field), &sibling_id, sizeof(sibling_id));
        vlen = sizeof(buf);
    }
    return put_record(vol, key, klen, buf, vlen);
}

typedef struct {
    // Without the private ID, which is that of the stream.
    apfs_j_inode_val_t base;
    bool has_name;
    char name[APFS_NAME_MAX + 1];
    bool has_stream;
    apfs_stream stream;
    bool has_rdev;
    uint32_t rdev;
    bool no_xattr;
    uint8_t extra_types[16];
    uint8_t extra_flags[16];
    uint16_t extra_sizes[16];
    uint16_t extra_offs[16];
    uint8_t extra_data[1024];
    uint16_t extra_count;
    uint16_t extra_used;
} parsed_inode;

static void set_name(parsed_inode *in, const char *name, size_t len) {
    memcpy(in->name, name, len);
    in->name[len] = '\0';
    in->has_name = true;
}

static int parse_inode(const uint8_t *vbuf, uint16_t vlen, parsed_inode *out) {
    memset(out, 0, sizeof(*out));
    if (vlen < sizeof(apfs_j_inode_val_t)) {
        return -EIO;
    }
    memcpy(&out->base, vbuf, sizeof(out->base));
    out->stream.id = out->base.private_id;
    out->stream.is_file = S_ISREG(out->base.mode);
    if (vlen <= sizeof(apfs_j_inode_val_t) + sizeof(apfs_xf_blob_t)) {
        return 0;
    }
    apfs_xf_blob_t xf;
    memcpy(&xf, vbuf + sizeof(apfs_j_inode_val_t), sizeof(xf));
    size_t hdr_off = sizeof(apfs_j_inode_val_t) + sizeof(apfs_xf_blob_t);
    size_t data_off = hdr_off + (size_t)xf.xf_num_exts * sizeof(apfs_x_field_t);
    for (uint16_t i = 0; i < xf.xf_num_exts; i++) {
        if (hdr_off + (size_t)(i + 1u) * sizeof(apfs_x_field_t) > vlen) {
            return -EIO;
        }
        apfs_x_field_t f;
        memcpy(&f, vbuf + hdr_off + (size_t)i * sizeof(f), sizeof(f));
        if (data_off + f.x_size > vlen) {
            return -EIO;
        }
        if (f.x_type == APFS_INO_EXT_TYPE_NAME) {
            size_t n = f.x_size;
            if (n > 0 && vbuf[data_off + n - 1u] == '\0') {
                n--;
            }
            if (n > APFS_NAME_MAX) {
                n = APFS_NAME_MAX;
            }
            set_name(out, (const char *)vbuf + data_off, n);
        } else if (f.x_type == APFS_INO_EXT_TYPE_DSTREAM && f.x_size == sizeof(apfs_j_dstream_t)) {
            memcpy(&out->stream.info, vbuf + data_off, sizeof(out->stream.info));
            out->has_stream = true;
        } else if (f.x_type == APFS_INO_EXT_TYPE_RDEV && f.x_size == 4u) {
            memcpy(&out->rdev, vbuf + data_off, 4u);
            out->has_rdev = true;
        } else if (f.x_type == APFS_INO_EXT_TYPE_SPARSE_BYTES && f.x_size == 8u) {
            memcpy(&out->stream.sparse_bytes, vbuf + data_off, 8u);
        } else if (out->extra_count == 16u || out->extra_used + f.x_size > sizeof(out->extra_data)) {
            return -EIO;
        } else {
            uint16_t idx = out->extra_count++;
            out->extra_types[idx] = f.x_type;
            out->extra_flags[idx] = f.x_flags;
            out->extra_sizes[idx] = f.x_size;
            out->extra_offs[idx] = out->extra_used;
            memcpy(out->extra_data + out->extra_used, vbuf + data_off, f.x_size);
            out->extra_used = (uint16_t)(out->extra_used + f.x_size);
        }
        data_off += (size_t)(f.x_size + 7u) & ~7u;
    }
    return 0;
}

static uint16_t serialize_inode(const parsed_inode *in, uint8_t *buf) {
    apfs_x_field_t fields[24];
    const void *ptrs[24];
    uint16_t n = 0;

    if (in->has_name) {
        size_t nlen = strlen(in->name) + 1u;
        fields[n] = (apfs_x_field_t){
            .x_type = APFS_INO_EXT_TYPE_NAME,
            .x_flags = APFS_XF_DO_NOT_COPY,
            .x_size = (uint16_t)nlen,
        };
        ptrs[n++] = in->name;
    }
    if (in->has_stream) {
        fields[n] = (apfs_x_field_t){
            .x_type = APFS_INO_EXT_TYPE_DSTREAM,
            .x_flags = APFS_XF_USER_FIELD,
            .x_size = (uint16_t)sizeof(apfs_j_dstream_t),
        };
        ptrs[n++] = &in->stream.info;
    }
    if (in->has_stream && in->stream.sparse_bytes > 0) {
        fields[n] = (apfs_x_field_t){
            .x_type = APFS_INO_EXT_TYPE_SPARSE_BYTES,
            .x_flags = APFS_XF_USER_FIELD | APFS_XF_SYSTEM_FIELD,
            .x_size = 8u,
        };
        ptrs[n++] = &in->stream.sparse_bytes;
    }
    if (in->has_rdev) {
        fields[n] = (apfs_x_field_t){.x_type = APFS_INO_EXT_TYPE_RDEV, .x_flags = APFS_XF_SYSTEM_FIELD, .x_size = 4u};
        ptrs[n++] = &in->rdev;
    }
    for (uint16_t i = 0; i < in->extra_count; i++) {
        fields[n] = (apfs_x_field_t){
            .x_type = in->extra_types[i],
            .x_flags = in->extra_flags[i],
            .x_size = in->extra_sizes[i],
        };
        ptrs[n++] = in->extra_data + in->extra_offs[i];
    }

    apfs_j_inode_val_t base = in->base;
    base.private_id = in->stream.id;
    if (in->has_stream && in->stream.sparse_bytes > 0) {
        base.internal_flags |= APFS_INODE_IS_SPARSE;
    } else {
        base.internal_flags &= ~APFS_INODE_IS_SPARSE;
    }
    memcpy(buf, &base, sizeof(base));
    if (n == 0) {
        return sizeof(in->base);
    }
    uint16_t used_data = 0;
    for (uint16_t i = 0; i < n; i++) {
        used_data = (uint16_t)(used_data + ((fields[i].x_size + 7u) & ~7u));
    }
    apfs_xf_blob_t xf = {.xf_num_exts = n, .xf_used_data = used_data};
    size_t pos = sizeof(in->base);
    memcpy(buf + pos, &xf, sizeof(xf));
    pos += sizeof(xf);
    for (uint16_t i = 0; i < n; i++) {
        memcpy(buf + pos, &fields[i], sizeof(fields[i]));
        pos += sizeof(fields[i]);
    }
    for (uint16_t i = 0; i < n; i++) {
        size_t aligned = (size_t)(fields[i].x_size + 7u) & ~7u;
        memset(buf + pos, 0, aligned);
        memcpy(buf + pos, ptrs[i], fields[i].x_size);
        pos += aligned;
    }
    return (uint16_t)pos;
}

static int load_inode(apfs_volume *vol, apfs_ino_t ino, parsed_inode *out) {
    apfs_btree_ctx ctx;
    apfs_fs_init_bctx(vol, &ctx, nullptr);
    apfs_j_key_t key = {.obj_id_and_type = apfs_make_jkey(ino, APFS_TYPE_INODE)};
    uint8_t buf[1024];
    uint16_t vlen = sizeof(buf);
    uint64_t next = 0;
    int err = apfs_btree_lookup_with_next(vol, &ctx, &key, sizeof(key), buf, &vlen, &next);
    if (err != 0) {
        return err;
    }
    err = parse_inode(buf, vlen, out);
    out->no_xattr = next != 0 && next != apfs_make_jkey(ino, APFS_TYPE_XATTR);
    return err;
}

static int store_inode(apfs_volume *vol, apfs_ino_t ino, const parsed_inode *in) {
    apfs_j_key_t key = {.obj_id_and_type = apfs_make_jkey(ino, APFS_TYPE_INODE)};
    uint8_t buf[2048];
    vol->dirty_tx = true;
    return put_record(vol, &key, sizeof(key), buf, serialize_inode(in, buf));
}

static int load_dir(apfs_volume *vol, apfs_ino_t ino, parsed_inode *out) {
    int err = load_inode(vol, ino, out);
    return err == 0 && !S_ISDIR(out->base.mode) ? -ENOTDIR : err;
}

static int load_target_dir(apfs_volume *vol, apfs_ino_t ino, parsed_inode *out) {
    int err = load_dir(vol, ino, out);
    return err == 0 && out->base.parent_id == APFS_PRIV_DIR_INO ? -ENOENT : err;
}

static int store_dir(apfs_volume *vol, apfs_ino_t ino, parsed_inode *dir, int32_t added, uint64_t now) {
    dir->base.nchildren += added;
    dir->base.mod_time = now;
    dir->base.change_time = now;
    return store_inode(vol, ino, dir);
}

static void bump_vol_obj_count(apfs_volume *vol, uint16_t mode, int64_t delta) {
    uint64_t cur = 0;
    switch (mode & S_IFMT) {
    case S_IFREG:
        cur = vol->vsb.apfs_num_files;
        break;
    case S_IFDIR:
        cur = vol->vsb.apfs_num_dirs;
        break;
    case S_IFLNK:
        cur = vol->vsb.apfs_num_symlinks;
        break;
    default:
        cur = vol->vsb.apfs_num_other_fsobjects;
        break;
    }
    if (delta > 0) {
        cur += (uint64_t)delta;
    } else if (cur >= (uint64_t)(-delta)) {
        cur -= (uint64_t)(-delta);
    }
    switch (mode & S_IFMT) {
    case S_IFREG:
        vol->vsb.apfs_num_files = cur;
        break;
    case S_IFDIR:
        vol->vsb.apfs_num_dirs = cur;
        break;
    case S_IFLNK:
        vol->vsb.apfs_num_symlinks = cur;
        break;
    default:
        vol->vsb.apfs_num_other_fsobjects = cur;
        break;
    }
    vol->vsb_dirty = true;
}

// An inode in the private directory keeps what is left to delete, so that it is found after a crash.
static int put_orphan(apfs_volume *vol, apfs_ino_t ino, parsed_inode *in, uint64_t now) {
    char name[32];
    int len = snprintf(name, sizeof(name), "%016llx", (unsigned long long)ino);
    int err = put_entry(vol, APFS_PRIV_DIR_INO, name, (size_t)len, ino, now, mode_to_dtype(in->base.mode), 0);
    if (err != 0) {
        return err;
    }
    parsed_inode dir;
    err = load_dir(vol, APFS_PRIV_DIR_INO, &dir);
    if (err == 0) {
        err = store_dir(vol, APFS_PRIV_DIR_INO, &dir, 1, now);
    }
    if (err != 0) {
        return err;
    }
    in->base.parent_id = APFS_PRIV_DIR_INO;
    if (!S_ISDIR(in->base.mode)) {
        in->base.nlink = 1;
    }
    in->base.change_time = now;
    set_name(in, name, (size_t)len);
    return store_inode(vol, ino, in);
}

static int delete_orphan_entry(apfs_volume *vol, apfs_ino_t ino) {
    char name[32];
    int len = snprintf(name, sizeof(name), "%016llx", (unsigned long long)ino);
    dir_entry entry;
    int err = find_entry(vol, APFS_PRIV_DIR_INO, name, (size_t)len, &entry);
    if (err == 0) {
        err = delete_record(vol, entry.key, entry.key_len);
    }
    parsed_inode dir;
    if (err == 0) {
        err = load_dir(vol, APFS_PRIV_DIR_INO, &dir);
    }
    return err != 0 ? err : store_dir(vol, APFS_PRIV_DIR_INO, &dir, -1, apfs_now_ns());
}

// Frees the blocks of a stream, or leaves that to an orphan if there are many extents. `out_deleted` is whether its ID
// is unused after that.
static int delete_stream(apfs_volume *vol, const apfs_stream *stream, bool *out_deleted) {
    apfs_stream rest = *stream;
    int err = apfs_stream_trim(vol, &rest, 0, MAX_INLINE_EXTENTS, out_deleted);
    if (err != 0 || *out_deleted) {
        return err;
    }
    uint64_t now = apfs_now_ns();
    parsed_inode in = {
        .base =
            {
                .create_time = now,
                .mod_time = now,
                .access_time = now,
                .internal_flags = APFS_INODE_NO_RSRC_FORK,
                .mode = S_IFREG | 0600,
            },
        .has_stream = true,
        .stream = rest,
    };
    apfs_ino_t ino = new_object_id(vol);
    err = put_orphan(vol, ino, &in, now);
    if (err == 0) {
        err = apfs_stream_set_refs(vol, rest.id, 1u);
    }
    return err != 0 ? err : apfs_reap_add(vol, ino);
}

static int release_file_stream(apfs_volume *vol, const apfs_stream *stream, bool *out_deleted) {
    *out_deleted = false;
    uint32_t refs = 0;
    int err = apfs_stream_get_refs(vol, stream->id, &refs);
    if (err != 0) {
        return err;
    }
    if (refs > 1u) {
        return apfs_stream_drop_ref(vol, stream->id, refs);
    }
    err = delete_stream(vol, stream, out_deleted);
    return err == 0 && *out_deleted ? apfs_stream_set_refs(vol, stream->id, 0) : err;
}

typedef struct {
    bool is_stream;
    bool is_system;
    apfs_stream stream;
    uint16_t len;
    uint8_t data[APFS_XATTR_MAX_EMBEDDED_SIZE];
} xattr_value;

static int build_xattr_key(uint8_t buf[static sizeof(apfs_j_xattr_key_t) + APFS_XATTR_NAME_MAX + 1], apfs_ino_t ino,
                           const char *name, uint16_t *out_len) {
    size_t len = strlen(name);
    if (len == 0) {
        return -EINVAL;
    }
    if (len > APFS_XATTR_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    apfs_j_xattr_key_t *key = (apfs_j_xattr_key_t *)buf;
    key->hdr.obj_id_and_type = apfs_make_jkey(ino, APFS_TYPE_XATTR);
    key->name_len = (uint16_t)(len + 1u);
    memcpy(key->name, name, len + 1u);
    *out_len = (uint16_t)(sizeof(*key) + len + 1u);
    return 0;
}

static int load_xattr(apfs_volume *vol, apfs_ino_t ino, const char *name, xattr_value *out) {
    uint8_t key[sizeof(apfs_j_xattr_key_t) + APFS_XATTR_NAME_MAX + 1];
    uint16_t klen = 0;
    int err = build_xattr_key(key, ino, name, &klen);
    if (err != 0) {
        return err;
    }
    uint8_t buf[APFS_BLOCK_SIZE];
    uint16_t vlen = sizeof(buf);
    err = get_record(vol, key, klen, buf, &vlen);
    if (err != 0) {
        return err == -ENOENT ? -ENOATTR : err;
    }
    apfs_j_xattr_val_t head;
    if (vlen < sizeof(head)) {
        return -EIO;
    }
    memcpy(&head, buf, sizeof(head));
    out->is_stream = (head.flags & APFS_XATTR_DATA_STREAM) != 0;
    out->is_system = (head.flags & APFS_XATTR_FILE_SYSTEM_OWNED) != 0;
    if (out->is_stream) {
        apfs_j_xattr_dstream_t ref;
        // APFS ignores xdata_len when APFS_XATTR_DATA_STREAM is set.
        if (vlen - sizeof(head) < sizeof(ref)) {
            return -EIO;
        }
        memcpy(&ref, buf + sizeof(head), sizeof(ref));
        out->stream = (apfs_stream){.id = ref.xattr_obj_id, .info = ref.dstream};
        out->len = 0;
    } else {
        if (head.xdata_len > vlen - sizeof(head) || head.xdata_len > sizeof(out->data)) {
            return -EIO;
        }
        out->len = head.xdata_len;
        memcpy(out->data, buf + sizeof(head), head.xdata_len);
    }
    return 0;
}

static int store_xattr(apfs_volume *vol, apfs_ino_t ino, const char *name, const xattr_value *val) {
    uint8_t key[sizeof(apfs_j_xattr_key_t) + APFS_XATTR_NAME_MAX + 1];
    uint16_t klen = 0;
    int err = build_xattr_key(key, ino, name, &klen);
    if (err != 0) {
        return err;
    }
    apfs_j_xattr_dstream_t ref = {.xattr_obj_id = val->stream.id, .dstream = val->stream.info};
    apfs_j_xattr_val_t head = {
        .flags = (uint16_t)((val->is_stream ? APFS_XATTR_DATA_STREAM : APFS_XATTR_DATA_EMBEDDED) |
                            (val->is_system ? APFS_XATTR_FILE_SYSTEM_OWNED : 0u)),
        .xdata_len = val->is_stream ? (uint16_t)sizeof(ref) : val->len,
    };
    uint8_t buf[sizeof(head) + APFS_XATTR_MAX_EMBEDDED_SIZE];
    memcpy(buf, &head, sizeof(head));
    memcpy(buf + sizeof(head), val->is_stream ? (const void *)&ref : val->data, head.xdata_len);
    return put_record(vol, key, klen, buf, (uint16_t)(sizeof(head) + head.xdata_len));
}

static int delete_xattr(apfs_volume *vol, apfs_ino_t ino, const char *name) {
    xattr_value val;
    int err = load_xattr(vol, ino, name, &val);
    if (err != 0) {
        return err;
    }
    uint8_t key[sizeof(apfs_j_xattr_key_t) + APFS_XATTR_NAME_MAX + 1];
    uint16_t klen = 0;
    err = build_xattr_key(key, ino, name, &klen);
    if (err == 0) {
        err = delete_record(vol, key, klen);
    }
    bool deleted = false;
    return err == 0 && val.is_stream ? delete_stream(vol, &val.stream, &deleted) : err;
}

static int write_xattr_stream(apfs_volume *vol, apfs_stream *stream, const void *value, size_t size,
                              uint64_t position) {
    static const uint8_t zeros[65536];
    bool moved = false;
    while (stream->info.size < position) {
        uint64_t gap = position - stream->info.size;
        int err = apfs_stream_write(vol, stream, zeros, gap < sizeof(zeros) ? (size_t)gap : sizeof(zeros),
                                    stream->info.size, &moved);
        if (err != 0) {
            return err;
        }
    }
    return apfs_stream_write(vol, stream, value, size, position, &moved);
}

static int write_xattr(apfs_volume *vol, apfs_ino_t ino, const char *name, const void *value, size_t size,
                       uint64_t position, uint32_t flags) {
    xattr_value val;
    int err = load_xattr(vol, ino, name, &val);
    if (err != 0 && err != -ENOATTR) {
        return err;
    }
    const bool exists = err == 0;
    if (exists && (flags & APFS_XATTR_CREATE)) {
        return -EEXIST;
    }
    if (!exists && (flags & APFS_XATTR_REPLACE)) {
        return -ENOATTR;
    }
    const bool keep = exists && (flags & APFS_XATTR_PARTIAL);
    if (keep && size == 0) {
        return 0;
    }
    if (size == 0) {
        position = 0;
    }
    const bool had_stream = exists && val.is_stream;
    const apfs_stream old = val.stream;
    if (!keep) {
        val.is_stream = false;
        val.is_system = false;
        val.len = 0;
    }
    // fsck_apfs rejects resource forks that are embedded.
    if (!val.is_stream && position + size <= MAX_EMBEDDED_XATTR_SIZE && val.len <= MAX_EMBEDDED_XATTR_SIZE &&
        strcmp(name, k_resource_fork_xattr) != 0) {
        if (position > val.len) {
            memset(val.data + val.len, 0, position - val.len);
        }
        if (size > 0) {
            memcpy(val.data + position, value, size);
        }
        if (position + size > val.len) {
            val.len = (uint16_t)(position + size);
        }
    } else {
        if (!val.is_stream) {
            val.is_stream = true;
            val.stream = (apfs_stream){.id = new_object_id(vol)};
            err = val.len > 0 ? write_xattr_stream(vol, &val.stream, val.data, val.len, 0) : 0;
        }
        if (err == 0) {
            err = write_xattr_stream(vol, &val.stream, value, size, position);
        }
        if (err != 0) {
            return err;
        }
    }
    err = store_xattr(vol, ino, name, &val);
    bool deleted = false;
    return err == 0 && had_stream && !keep ? delete_stream(vol, &old, &deleted) : err;
}

typedef struct {
    uint64_t ino;
    char (*names)[APFS_XATTR_NAME_MAX + 1];
    size_t count;
    size_t cap;
} xattr_names_ctx;

static int collect_xattr_names_cb(const void *key, uint16_t klen, const void *val, uint16_t vlen, void *vctx) {
    (void)klen;
    (void)val;
    (void)vlen;
    xattr_names_ctx *ctx = (xattr_names_ctx *)vctx;
    uint64_t hdr = 0;
    memcpy(&hdr, key, sizeof(hdr));
    if (apfs_jkey_oid(hdr) != ctx->ino || apfs_jkey_type(hdr) != APFS_TYPE_XATTR) {
        return 1;
    }
    uint16_t nlen = 0;
    memcpy(&nlen, (const uint8_t *)key + 8, sizeof(nlen));
    if (nlen > 0 && ((const uint8_t *)key)[10 + nlen - 1u] == '\0') {
        nlen--;
    }
    if (nlen > APFS_XATTR_NAME_MAX) {
        nlen = APFS_XATTR_NAME_MAX;
    }
    if (ctx->count == ctx->cap) {
        size_t ncap = ctx->cap ? ctx->cap * 2u : 8u;
        char (*nn)[APFS_XATTR_NAME_MAX + 1] = realloc(ctx->names, ncap * sizeof(*nn));
        if (!nn) {
            return -ENOMEM;
        }
        ctx->names = nn;
        ctx->cap = ncap;
    }
    memcpy(ctx->names[ctx->count], (const uint8_t *)key + 10, nlen);
    ctx->names[ctx->count][nlen] = '\0';
    ctx->count++;
    return 0;
}

static int get_xattr_names(apfs_volume *vol, apfs_ino_t ino, xattr_names_ctx *out) {
    *out = (xattr_names_ctx){.ino = ino};
    apfs_j_key_t key = {.obj_id_and_type = apfs_make_jkey(ino, APFS_TYPE_XATTR)};
    return scan_records(vol, &key, sizeof(key), collect_xattr_names_cb, out);
}

static int fill_stat(apfs_volume *vol, apfs_ino_t ino, const parsed_inode *in, apfs_stat *out) {
    *out = (apfs_stat){
        .ino = ino,
        .parent_ino = in->base.parent_id,
        .private_id = in->stream.id,
        .create_ns = in->base.create_time,
        .mod_ns = in->base.mod_time,
        .change_ns = in->base.change_time,
        .access_ns = in->base.access_time,
        .uid = in->base.owner,
        .gid = in->base.group,
        .bsd_flags = in->base.bsd_flags,
        .mode = in->base.mode,
        .rdev = in->has_rdev ? in->rdev : 0,
        .flags = in->base.parent_id == APFS_PRIV_DIR_INO ? APFS_STAT_ORPHAN : 0,
    };
    if (S_ISDIR(in->base.mode)) {
        out->nchildren = (uint32_t)in->base.nchildren;
        out->nlink = out->nchildren + 2u;
        out->size = (uint64_t)out->nlink * 32u;
    } else if ((out->flags & APFS_STAT_ORPHAN) == 0) {
        out->nlink = (uint32_t)in->base.nlink;
    }
    if (in->has_stream) {
        out->size = in->stream.info.size;
        out->alloced_size = in->stream.info.alloced_size - in->stream.sparse_bytes;
    }
    if (!S_ISLNK(in->base.mode)) {
        if (in->no_xattr) {
            out->flags |= APFS_STAT_NO_XATTR;
        }
        return 0;
    }
    xattr_value val;
    int err = load_xattr(vol, ino, k_symlink_xattr, &val);
    if (err != 0) {
        return err == -ENOATTR ? 0 : err;
    }
    if (val.is_stream) {
        out->size = val.stream.info.size > 0 ? val.stream.info.size - 1u : 0;
    } else {
        out->size = strnlen((const char *)val.data, val.len);
    }
    return 0;
}

static int destroy_inode(apfs_volume *vol, apfs_ino_t ino, const parsed_inode *in) {
    xattr_names_ctx xattrs;
    int err = get_xattr_names(vol, ino, &xattrs);
    for (size_t i = 0; err == 0 && i < xattrs.count; i++) {
        err = delete_xattr(vol, ino, xattrs.names[i]);
    }
    free(xattrs.names);
    if (err == 0 && in->has_stream) {
        bool deleted = false;
        err = release_file_stream(vol, &in->stream, &deleted);
    }
    if (err != 0) {
        return err;
    }
    apfs_j_key_t key = {.obj_id_and_type = apfs_make_jkey(ino, APFS_TYPE_INODE)};
    err = delete_record(vol, &key, sizeof(key));
    if (err != 0) {
        return err;
    }
    if (in->base.parent_id == APFS_PRIV_DIR_INO) {
        err = delete_orphan_entry(vol, ino);
    } else {
        bump_vol_obj_count(vol, in->base.mode, -1);
    }
    return err;
}

static int load_orphan(apfs_volume *vol, apfs_ino_t ino, parsed_inode *out) {
    int err = load_inode(vol, ino, out);
    return err == 0 && out->base.parent_id != APFS_PRIV_DIR_INO ? -ENOENT : err;
}

static int reap_orphan(apfs_volume *vol, apfs_ino_t ino) {
    parsed_inode in;
    int err = load_orphan(vol, ino, &in);
    return err != 0 ? err : destroy_inode(vol, ino, &in);
}

int apfs_reap_orphan(apfs_volume *vol, apfs_ino_t ino) {
    int err = 0;
    do {
        err = apfs_op_begin(vol, true);
        if (err == 0) {
            err = reap_orphan(vol, ino);
        }
    } while (apfs_op_end(vol, &err));
    return err == -ENOENT ? 0 : err;
}

static int reap_part(apfs_volume *vol, apfs_ino_t ino, bool *out_done) {
    parsed_inode in;
    int err = load_orphan(vol, ino, &in);
    if (err != 0) {
        return err;
    }
    *out_done = true;
    if (in.has_stream) {
        uint32_t refs = 0;
        err = apfs_stream_get_refs(vol, in.stream.id, &refs);
        if (err == 0 && refs == 1u) {
            err = apfs_stream_trim(vol, &in.stream, 0, MAX_STEP_EXTENTS, out_done);
        }
        if (err != 0) {
            return err;
        }
    }
    return *out_done ? destroy_inode(vol, ino, &in) : store_inode(vol, ino, &in);
}

int apfs_reap_step(apfs_volume *vol) {
    if (vol->read_only) {
        return -EROFS;
    }
    if (vol->reap_count == 0) {
        return 0;
    }
    const apfs_ino_t ino = vol->reap[vol->reap_count - 1u];
    bool done = false;
    int err = 0;
    do {
        err = apfs_op_begin(vol, true);
        if (err == 0) {
            err = reap_part(vol, ino, &done);
        }
    } while (apfs_op_end(vol, &err));
    if (err != 0 && err != -ENOENT) {
        return err;
    }
    // Making space can have finished it already.
    for (size_t i = vol->reap_count; (done || err != 0) && i > 0; i--) {
        if (vol->reap[i - 1u] == ino) {
            vol->reap[i - 1u] = vol->reap[--vol->reap_count];
            break;
        }
    }
    return 0;
}

static int collect_orphans_cb(const void *key, uint16_t klen, const void *val, uint16_t vlen, void *ctx) {
    (void)klen;
    apfs_volume *vol = ctx;
    uint64_t hdr = 0;
    memcpy(&hdr, key, sizeof(hdr));
    apfs_j_drec_val_t entry;
    if (hdr != apfs_make_jkey(APFS_PRIV_DIR_INO, APFS_TYPE_DIR_REC) || vlen < sizeof(entry)) {
        return 1;
    }
    memcpy(&entry, val, sizeof(entry));
    return apfs_reap_add(vol, entry.file_id);
}

int apfs_fs_collect_orphans(apfs_volume *vol) {
    apfs_j_key_t key = {.obj_id_and_type = apfs_make_jkey(APFS_PRIV_DIR_INO, APFS_TYPE_DIR_REC)};
    return scan_records(vol, &key, sizeof(key), collect_orphans_cb, vol);
}

// The names of an inode with several of them.
typedef struct {
    apfs_ino_t ino;
    bool found;
    apfs_ino_t parent_ino;
    char name[APFS_NAME_MAX + 1];
    size_t name_len;
} sibling_ctx;

static int first_sibling_cb(const void *raw_key, uint16_t klen, const void *raw_val, uint16_t vlen, void *raw_ctx) {
    sibling_ctx *ctx = raw_ctx;
    apfs_j_sibling_key_t key;
    apfs_j_sibling_val_t val;
    if (klen < sizeof(key) || vlen < sizeof(val)) {
        return 1;
    }
    memcpy(&key, raw_key, sizeof(key));
    memcpy(&val, raw_val, sizeof(val));
    if (key.hdr.obj_id_and_type != apfs_make_jkey(ctx->ino, APFS_TYPE_SIBLING_LINK)) {
        return 1;
    }
    const char *name = (const char *)raw_val + sizeof(val);
    ctx->name_len = strnlen(name, vlen - sizeof(val));
    if (ctx->name_len > APFS_NAME_MAX) {
        return -EIO;
    }
    ctx->found = true;
    ctx->parent_ino = val.parent_id;
    memcpy(ctx->name, name, ctx->name_len);
    return 1;
}

static int put_sibling(apfs_volume *vol, apfs_ino_t ino, uint64_t sibling_id, apfs_ino_t dir_ino, const char *name,
                       size_t len) {
    apfs_j_sibling_key_t key = {
        .hdr = {.obj_id_and_type = apfs_make_jkey(ino, APFS_TYPE_SIBLING_LINK)},
        .sibling_id = sibling_id,
    };
    uint8_t buf[sizeof(apfs_j_sibling_val_t) + APFS_NAME_MAX + 1];
    apfs_j_sibling_val_t *val = (apfs_j_sibling_val_t *)buf;
    val->parent_id = dir_ino;
    val->name_len = (uint16_t)(len + 1u);
    memcpy(val->name, name, len);
    val->name[len] = '\0';
    int err = put_record(vol, &key, sizeof(key), buf, (uint16_t)(sizeof(*val) + len + 1u));
    if (err != 0) {
        return err;
    }
    apfs_j_key_t map_key = {.obj_id_and_type = apfs_make_jkey(sibling_id, APFS_TYPE_SIBLING_MAP)};
    apfs_j_sibling_map_val_t map_val = {.file_id = ino};
    return put_record(vol, &map_key, sizeof(map_key), &map_val, sizeof(map_val));
}

static int delete_sibling(apfs_volume *vol, apfs_ino_t ino, uint64_t sibling_id) {
    apfs_j_sibling_key_t key = {
        .hdr = {.obj_id_and_type = apfs_make_jkey(ino, APFS_TYPE_SIBLING_LINK)},
        .sibling_id = sibling_id,
    };
    int err = delete_record(vol, &key, sizeof(key));
    if (err != 0) {
        return err;
    }
    apfs_j_key_t map_key = {.obj_id_and_type = apfs_make_jkey(sibling_id, APFS_TYPE_SIBLING_MAP)};
    return delete_record(vol, &map_key, sizeof(map_key));
}

int apfs_lookup(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, apfs_ino_t *out_ino,
                uint8_t *out_dtype) {
    if (len == 0 || len > APFS_NAME_MAX) {
        return len == 0 ? -EINVAL : -ENAMETOOLONG;
    }
    dir_entry entry;
    int err = find_entry(vol, dir_ino, name, len, &entry);
    if (err != 0) {
        return err;
    }
    if (out_ino) {
        *out_ino = entry.ino;
    }
    if (out_dtype) {
        *out_dtype = entry.dtype;
    }
    return 0;
}

typedef struct {
    uint64_t dir_ino;
    uint32_t min_hash;
    uint32_t min_ord;
    uint32_t cur_hash;
    uint32_t cur_ord;
    bool has_cur;
    apfs_dirent *out;
    size_t max_entries;
    size_t count;
    bool reached_end;
} readdir_ctx;

static int readdir_cb(const void *key, uint16_t klen, const void *val, uint16_t vlen, void *vctx) {
    (void)klen;
    (void)vlen;
    readdir_ctx *ctx = (readdir_ctx *)vctx;
    uint64_t hdr = 0;
    memcpy(&hdr, key, sizeof(hdr));
    if (apfs_jkey_oid(hdr) != ctx->dir_ino || apfs_jkey_type(hdr) != APFS_TYPE_DIR_REC) {
        ctx->reached_end = true;
        return 1;
    }
    uint32_t nlh = 0;
    memcpy(&nlh, (const uint8_t *)key + 8, sizeof(nlh));
    uint32_t hash = nlh >> APFS_J_DREC_HASH_SHIFT;
    if (!ctx->has_cur || hash != ctx->cur_hash) {
        ctx->cur_hash = hash;
        ctx->cur_ord = 0;
        ctx->has_cur = true;
    } else {
        ctx->cur_ord++;
    }
    if (hash < ctx->min_hash || (hash == ctx->min_hash && ctx->cur_ord < ctx->min_ord)) {
        return 0;
    }
    if (ctx->count >= ctx->max_entries) {
        return 1;
    }
    apfs_j_drec_val_t dv;
    memcpy(&dv, val, sizeof(dv));
    size_t nlen = nlh & APFS_J_DREC_LEN_MASK;
    if (nlen > 0 && ((const uint8_t *)key)[12 + nlen - 1u] == '\0') {
        nlen--;
    }
    if (nlen > APFS_NAME_MAX) {
        nlen = APFS_NAME_MAX;
    }
    apfs_dirent *ent = &ctx->out[ctx->count++];
    ent->ino = dv.file_id;
    ent->dtype = (uint8_t)(dv.flags & 0x0Fu);
    ent->name_len = (uint16_t)nlen;
    memcpy(ent->name, (const uint8_t *)key + 12, nlen);
    ent->name[nlen] = '\0';
    ent->next_cookie = ((uint64_t)hash << 16) | (uint64_t)(ctx->cur_ord + 1u);
    return 0;
}

int apfs_readdir(apfs_volume *vol, apfs_ino_t dir_ino, uint64_t *io_cookie, apfs_dirent *out, size_t max_entries,
                 size_t *out_count) {
    *out_count = 0;
    if (*io_cookie == UINT64_MAX || max_entries == 0) {
        return 0;
    }
    parsed_inode din;
    int err = load_inode(vol, dir_ino, &din);
    if (err != 0) {
        return err;
    }
    if (!S_ISDIR(din.base.mode)) {
        return -ENOTDIR;
    }

    uint32_t min_hash = (uint32_t)(*io_cookie >> 16);
    uint32_t min_ord = (uint32_t)(*io_cookie & 0xFFFFu);

    uint8_t sk[16];
    apfs_j_drec_hashed_key_t *dk = (apfs_j_drec_hashed_key_t *)sk;
    dk->hdr.obj_id_and_type = apfs_make_jkey(dir_ino, APFS_TYPE_DIR_REC);
    dk->name_len_and_hash = (min_hash << APFS_J_DREC_HASH_SHIFT) | 1u;
    sk[12] = '\0';

    readdir_ctx rctx = {
        .dir_ino = dir_ino,
        .min_hash = min_hash,
        .min_ord = min_ord,
        .out = out,
        .max_entries = max_entries,
        .count = 0,
        .reached_end = false,
    };
    err = scan_records(vol, sk, 13u, readdir_cb, &rctx);
    if (err != 0) {
        return err;
    }
    *out_count = rctx.count;
    if (rctx.reached_end || rctx.count < max_entries) {
        *io_cookie = UINT64_MAX;
    } else if (rctx.count > 0) {
        *io_cookie = out[rctx.count - 1u].next_cookie;
    }
    return 0;
}

// Checks that a name is free to be created, and loads its directory.
static int prepare_name(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, parsed_inode *out_dir) {
    int err = check_name(name, len);
    if (err == 0) {
        err = load_target_dir(vol, dir_ino, out_dir);
    }
    if (err != 0) {
        return err;
    }
    dir_entry entry;
    err = find_entry(vol, dir_ino, name, len, &entry);
    return err == 0 ? -EEXIST : err == -ENOENT ? 0 : err;
}

typedef struct {
    uint16_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t rdev;
    const char *target;
    size_t target_len;
} node_options;

static int add_node(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, const node_options *opts,
                    apfs_stat *out) {
    parsed_inode dir;
    int err = prepare_name(vol, dir_ino, name, len, &dir);
    if (err != 0) {
        return err;
    }
    const uint16_t mode = opts->mode;
    const uint64_t now = apfs_now_ns();
    const apfs_ino_t ino = new_object_id(vol);
    parsed_inode in = {
        .base =
            {
                .parent_id = dir_ino,
                .create_time = now,
                .mod_time = now,
                .change_time = now,
                .access_time = now,
                .internal_flags = APFS_INODE_NO_RSRC_FORK,
                .nlink = S_ISDIR(mode) ? 0 : 1,
                .owner = opts->uid,
                .group = opts->gid,
                .mode = mode,
            },
        .stream = {.id = ino},
        .has_rdev = S_ISCHR(mode) || S_ISBLK(mode),
        .rdev = opts->rdev,
        .no_xattr = true,
    };
    set_name(&in, name, len);
    err = store_inode(vol, ino, &in);
    if (err != 0) {
        return err;
    }
    if (S_ISLNK(mode)) {
        xattr_value val = {.is_system = true, .len = (uint16_t)(opts->target_len + 1u)};
        memcpy(val.data, opts->target, opts->target_len);
        err = store_xattr(vol, ino, k_symlink_xattr, &val);
    }
    if (err == 0) {
        err = put_entry(vol, dir_ino, name, len, ino, now, mode_to_dtype(mode), 0);
    }
    if (err == 0) {
        err = store_dir(vol, dir_ino, &dir, 1, now);
    }
    if (err != 0) {
        return err;
    }
    bump_vol_obj_count(vol, mode, 1);
    return out ? fill_stat(vol, ino, &in, out) : 0;
}

static int create_node(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, const node_options *opts,
                       apfs_stat *out) {
    int err = 0;
    do {
        err = apfs_op_begin(vol, false);
        if (err == 0) {
            err = add_node(vol, dir_ino, name, len, opts, out);
        }
    } while (apfs_op_end(vol, &err));
    return err;
}

int apfs_create(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, uint16_t mode, uint32_t uid,
                uint32_t gid, apfs_stat *out) {
    node_options opts = {.mode = (uint16_t)(S_IFREG | (mode & 07777u)), .uid = uid, .gid = gid};
    return create_node(vol, dir_ino, name, len, &opts, out);
}

int apfs_mkdir(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, uint16_t mode, uint32_t uid,
               uint32_t gid, apfs_stat *out) {
    node_options opts = {.mode = (uint16_t)(S_IFDIR | (mode & 07777u)), .uid = uid, .gid = gid};
    return create_node(vol, dir_ino, name, len, &opts, out);
}

int apfs_mknod(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, uint16_t mode, uint32_t uid,
               uint32_t gid, uint32_t rdev, apfs_stat *out) {
    if (vol->read_only) {
        return -EROFS;
    }
    if ((mode & S_IFMT) == 0) {
        mode |= S_IFREG;
    }
    if (S_ISDIR(mode) || S_ISLNK(mode)) {
        return -EINVAL;
    }
    node_options opts = {.mode = mode, .uid = uid, .gid = gid, .rdev = rdev};
    return create_node(vol, dir_ino, name, len, &opts, out);
}

int apfs_symlink(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, const char *target,
                 size_t target_len, uint16_t mode, uint32_t uid, uint32_t gid, apfs_stat *out) {
    if (vol->read_only) {
        return -EROFS;
    }
    if (target_len >= PATH_MAX) {
        return -ENAMETOOLONG;
    }
    node_options opts = {
        .mode = (uint16_t)(S_IFLNK | (mode & 07777u)),
        .uid = uid,
        .gid = gid,
        .target = target,
        .target_len = target_len,
    };
    return create_node(vol, dir_ino, name, len, &opts, out);
}

ssize_t apfs_readlink(apfs_volume *vol, apfs_ino_t ino, char *buf, size_t buf_size) {
    parsed_inode in;
    int err = load_inode(vol, ino, &in);
    if (err != 0) {
        return err;
    }
    if (!S_ISLNK(in.base.mode)) {
        return -EINVAL;
    }
    xattr_value val;
    err = load_xattr(vol, ino, k_symlink_xattr, &val);
    if (err != 0) {
        return err;
    }
    if (val.is_stream) {
        size_t want = buf_size;
        if (val.stream.info.size < want) {
            want = (size_t)val.stream.info.size;
        }
        ssize_t n = apfs_stream_read(vol, &val.stream, buf, want, 0);
        if (n < 0) {
            return n;
        }
        return (ssize_t)strnlen(buf, (size_t)n);
    }
    size_t len = strnlen((const char *)val.data, val.len);
    if (len > buf_size) {
        len = buf_size;
    }
    memcpy(buf, val.data, len);
    return (ssize_t)len;
}

static int add_link(apfs_volume *vol, apfs_ino_t ino, apfs_ino_t dir_ino, const char *name, size_t len) {
    parsed_inode target;
    int err = load_inode(vol, ino, &target);
    if (err != 0) {
        return err;
    }
    if (S_ISDIR(target.base.mode)) {
        return -EPERM;
    }
    if (target.base.parent_id == APFS_PRIV_DIR_INO) {
        return -ENOENT;
    }
    parsed_inode dir;
    err = prepare_name(vol, dir_ino, name, len, &dir);
    if (err != 0) {
        return err;
    }
    if (target.base.nlink == 1) {
        // Only an inode with several names has sibling records.
        const size_t first_len = strlen(target.name);
        dir_entry first;
        err = find_entry(vol, target.base.parent_id, target.name, first_len, &first);
        if (err != 0) {
            return err == -ENOENT ? -EIO : err;
        }
        if (first.sibling_id == 0) {
            uint64_t sibling_id = new_object_id(vol);
            err = put_entry(vol, target.base.parent_id, target.name, first_len, ino, first.date_added, first.dtype,
                            sibling_id);
            if (err == 0) {
                err = put_sibling(vol, ino, sibling_id, target.base.parent_id, target.name, first_len);
            }
            if (err != 0) {
                return err;
            }
        }
    }
    const uint64_t now = apfs_now_ns();
    const uint64_t sibling_id = new_object_id(vol);
    err = put_entry(vol, dir_ino, name, len, ino, now, mode_to_dtype(target.base.mode), sibling_id);
    if (err == 0) {
        err = put_sibling(vol, ino, sibling_id, dir_ino, name, len);
    }
    if (err != 0) {
        return err;
    }
    target.base.nlink++;
    target.base.change_time = now;
    err = store_inode(vol, ino, &target);
    if (err == 0) {
        err = store_dir(vol, dir_ino, &dir, 1, now);
    }
    return err;
}

int apfs_link(apfs_volume *vol, apfs_ino_t ino, apfs_ino_t new_dir, const char *new_name, size_t new_len) {
    int err = 0;
    do {
        err = apfs_op_begin(vol, false);
        if (err == 0) {
            err = add_link(vol, ino, new_dir, new_name, new_len);
        }
    } while (apfs_op_end(vol, &err));
    return err;
}

static bool is_primary_name(const apfs_volume *vol, const parsed_inode *in, apfs_ino_t dir_ino, const char *name,
                            size_t len) {
    return in->base.parent_id == dir_ino &&
           apfs_name_cmp(in->name, strlen(in->name), name, len, vol->case_insensitive) == 0;
}

static int remove_entry(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, bool is_dir,
                        apfs_ino_t *out_ino) {
    int err = check_name(name, len);
    if (err != 0) {
        return err;
    }
    parsed_inode dir;
    err = load_dir(vol, dir_ino, &dir);
    if (err != 0) {
        return err;
    }
    dir_entry entry;
    err = find_entry(vol, dir_ino, name, len, &entry);
    if (err != 0) {
        return err;
    }
    parsed_inode in;
    err = load_inode(vol, entry.ino, &in);
    if (err != 0) {
        return err;
    }
    if (S_ISDIR(in.base.mode) != is_dir) {
        return is_dir ? -ENOTDIR : -EPERM;
    }
    if (is_dir && in.base.nchildren > 0) {
        return -ENOTEMPTY;
    }

    const uint64_t now = apfs_now_ns();
    err = delete_record(vol, entry.key, entry.key_len);
    if (err == 0 && entry.sibling_id != 0) {
        err = delete_sibling(vol, entry.ino, entry.sibling_id);
    }
    if (err == 0) {
        err = store_dir(vol, dir_ino, &dir, -1, now);
    }
    if (err != 0) {
        return err;
    }
    if (!is_dir && --in.base.nlink > 0) {
        in.base.change_time = now;
        if (is_primary_name(vol, &in, dir_ino, name, len)) {
            apfs_j_key_t key = {.obj_id_and_type = apfs_make_jkey(entry.ino, APFS_TYPE_SIBLING_LINK)};
            sibling_ctx ctx = {.ino = entry.ino};
            err = scan_records(vol, &key, sizeof(key), first_sibling_cb, &ctx);
            if (err != 0 || !ctx.found) {
                return err != 0 ? err : -EIO;
            }
            in.base.parent_id = ctx.parent_ino;
            set_name(&in, ctx.name, ctx.name_len);
        }
        err = store_inode(vol, entry.ino, &in);
    } else if (vol->hooks.is_inode_open && vol->hooks.is_inode_open(vol->hooks_ctx, entry.ino)) {
        bump_vol_obj_count(vol, in.base.mode, -1);
        err = put_orphan(vol, entry.ino, &in, now);
    } else {
        err = destroy_inode(vol, entry.ino, &in);
    }
    if (err == 0 && out_ino) {
        *out_ino = entry.ino;
    }
    return err;
}

int apfs_unlink(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len, apfs_ino_t *out_ino) {
    int err = 0;
    do {
        err = apfs_op_begin(vol, true);
        if (err == 0) {
            err = remove_entry(vol, dir_ino, name, len, false, out_ino);
        }
    } while (apfs_op_end(vol, &err));
    return err;
}

int apfs_rmdir(apfs_volume *vol, apfs_ino_t dir_ino, const char *name, size_t len) {
    int err = 0;
    do {
        err = apfs_op_begin(vol, true);
        if (err == 0) {
            err = remove_entry(vol, dir_ino, name, len, true, nullptr);
        }
    } while (apfs_op_end(vol, &err));
    return err;
}

// Returns -EINVAL if `dir_ino` is `ancestor` or below it.
static int check_not_below(apfs_volume *vol, apfs_ino_t dir_ino, apfs_ino_t ancestor) {
    while (dir_ino != ancestor) {
        if (dir_ino == APFS_ROOT_INO) {
            return 0;
        }
        parsed_inode in;
        int err = load_inode(vol, dir_ino, &in);
        if (err != 0) {
            return err;
        }
        dir_ino = in.base.parent_id;
    }
    return -EINVAL;
}

// Points an inode to where one of its names is now.
static int move_name(apfs_volume *vol, apfs_ino_t ino, uint64_t sibling_id, apfs_ino_t old_dir, const char *old_name,
                     size_t old_len, apfs_ino_t new_dir, const char *new_name, size_t new_len, uint64_t now) {
    parsed_inode in;
    int err = load_inode(vol, ino, &in);
    if (err == 0 && sibling_id != 0) {
        err = put_sibling(vol, ino, sibling_id, new_dir, new_name, new_len);
    }
    if (err != 0) {
        return err;
    }
    if (sibling_id == 0 || is_primary_name(vol, &in, old_dir, old_name, old_len)) {
        in.base.parent_id = new_dir;
        set_name(&in, new_name, new_len);
    }
    in.base.change_time = now;
    return store_inode(vol, ino, &in);
}

static int swap_entries(apfs_volume *vol, apfs_ino_t a_dir, const dir_entry *a, apfs_ino_t b_dir, const dir_entry *b) {
    size_t a_len = 0;
    const char *a_name = entry_name(a, &a_len);
    size_t b_len = 0;
    const char *b_name = entry_name(b, &b_len);
    const uint64_t now = apfs_now_ns();
    int err = put_entry(vol, a_dir, a_name, a_len, b->ino, b->date_added, b->dtype, b->sibling_id);
    if (err == 0) {
        err = put_entry(vol, b_dir, b_name, b_len, a->ino, a->date_added, a->dtype, a->sibling_id);
    }
    if (err == 0) {
        err = move_name(vol, a->ino, a->sibling_id, a_dir, a_name, a_len, b_dir, b_name, b_len, now);
    }
    if (err == 0) {
        err = move_name(vol, b->ino, b->sibling_id, b_dir, b_name, b_len, a_dir, a_name, a_len, now);
    }
    return err;
}

static int rename_entry(apfs_volume *vol, apfs_ino_t old_dir, const char *old_name, size_t old_len, apfs_ino_t new_dir,
                        const char *new_name, size_t new_len, uint32_t flags) {
    dir_entry from;
    int err = find_entry(vol, old_dir, old_name, old_len, &from);
    if (err != 0) {
        return err;
    }
    parsed_inode dir;
    err = load_target_dir(vol, new_dir, &dir);
    if (err != 0) {
        return err;
    }
    dir_entry to;
    err = find_entry(vol, new_dir, new_name, new_len, &to);
    if (err != 0 && err != -ENOENT) {
        return err;
    }
    bool replaces = err == 0;
    if (replaces && (flags & APFS_RENAME_EXCL)) {
        return -EEXIST;
    }
    if (!replaces && (flags & APFS_RENAME_SWAP)) {
        return -ENOENT;
    }
    if (replaces && to.ino == from.ino) {
        // The same entry can get other letter case. Other than that these are two names of one inode.
        size_t stored_len = 0;
        const char *stored = entry_name(&from, &stored_len);
        if (from.key_len != to.key_len || memcmp(from.key, to.key, from.key_len) != 0 ||
            (stored_len == new_len && memcmp(stored, new_name, new_len) == 0)) {
            return 0;
        }
        replaces = false;
    }
    if (from.dtype == DT_DIR && old_dir != new_dir) {
        err = check_not_below(vol, new_dir, from.ino);
        if (err != 0) {
            return err;
        }
    }
    if (flags & APFS_RENAME_SWAP && replaces) {
        if (to.dtype == DT_DIR && old_dir != new_dir) {
            err = check_not_below(vol, old_dir, to.ino);
            if (err != 0) {
                return err;
            }
        }
        return swap_entries(vol, old_dir, &from, new_dir, &to);
    }
    if (replaces) {
        if ((from.dtype == DT_DIR) != (to.dtype == DT_DIR)) {
            return from.dtype == DT_DIR ? -ENOTDIR : -EISDIR;
        }
        err = remove_entry(vol, new_dir, new_name, new_len, to.dtype == DT_DIR, nullptr);
        if (err != 0) {
            return err;
        }
    }

    const uint64_t now = apfs_now_ns();
    err = delete_record(vol, from.key, from.key_len);
    if (err == 0) {
        err = put_entry(vol, new_dir, new_name, new_len, from.ino, now, from.dtype, from.sibling_id);
    }
    if (err == 0) {
        err = move_name(vol, from.ino, from.sibling_id, old_dir, old_name, old_len, new_dir, new_name, new_len, now);
    }
    if (err == 0) {
        err = load_dir(vol, old_dir, &dir);
    }
    if (err == 0) {
        err = store_dir(vol, old_dir, &dir, old_dir == new_dir ? 0 : -1, now);
    }
    if (err == 0 && old_dir != new_dir) {
        err = load_dir(vol, new_dir, &dir);
        if (err == 0) {
            err = store_dir(vol, new_dir, &dir, 1, now);
        }
    }
    return err;
}

int apfs_rename(apfs_volume *vol, apfs_ino_t old_dir, const char *old_name, size_t old_len, apfs_ino_t new_dir,
                const char *new_name, size_t new_len, uint32_t flags) {
    if (vol->read_only) {
        return -EROFS;
    }
    if ((flags & APFS_RENAME_EXCL) && (flags & APFS_RENAME_SWAP)) {
        return -EINVAL;
    }
    int err = check_name(old_name, old_len);
    if (err == 0) {
        err = check_name(new_name, new_len);
    }
    if (err != 0) {
        return err;
    }
    do {
        err = apfs_op_begin(vol, true);
        if (err == 0) {
            err = rename_entry(vol, old_dir, old_name, old_len, new_dir, new_name, new_len, flags);
        }
    } while (apfs_op_end(vol, &err));
    return err;
}

int apfs_getattr(apfs_volume *vol, apfs_ino_t ino, apfs_stat *out) {
    parsed_inode in;
    int err = load_inode(vol, ino, &in);
    return err != 0 ? err : fill_stat(vol, ino, &in, out);
}

int apfs_get_name(apfs_volume *vol, apfs_ino_t ino, char *buf, size_t buf_size, apfs_ino_t *out_parent) {
    parsed_inode in;
    int err = load_inode(vol, ino, &in);
    if (err != 0) {
        return err;
    }
    if (out_parent) {
        *out_parent = in.base.parent_id;
    }
    if (!in.has_name) {
        return -ENOENT;
    }
    return strlcpy(buf, in.name, buf_size) < buf_size ? 0 : -ERANGE;
}

static int check_has_contents(const parsed_inode *in) {
    if (S_ISREG(in->base.mode)) {
        return 0;
    }
    return S_ISDIR(in->base.mode) ? -EISDIR : -EINVAL;
}

static int prepare_stream(apfs_volume *vol, parsed_inode *in, uint64_t size) {
    if (in->has_stream) {
        return apfs_stream_unshare(vol, &in->stream, size);
    }
    in->has_stream = true;
    return apfs_stream_set_refs(vol, in->stream.id, 1u);
}

static bool is_mapped_shared(const apfs_volume *vol, apfs_ino_t ino) {
    return vol->hooks.is_mapped_shared && vol->hooks.is_mapped_shared(vol->hooks_ctx, ino);
}

static int resize(apfs_volume *vol, apfs_ino_t ino, parsed_inode *in, uint64_t size, bool *out_done) {
    int err = check_has_contents(in);
    if (err != 0) {
        return err;
    }
    if (size > k_max_file_size) {
        return -EFBIG;
    }
    const uint64_t old_size = in->has_stream ? in->stream.info.size : 0;
    if (size == old_size) {
        return 0;
    }
    if (size < old_size && is_mapped_shared(vol, ino)) {
        // The file can grow again, and mappings have to see what it gets then. The last of them to go has the rest
        // trimmed.
        err = prepare_stream(vol, in, size);
        if (err != 0) {
            return err;
        }
        in->stream.info.size = size;
    } else if (size == 0) {
        bool deleted = false;
        err = release_file_stream(vol, &in->stream, &deleted);
        in->has_stream = false;
        in->stream = (apfs_stream){.id = deleted ? in->stream.id : new_object_id(vol)};
        return err;
    } else {
        err = prepare_stream(vol, in, MIN(size, old_size));
        if (err != 0) {
            return err;
        }
        if (size > old_size) {
            return apfs_stream_extend(vol, &in->stream, size);
        }
        err = apfs_stream_trim(vol, &in->stream, size, MAX_STEP_EXTENTS, out_done);
        if (err != 0 || !*out_done) {
            return err;
        }
    }
    bool moved = false;
    return apfs_stream_clear_last_page(vol, &in->stream, &moved);
}

static int change_attributes(apfs_volume *vol, apfs_ino_t ino, uint32_t mask, const apfs_stat *attr, bool *out_done) {
    *out_done = true;
    parsed_inode in;
    int err = load_inode(vol, ino, &in);
    if (err != 0) {
        return err;
    }
    const uint64_t now = apfs_now_ns();
    in.base.change_time = now;
    if (mask & APFS_SETATTR_SIZE) {
        in.base.mod_time = now;
        err = resize(vol, ino, &in, attr->size, out_done);
        if (err != 0) {
            return err;
        }
        vol->op.moved_ino = ino;
        if (!*out_done) {
            return store_inode(vol, ino, &in);
        }
    }
    if (mask & APFS_SETATTR_MODE) {
        in.base.mode = (uint16_t)((in.base.mode & S_IFMT) | (attr->mode & 07777u));
    }
    if (mask & APFS_SETATTR_UID) {
        in.base.owner = attr->uid;
    }
    if (mask & APFS_SETATTR_GID) {
        in.base.group = attr->gid;
    }
    if (mask & APFS_SETATTR_ATIME) {
        in.base.access_time = attr->access_ns;
    }
    if (mask & APFS_SETATTR_MTIME) {
        in.base.mod_time = attr->mod_ns;
    }
    if (mask & APFS_SETATTR_CTIME) {
        in.base.change_time = attr->change_ns;
    }
    if (mask & APFS_SETATTR_BIRTHTIME) {
        in.base.create_time = attr->create_ns;
    }
    if (mask & APFS_SETATTR_BSD_FLAGS) {
        in.base.bsd_flags = attr->bsd_flags;
    }
    if (mask & APFS_SETATTR_RDEV) {
        in.has_rdev = true;
        in.rdev = attr->rdev;
    }
    return store_inode(vol, ino, &in);
}

int apfs_setattr(apfs_volume *vol, apfs_ino_t ino, uint32_t mask, const apfs_stat *attr) {
    bool done = false;
    int err = 0;
    while (err == 0 && !done) {
        do {
            err = apfs_op_begin(vol, (mask & APFS_SETATTR_SIZE) != 0);
            if (err == 0) {
                err = change_attributes(vol, ino, mask, attr, &done);
            }
        } while (apfs_op_end(vol, &err));
    }
    return err;
}

ssize_t apfs_pread(apfs_volume *vol, apfs_ino_t ino, void *buf, size_t count, uint64_t offset) {
    parsed_inode in;
    int err = load_inode(vol, ino, &in);
    if (err == 0) {
        err = check_has_contents(&in);
    }
    if (err != 0) {
        return err;
    }
    return in.has_stream ? apfs_stream_read(vol, &in.stream, buf, count, offset) : 0;
}

static int write_part(apfs_volume *vol, apfs_ino_t ino, const void *buf, size_t count, uint64_t offset,
                      apfs_stat *out) {
    parsed_inode in;
    int err = load_inode(vol, ino, &in);
    if (err == 0) {
        err = check_has_contents(&in);
    }
    if (err != 0) {
        return err;
    }
    if (count > 0) {
        const uint64_t old_id = in.stream.id;
        const uint64_t end = offset + count;
        const bool retained_tail = end > in.stream.info.size && end < in.stream.info.alloced_size;
        err = prepare_stream(vol, &in, in.stream.info.size);
        bool moved = in.stream.id != old_id;
        if (err == 0) {
            err = apfs_stream_write(vol, &in.stream, buf, count, offset, &moved);
        }
        if (err == 0 && retained_tail) {
            err = apfs_stream_clear_last_page(vol, &in.stream, &moved);
        }
        if (err != 0) {
            return err;
        }
        const uint64_t now = apfs_now_ns();
        in.base.mod_time = now;
        in.base.change_time = now;
        in.base.write_generation_counter++;
        err = store_inode(vol, ino, &in);
        if (err != 0) {
            return err;
        }
        if (moved) {
            vol->op.moved_ino = ino;
        }
    }
    return out ? fill_stat(vol, ino, &in, out) : 0;
}

ssize_t apfs_pwrite(apfs_volume *vol, apfs_ino_t ino, const void *buf, size_t count, uint64_t offset, apfs_stat *out) {
    if (vol->read_only) {
        return -EROFS;
    }
    if (offset > k_max_file_size || count > k_max_file_size - offset) {
        return -EFBIG;
    }
    size_t done = 0;
    do {
        size_t part = MAX_WRITE_SIZE - (size_t)((offset + done) % MAX_WRITE_SIZE);
        if (part > count - done) {
            part = count - done;
        }
        int err = 0;
        do {
            err = apfs_op_begin(vol, false);
            if (err == 0) {
                err = write_part(vol, ino, (const uint8_t *)buf + done, part, offset + done, out);
            }
        } while (apfs_op_end(vol, &err));
        if (err != 0) {
            return done > 0 ? (ssize_t)done : err;
        }
        done += part;
    } while (done < count);
    return (ssize_t)done;
}

static int punch_part(apfs_volume *vol, apfs_ino_t ino, uint64_t *start, uint64_t end) {
    parsed_inode in;
    int err = load_inode(vol, ino, &in);
    if (err == 0) {
        err = check_has_contents(&in);
    }
    if (err != 0) {
        return err;
    }
    if (!in.has_stream || *start >= in.stream.info.alloced_size) {
        *start = end;
        return 0;
    }
    err = prepare_stream(vol, &in, in.stream.info.size);
    if (err == 0 && is_mapped_shared(vol, ino)) {
        err = apfs_stream_clear(vol, &in.stream, *start, end);
        *start = end;
    } else if (err == 0) {
        err = apfs_stream_punch(vol, &in.stream, *start, end, start);
    }
    if (err != 0) {
        return err;
    }
    const uint64_t now = apfs_now_ns();
    in.base.mod_time = now;
    in.base.change_time = now;
    in.base.write_generation_counter++;
    vol->op.moved_ino = ino;
    return store_inode(vol, ino, &in);
}

int apfs_punch_hole(apfs_volume *vol, apfs_ino_t ino, uint64_t start, uint64_t end) {
    int err = 0;
    while (err == 0 && start < end) {
        uint64_t next = start;
        do {
            next = start;
            err = apfs_op_begin(vol, true);
            if (err == 0) {
                err = punch_part(vol, ino, &next, end);
            }
        } while (apfs_op_end(vol, &err));
        start = next == start ? end : next;
    }
    return err;
}

static int align_part(apfs_volume *vol, apfs_ino_t ino, apfs_map_request request, bool can_move, apfs_extent *out,
                      size_t capacity, apfs_map_batch *batch) {
    parsed_inode in;
    int err = load_inode(vol, ino, &in);
    if (err == 0) {
        err = check_has_contents(&in);
    }
    if (err != 0) {
        return err;
    }
    if (!in.has_stream) {
        *batch = (apfs_map_batch){.next = request.start, .done = true};
        return request.kind == APFS_MAP_FAULT ? -EFAULT : 0;
    }
    bool changed = false;
    err = apfs_stream_align(vol, &in.stream, request, can_move, out, capacity, batch, &changed);
    if (err != 0 || !changed) {
        return err;
    }
    vol->op.moved_ino = ino;
    return store_inode(vol, ino, &in);
}

int apfs_align(apfs_volume *vol, apfs_ino_t ino, apfs_map_request request, apfs_extent *out, size_t capacity,
               apfs_map_batch *batch) {
    if (!vol->read_only) {
        int err;
        do {
            err = apfs_op_begin(vol, false);
            if (err == 0) {
                err = align_part(vol, ino, request, true, out, capacity, batch);
            }
        } while (apfs_op_end(vol, &err));
        if (request.kind != APFS_MAP_PRIVATE || err != -ENOSPC) {
            return err;
        }
    }
    request.kind = APFS_MAP_PRIVATE;
    return align_part(vol, ino, request, false, out, capacity, batch);
}

static int trim_part(apfs_volume *vol, apfs_ino_t ino, bool *out_done) {
    *out_done = true;
    parsed_inode in;
    int err = load_inode(vol, ino, &in);
    if (err != 0 || !in.has_stream) {
        return err;
    }
    const uint64_t keep = roundup(in.stream.info.size, APFS_PAGE_SIZE);
    if (in.stream.info.alloced_size <= keep) {
        return 0;
    }
    err = apfs_stream_trim(vol, &in.stream, keep, MAX_STEP_EXTENTS, out_done);
    if (err != 0) {
        return err;
    }
    vol->op.moved_ino = ino;
    return store_inode(vol, ino, &in);
}

int apfs_trim(apfs_volume *vol, apfs_ino_t ino) {
    bool done = vol->read_only;
    int err = 0;
    while (err == 0 && !done) {
        do {
            err = apfs_op_begin(vol, true);
            if (err == 0) {
                err = trim_part(vol, ino, &done);
            }
        } while (apfs_op_end(vol, &err));
    }
    return err == -ENOENT ? 0 : err;
}

static int clone_xattrs(apfs_volume *vol, apfs_ino_t src_ino, apfs_ino_t dst_ino, bool security) {
    xattr_names_ctx xattrs;
    int err = get_xattr_names(vol, src_ino, &xattrs);
    for (size_t i = 0; err == 0 && i < xattrs.count; i++) {
        if (!security && strcmp(xattrs.names[i], k_security_xattr) == 0) {
            continue;
        }
        xattr_value val;
        err = load_xattr(vol, src_ino, xattrs.names[i], &val);
        if (err == 0 && val.is_stream) {
            err = apfs_stream_copy(vol, &val.stream, val.stream.info.size);
        }
        if (err == 0) {
            err = store_xattr(vol, dst_ino, xattrs.names[i], &val);
        }
    }
    free(xattrs.names);
    return err;
}

static int add_clone(apfs_volume *vol, apfs_ino_t src_ino, apfs_ino_t dir_ino, const char *name, size_t len,
                     const apfs_clone_options *opts, apfs_stat *out) {
    parsed_inode in;
    int err = load_inode(vol, src_ino, &in);
    if (err != 0) {
        return err;
    }
    parsed_inode dir;
    err = prepare_name(vol, dir_ino, name, len, &dir);
    if (err != 0) {
        return err;
    }
    const uint64_t now = apfs_now_ns();
    const apfs_ino_t ino = new_object_id(vol);
    in.base.parent_id = dir_ino;
    if (!opts->security) {
        in.base.internal_flags &= ~(uint64_t)APFS_INODE_HAS_SECURITY_EA;
    }
    // For a directory this is the number of children.
    in.base.nlink = S_ISDIR(in.base.mode) ? 0 : 1;
    if (!opts->keep_owner) {
        in.base.owner = opts->uid;
        in.base.group = opts->gid;
        in.base.mode = (uint16_t)((in.base.mode & S_IFMT) | (opts->mode & 07777u));
    }
    in.base.change_time = now;
    set_name(&in, name, len);
    if (in.has_stream && is_mapped_shared(vol, src_ino)) {
        err = apfs_stream_copy(vol, &in.stream, in.stream.info.size);
        if (err == 0) {
            err = apfs_stream_set_refs(vol, in.stream.id, 1u);
        }
    } else if (in.has_stream) {
        uint32_t refs = 0;
        err = apfs_stream_get_refs(vol, in.stream.id, &refs);
        if (err == 0) {
            err = apfs_stream_set_refs(vol, in.stream.id, refs + 1u);
        }
    } else {
        in.stream.id = ino;
    }
    if (err == 0) {
        err = store_inode(vol, ino, &in);
    }
    if (err == 0) {
        err = clone_xattrs(vol, src_ino, ino, opts->security);
    }
    if (err == 0) {
        err = put_entry(vol, dir_ino, name, len, ino, now, mode_to_dtype(in.base.mode), 0);
    }
    if (err == 0) {
        err = store_dir(vol, dir_ino, &dir, 1, now);
    }
    if (err != 0) {
        return err;
    }
    bump_vol_obj_count(vol, in.base.mode, 1);
    return out ? fill_stat(vol, ino, &in, out) : 0;
}

int apfs_clone(apfs_volume *vol, apfs_ino_t src_ino, apfs_ino_t dst_dir, const char *dst_name, size_t dst_len,
               const apfs_clone_options *opts, apfs_stat *out) {
    int err = 0;
    do {
        err = apfs_op_begin(vol, false);
        if (err == 0) {
            err = add_clone(vol, src_ino, dst_dir, dst_name, dst_len, opts, out);
        }
    } while (apfs_op_end(vol, &err));
    return err;
}

int apfs_get_extents(apfs_volume *vol, apfs_ino_t ino, uint64_t start_offset, apfs_extent *out, size_t max_extents,
                     size_t *out_count) {
    *out_count = 0;
    parsed_inode in;
    int err = load_inode(vol, ino, &in);
    if (err != 0 || !in.has_stream) {
        return err;
    }
    const uint64_t end = in.stream.info.alloced_size;
    return apfs_stream_get_extents(vol, in.stream.id, start_offset, end, true, out, max_extents, out_count);
}

int apfs_seek_data_hole(apfs_volume *vol, apfs_ino_t ino, uint64_t offset, bool find_hole, uint64_t *out_offset) {
    parsed_inode in;
    int err = load_inode(vol, ino, &in);
    if (err == 0) {
        err = check_has_contents(&in);
    }
    if (err != 0) {
        return err;
    }
    const uint64_t size = in.has_stream ? in.stream.info.size : 0;
    if (offset >= size) {
        return -ENXIO;
    }
    while (offset < size) {
        apfs_extent exts[32];
        size_t count = 0;
        err = apfs_stream_get_extents(vol, in.stream.id, offset, size, false, exts, 32u, &count);
        if (err != 0) {
            return err;
        }
        for (size_t i = 0; i < count; i++) {
            if ((exts[i].phys_block == 0) == find_hole) {
                *out_offset = exts[i].logical_offset > offset ? exts[i].logical_offset : offset;
                return 0;
            }
        }
        if (count < 32u) {
            break;
        }
        offset = exts[count - 1u].logical_offset + exts[count - 1u].length;
    }
    *out_offset = size;
    return find_hole ? 0 : -ENXIO;
}

ssize_t apfs_getxattr(apfs_volume *vol, apfs_ino_t ino, const char *name, void *buf, size_t size, uint64_t position) {
    if (is_internal_xattr(name)) {
        return -ENOATTR;
    }
    parsed_inode in;
    int err = load_inode(vol, ino, &in);
    if (err != 0) {
        return err;
    }
    xattr_value val;
    err = load_xattr(vol, ino, name, &val);
    if (err != 0) {
        return err;
    }
    if (!buf) {
        return val.is_stream ? (ssize_t)val.stream.info.size : val.len;
    }
    if (val.is_stream) {
        return apfs_stream_read(vol, &val.stream, buf, size, position);
    }
    if (position >= val.len) {
        return 0;
    }
    if (size > val.len - position) {
        size = val.len - position;
    }
    memcpy(buf, val.data + position, size);
    return (ssize_t)size;
}

static int store_changed_xattr(apfs_volume *vol, apfs_ino_t ino, parsed_inode *in, const char *name, bool exists) {
    if (strcmp(name, k_resource_fork_xattr) == 0) {
        in->base.internal_flags &= ~(uint64_t)(APFS_INODE_HAS_RSRC_FORK | APFS_INODE_NO_RSRC_FORK);
        in->base.internal_flags |= exists ? APFS_INODE_HAS_RSRC_FORK : APFS_INODE_NO_RSRC_FORK;
    } else if (strcmp(name, k_security_xattr) == 0) {
        in->base.internal_flags &= ~(uint64_t)APFS_INODE_HAS_SECURITY_EA;
        if (exists) {
            in->base.internal_flags |= APFS_INODE_HAS_SECURITY_EA;
        }
    }
    in->base.change_time = apfs_now_ns();
    return store_inode(vol, ino, in);
}

static int set_xattr(apfs_volume *vol, apfs_ino_t ino, const char *name, const void *value, size_t size,
                     uint64_t position, uint32_t flags) {
    parsed_inode in;
    int err = load_inode(vol, ino, &in);
    if (err == 0) {
        err = write_xattr(vol, ino, name, value, size, position, flags);
    }
    return err != 0 ? err : store_changed_xattr(vol, ino, &in, name, true);
}

int apfs_setxattr(apfs_volume *vol, apfs_ino_t ino, const char *name, const void *value, size_t size, uint64_t position,
                  uint32_t flags) {
    if (vol->read_only) {
        return -EROFS;
    }
    if (is_internal_xattr(name)) {
        return -EPERM;
    }
    if (position != 0 && !(flags & APFS_XATTR_PARTIAL)) {
        return -EINVAL;
    }
    if (position > k_max_file_size || size > k_max_file_size - position) {
        return -EFBIG;
    }
    int err = 0;
    do {
        err = apfs_op_begin(vol, false);
        if (err == 0) {
            err = set_xattr(vol, ino, name, value, size, position, flags);
        }
    } while (apfs_op_end(vol, &err));
    return err;
}

static int remove_xattr(apfs_volume *vol, apfs_ino_t ino, const char *name) {
    parsed_inode in;
    int err = load_inode(vol, ino, &in);
    if (err == 0) {
        err = delete_xattr(vol, ino, name);
    }
    return err != 0 ? err : store_changed_xattr(vol, ino, &in, name, false);
}

int apfs_removexattr(apfs_volume *vol, apfs_ino_t ino, const char *name) {
    if (vol->read_only) {
        return -EROFS;
    }
    if (is_internal_xattr(name)) {
        return -ENOATTR;
    }
    int err = 0;
    do {
        err = apfs_op_begin(vol, true);
        if (err == 0) {
            err = remove_xattr(vol, ino, name);
        }
    } while (apfs_op_end(vol, &err));
    return err;
}

ssize_t apfs_listxattr(apfs_volume *vol, apfs_ino_t ino, char *buf, size_t size) {
    parsed_inode in;
    int err = load_inode(vol, ino, &in);
    if (err != 0) {
        return err;
    }
    xattr_names_ctx xattrs;
    err = get_xattr_names(vol, ino, &xattrs);
    size_t total = 0;
    for (size_t i = 0; err == 0 && i < xattrs.count; i++) {
        if (is_internal_xattr(xattrs.names[i])) {
            continue;
        }
        size_t len = strlen(xattrs.names[i]) + 1u;
        if (size > 0) {
            if (len > size - total) {
                err = -ERANGE;
                break;
            }
            memcpy(buf + total, xattrs.names[i], len);
        }
        total += len;
    }
    free(xattrs.names);
    return err != 0 ? err : (ssize_t)total;
}
