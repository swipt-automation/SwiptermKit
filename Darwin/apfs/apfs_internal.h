#pragma once

#include "apfs/apfs.h"
#include "apfs/apfs_format.h"

#include <os/lock.h>
#include <stdint.h>

typedef enum {
    APFS_BTREE_OMAP = 0,
    APFS_BTREE_FSROOT = 1,
    APFS_BTREE_EXTENTREF = 2,
    APFS_BTREE_SFQ = 3,
    APFS_BTREE_SNAPMETA = 4,
} apfs_btree_kind;

enum {
    APFS_CACHE_WAYS = 8,
    APFS_BTREE_MAX_DEPTH = 8,
    // Of the memory of the host, which maps files in units of these.
    APFS_PAGE_SIZE = 16384,
    APFS_PAGE_BLOCKS = APFS_PAGE_SIZE / APFS_BLOCK_SIZE,
};

// Where in a page a block is, or APFS_ANYWHERE.
typedef uint32_t apfs_block_place;

enum : apfs_block_place { APFS_ANYWHERE = APFS_PAGE_BLOCKS };

typedef struct {
    uint64_t paddr;
    uint64_t xid;
    uint32_t dirty_pos;
    uint32_t dirty : 1;
    uint32_t valid : 1;
    uint32_t ref : 2;
    uint32_t has_cksum : 1;
    uint32_t sealed : 1;
    uint32_t pin_count : 16;
    uint32_t undo_seq;
    uint32_t overflow;
} apfs_cache_slot;

typedef struct {
    uint64_t paddr;
    uint64_t xid;
    uint8_t *page;
    bool has_cksum;
} apfs_undo_page;

typedef struct {
    apfs_undo_page *items;
    size_t len;
    size_t cap;
    uint32_t seq;
    bool active;
    bool incomplete;
} apfs_undo_log;

typedef struct {
    uint64_t paddr;
    uint32_t slot;
} apfs_cache_dirty_entry;

// Holds metadata only. What files contain is in the page cache of the host alone, which mappings of the image share.
typedef struct {
    uint8_t *pages;
    uint8_t **overflow_pages;
    apfs_cache_slot *slots;
    uint32_t *clock_hand;
    uint32_t *dirty_slots;
    apfs_cache_dirty_entry *flush_buf;
    uint32_t bucket_count;
    uint32_t slot_count;
    uint32_t dirty_count;
    uint32_t sealed_count;
    uint32_t overflow_count;
    bool read_only;
    int fd;
    os_unfair_lock bucket_locks[64];
    apfs_undo_log undo;
} apfs_cache;

typedef struct {
    uint64_t phys_block;
    uint64_t block_count;
    bool shared;
    uint32_t refcount;
} apfs_pin;

enum {
    APFS_MAX_KEPT_STREAMS = 64,
};

// What files shared in the last transaction that is durable, and only one of them still has. After a crash the others
// have it again, so it has to stay as it is.
typedef struct {
    // A bitmap for each chunk that has any.
    uint8_t **blocks;
    // Streams with any block of theirs. There are others with more than APFS_MAX_KEPT_STREAMS.
    uint64_t streams[APFS_MAX_KEPT_STREAMS];
    size_t stream_count;
} apfs_kept_blocks;

typedef struct {
    uint64_t xid;
    uint64_t paddr;
    uint64_t count;
} apfs_sfq_entry;

typedef struct {
    apfs_sfq_entry *items;
    size_t len;
    size_t cap;
} apfs_sfq_list;

typedef struct {
    uint8_t **blocks;
    uint32_t chunk_count;
    size_t entries;
} apfs_reclaim;

typedef struct {
    uint32_t chunk;
    uint32_t bit;
    uint32_t data_end;
} apfs_trim_cursor;

typedef struct {
    uint32_t chunk_count;
    uint32_t cib_count;
    uint32_t ip_block_count;
    uint32_t ip_bm_size_in_blocks;
    uint32_t ip_bm_block_count;
    uint64_t ip_bm_base;
    uint64_t ip_base;
    uint16_t ip_bm_free_head;
    uint16_t ip_bm_free_tail;
    uint64_t ip_bm_xid;
    uint16_t ip_bm_index;
    uint16_t ip_bm_free_next[APFS_IP_BM_TX_MULT];
    uint8_t *ip_bitmap;
    bool ip_bitmap_dirty;
    uint32_t ip_cursor_bit;
    uint32_t ip_free_blocks;

    uint64_t *cib_paddrs;
    bool *cib_dirty;
    uint64_t *cib_xids;
    apfs_chunk_info_t *chunks;
    uint8_t **chunk_bitmaps;
    bool *chunk_bm_dirty;
    uint64_t *chunk_bm_xids;
    bool *chunk_needs_trim;
    apfs_trim_cursor trim;
    // The blocks that file data got in the open transaction, for chunks that have any.
    uint8_t **chunk_tx_data;
    // Of the open transaction, and of the one before until that is durable.
    apfs_kept_blocks kept;
    apfs_kept_blocks kept_before;

    uint64_t total_blocks;
    uint64_t free_blocks;
    // Data allocations leave this many blocks. Half of it is for the metadata of other changes, the rest for deletions
    // and commits.
    uint64_t reserve;
    uint32_t meta_cursor_chunk;
    uint32_t meta_cursor_bit;
    uint32_t data_cursor_chunk;
    uint32_t data_cursor_bit;

    uint64_t sfq_ip_oid;
    uint64_t sfq_main_oid;
    uint16_t sfq_ip_limit;
    uint16_t sfq_main_limit;
    apfs_sfq_list sfq_ip;
    apfs_sfq_list sfq_main;
    uint64_t sfq_main_blocks;
    size_t sfq_main_committed;
    size_t sfq_tx_limit;

    apfs_pin *pins;
    size_t pin_count;
    size_t pin_cap;
} apfs_spaceman_state;

typedef struct {
    uint64_t paddr;
    uint64_t oid;
    uint32_t idx;
} apfs_btree_path_entry;

typedef struct {
    apfs_btree_kind kind;
    uint64_t root_oid;
    bool is_virtual;
    bool fixed_kv;
    bool case_insensitive;
} apfs_btree_ctx;

enum {
    APFS_OMAP_CACHE_SIZE = 4096u,
};

typedef struct {
    uint64_t oid;
    uint64_t paddr;
} apfs_omap_cache_entry;

typedef struct {
    apfs_btree_info_t info;
    bool loaded;
    bool dirty;
} apfs_btinfo_cache;

typedef struct {
    apfs_checkpoint_mapping_t *items;
    size_t len;
    size_t cap;
} apfs_mapping_list;

typedef struct {
    uint64_t paddr;
    uint64_t count;
} apfs_block_run;

typedef enum {
    APFS_SHORTAGE_NONE,
    APFS_SHORTAGE_IMAGE,
    APFS_SHORTAGE_HOST,
    APFS_SHORTAGE_CHECKPOINT,
} apfs_shortage;

// A change that is in progress, with what it takes to undo it.
typedef struct {
    bool active;
    bool uses_reserve;
    bool reclaimed;
    bool trimmed;
    apfs_shortage shortage;
    uint64_t host_blocks;

    apfs_ino_t moved_ino;
    apfs_block_run *allocs;
    size_t alloc_count;
    size_t alloc_cap;

    uint64_t next_oid;
    apfs_superblock_t vsb;
    apfs_omap_phys_t nx_omap;
    apfs_omap_phys_t vol_omap;
    uint64_t vol_paddr;
    uint64_t nx_omap_paddr;
    uint64_t vol_omap_paddr;
    apfs_btinfo_cache bt_fsroot;
    apfs_btinfo_cache bt_extref;
    apfs_btinfo_cache bt_vol_omap;
    apfs_btinfo_cache bt_nx_omap;
    bool dirty_tx;
    bool nx_omap_dirty;
    bool vol_omap_dirty;
    bool vsb_dirty;
    size_t reap_count;
    size_t sfq_len;
    uint64_t sfq_last_count;
    uint64_t sfq_blocks;
} apfs_op;

typedef struct {
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    _Atomic uint64_t bytes;
    // What the image did not get, after which nothing else can become durable.
    _Atomic int error;
    bool running;
    bool committing;
    bool paused;
    bool closing;
} apfs_writeback;

struct apfs_volume {
    int fd;
    apfs_writeback writeback;
    bool read_only;
    bool dirty_tx;
    bool case_insensitive;

    apfs_cache cache;
    apfs_spaceman_state sm;
    apfs_hooks hooks;
    void *hooks_ctx;
    uint64_t limit_blocks;
    uint64_t host_credit;

    apfs_op op;
    bool making_space;
    int error;
    apfs_reclaim reclaim;
    // That of the last transaction, which goes into the image once everything else of it is on disk.
    uint8_t superblock[APFS_BLOCK_SIZE];
    uint64_t superblock_paddr;
    uint64_t superblock_block_count;
    bool superblock_pending;
    uint64_t nx_cksum;
    uint64_t boot_block_count;
    // fsck_apfs rejects checkpoints whose block count differs from block 0.
    bool boot_stale;
    apfs_ino_t *reap;
    size_t reap_count;
    size_t reap_cap;

    apfs_nx_superblock_t nx;
    apfs_superblock_t vsb;
    apfs_omap_phys_t nx_omap;
    apfs_omap_phys_t vol_omap;
    apfs_nx_reaper_phys_t reaper;

    uint64_t committed_xid;
    uint64_t durable_xid;
    uint64_t tx_xid;
    uint64_t vol_oid;
    uint64_t vol_paddr;
    uint64_t nx_omap_paddr;
    uint64_t vol_omap_paddr;
    bool nx_omap_dirty;
    bool vol_omap_dirty;
    bool vsb_dirty;

    apfs_btinfo_cache bt_fsroot;
    apfs_btinfo_cache bt_extref;
    apfs_btinfo_cache bt_vol_omap;
    apfs_btinfo_cache bt_nx_omap;
    apfs_omap_cache_entry omap_cache[APFS_OMAP_CACHE_SIZE];
    os_unfair_lock omap_locks[16];
};

int apfs_image_read(int fd, void *buf, size_t size, uint64_t offset);
int apfs_image_write(int fd, const void *buf, size_t size, uint64_t offset);
int apfs_image_zero(int fd, uint64_t start, uint64_t end, bool may_punch);
void apfs_note_cached_write(apfs_volume *vol, size_t size);

int apfs_cache_init(apfs_cache *c, int fd, uint32_t slot_count, bool read_only);
void apfs_cache_destroy(apfs_cache *c);
int apfs_cache_get(apfs_volume *vol, uint64_t paddr, bool verify_cksum, uint8_t **out_page, uint32_t *out_slot);
void apfs_cache_release(apfs_cache *c, uint32_t slot);
int apfs_cache_alloc_begin(apfs_volume *vol, uint64_t paddr, bool zero_fill, uint8_t **out_page, uint32_t *out_slot);
void apfs_cache_begin_write(apfs_cache *c, uint32_t slot);
void apfs_cache_end_write(apfs_cache *c, uint32_t slot, bool mark_dirty, bool has_cksum, uint64_t xid);
void apfs_cache_pin(apfs_cache *c, uint32_t slot);
void apfs_cache_unpin(apfs_cache *c, uint32_t slot);
void apfs_cache_invalidate(apfs_cache *c, uint64_t paddr);
void apfs_cache_undo_begin(apfs_cache *c);
void apfs_cache_undo_end(apfs_cache *c);
int apfs_cache_undo(apfs_volume *vol);
void apfs_cache_seal(apfs_cache *c);
int apfs_cache_write_sealed(const apfs_cache *c);
void apfs_cache_release_sealed(apfs_cache *c);
size_t apfs_cache_shrink(apfs_volume *vol, uint32_t target_clean_slots);

int apfs_mapping_add(apfs_mapping_list *list, const apfs_checkpoint_mapping_t *mapping);
uint64_t apfs_mapping_find(const apfs_mapping_list *list, uint64_t oid);

uint16_t apfs_sfq_ip_node_limit(uint32_t ip_block_count);
uint16_t apfs_sfq_main_node_limit(uint64_t total_blocks);
int apfs_sm_load(apfs_volume *vol, uint64_t sm_paddr, const apfs_mapping_list *mappings);
void apfs_sm_destroy(apfs_volume *vol);
int apfs_sm_alloc_meta(apfs_volume *vol, uint64_t *out_paddr);
int apfs_sm_alloc_data(apfs_volume *vol, uint64_t wanted_blocks, apfs_block_place place, uint64_t *out_paddr,
                       uint64_t *out_count);
// Allocates the blocks from `paddr` on, or none if these are in use or end within a page.
int apfs_sm_extend_data(apfs_volume *vol, uint64_t paddr, uint64_t wanted_blocks, uint64_t *out_count);
int apfs_sm_free_main(apfs_volume *vol, uint64_t paddr, uint64_t count);
int apfs_sm_prepare_commit(apfs_volume *vol);
int apfs_sm_emit_ephemeral(apfs_volume *vol, uint32_t *io_data_idx, apfs_mapping_list *mappings);
void apfs_sm_finish_commit(apfs_volume *vol);
bool apfs_sm_checkpoint_fits(const apfs_volume *vol);
void apfs_sm_prepare_reclaim(apfs_volume *vol);
void apfs_sm_finish_reclaim(apfs_volume *vol);
void apfs_sm_undo_alloc(apfs_volume *vol, uint64_t paddr, uint64_t count);
// Notes that a stream lost its second owner, or blocks did.
void apfs_sm_keep_stream(apfs_volume *vol, uint64_t id);
int apfs_sm_keep_blocks(apfs_volume *vol, uint64_t paddr, uint64_t count);
void apfs_sm_set_durable(apfs_volume *vol);
// Whether the first of these blocks, which only the stream `id` has, can be overwritten, and how many of them are the
// same in that.
uint64_t apfs_sm_writable_run(const apfs_volume *vol, uint64_t id, uint64_t paddr, uint64_t count,
                              bool *out_is_writable);
// Whether shared mappings have the first of these blocks, and how many of them are the same in that.
uint64_t apfs_sm_mapped_run(const apfs_volume *vol, uint64_t paddr, uint64_t count, bool *out_is_mapped);
int apfs_sm_grow(apfs_volume *vol, uint64_t new_total);
bool apfs_sm_has_dirty(const apfs_volume *vol);
bool apfs_sm_is_pinned(const apfs_volume *vol, uint64_t paddr, uint64_t count);

int apfs_omap_lookup(apfs_volume *vol, uint64_t omap_tree_paddr, uint64_t oid, uint64_t max_xid, uint64_t *out_paddr,
                     uint64_t *out_xid);
int apfs_omap_set(apfs_volume *vol, uint64_t *io_omap_tree_paddr, uint64_t oid, uint64_t new_paddr, bool is_vol_omap);
int apfs_omap_del(apfs_volume *vol, uint64_t *io_omap_tree_paddr, uint64_t oid, bool is_vol_omap);

typedef int (*apfs_btree_iter_fn)(const void *key, uint16_t klen, const void *val, uint16_t vlen, void *ctx);

int apfs_btree_lookup(apfs_volume *vol, const apfs_btree_ctx *bctx, const void *key, uint16_t klen, void *val_buf,
                      uint16_t *io_vlen);
int apfs_btree_lookup_with_next(apfs_volume *vol, const apfs_btree_ctx *bctx, const void *key, uint16_t klen,
                                void *val_buf, uint16_t *io_vlen, uint64_t *out_next_jkey);
int apfs_btree_lookup_drec(apfs_volume *vol, const apfs_btree_ctx *bctx, const void *raw_key, uint16_t raw_klen,
                           uint64_t dir_ino, uint32_t hash, const char *name, size_t name_len, uint8_t *out_key,
                           uint16_t *out_klen, uint8_t *out_val, uint16_t *io_vlen);
// The record that this finds can be of another kind, and is cut off if it does not fit.
int apfs_btree_lookup_le(apfs_volume *vol, const apfs_btree_ctx *bctx, const void *key, uint16_t klen, void *out_key,
                         uint16_t *io_klen, void *val_buf, uint16_t *io_vlen);
int apfs_btree_scan(apfs_volume *vol, const apfs_btree_ctx *bctx, const void *start_key, uint16_t start_klen,
                    apfs_btree_iter_fn cb, void *ctx);
int apfs_btree_put(apfs_volume *vol, apfs_btree_ctx *bctx, const void *key, uint16_t klen, const void *val,
                   uint16_t vlen);
int apfs_btree_del(apfs_volume *vol, apfs_btree_ctx *bctx, const void *key, uint16_t klen, void *old_val,
                   uint16_t *io_old_vlen);
int apfs_btree_keycmp(const apfs_btree_ctx *bctx, const void *a, uint16_t alen, const void *b, uint16_t blen);
int apfs_btree_flush_cached_info(apfs_volume *vol);

// Runs a change as
//     do {
//         err = apfs_op_begin(vol, false);
//         if (err == 0) err = change(vol);
//     } while (apfs_op_end(vol, &err));
// which undoes it when it fails, and repeats it after making space.
int apfs_op_begin(apfs_volume *vol, bool uses_reserve);
int apfs_op_host_full(apfs_volume *vol, uint64_t blocks);
bool apfs_op_end(apfs_volume *vol, int *io_err);
// Ends a change without storing or repeating anything, and returns the error that is left.
int apfs_op_close(apfs_volume *vol, int err);
int apfs_op_add_alloc(apfs_volume *vol, uint64_t paddr, uint64_t count);
void apfs_op_destroy(apfs_volume *vol);
int apfs_reap_add(apfs_volume *vol, apfs_ino_t ino);
int apfs_failed(apfs_volume *vol, int err);
uint64_t apfs_now_ns(void);
void apfs_random_uuid(uint8_t uuid[16]);

// The contents of a file or of an extended attribute. Only the streams of files have a record of how many owners they
// have, which can be several after a clone. Those have to be unshared before a change.
typedef struct {
    uint64_t id;
    apfs_j_dstream_t info;
    uint64_t sparse_bytes;
    bool is_file;
} apfs_stream;

int apfs_stream_get_refs(apfs_volume *vol, uint64_t id, uint32_t *out);
int apfs_stream_set_refs(apfs_volume *vol, uint64_t id, uint32_t refs);
int apfs_stream_get_extents(apfs_volume *vol, uint64_t id, uint64_t start, uint64_t end, bool skip_holes,
                            apfs_extent *out, size_t max, size_t *out_count);
ssize_t apfs_stream_read(apfs_volume *vol, const apfs_stream *stream, void *buf, size_t count, uint64_t offset);
int apfs_stream_write(apfs_volume *vol, apfs_stream *stream, const void *buf, size_t count, uint64_t offset,
                      bool *out_moved);
int apfs_stream_extend(apfs_volume *vol, apfs_stream *stream, uint64_t size);
// Removes up to `max_extents` extents from the end, and leaves a size in between when there are more. Blocks behind the
// size go too.
int apfs_stream_trim(apfs_volume *vol, apfs_stream *stream, uint64_t size, uint32_t max_extents, bool *out_done);
// Makes a hole of the whole blocks from `start` on, and returns where it stopped, which is before `end` when there are
// many extents.
int apfs_stream_punch(apfs_volume *vol, apfs_stream *stream, uint64_t start, uint64_t end, uint64_t *out_end);
// Writes zeros, except to holes.
int apfs_stream_clear(apfs_volume *vol, apfs_stream *stream, uint64_t start, uint64_t end);
// Zeros what is between the end of the stream and that of its page.
int apfs_stream_clear_last_page(apfs_volume *vol, apfs_stream *stream, bool *out_moved);
int apfs_stream_align(apfs_volume *vol, apfs_stream *stream, apfs_map_request request, bool can_move, apfs_extent *out,
                      size_t capacity, apfs_map_batch *batch, bool *out_moved);
// Changes `stream` to a new one that shares the blocks of the old one, up to `size`, except for those that are mapped.
int apfs_stream_copy(apfs_volume *vol, apfs_stream *stream, uint64_t size);
// Does so if the stream has several owners.
int apfs_stream_unshare(apfs_volume *vol, apfs_stream *stream, uint64_t size);
// Takes one of its `refs` owners from a stream that others still have.
int apfs_stream_drop_ref(apfs_volume *vol, uint64_t id, uint32_t refs);

int apfs_fs_collect_orphans(apfs_volume *vol);
void apfs_fs_init_bctx(apfs_volume *vol, apfs_btree_ctx *fs_ctx, apfs_btree_ctx *ext_ctx);
