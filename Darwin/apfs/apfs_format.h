#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#define APFS_PACKED __attribute__((packed))

enum {
    APFS_NX_MAGIC = 0x4253584Eu,
    APFS_VOL_MAGIC = 0x42535041u,

    APFS_NX_EPH_MIN_BLOCK_COUNT = 8,
    APFS_NX_MAX_FILE_SYSTEMS = 100,
    APFS_NX_NUM_COUNTERS = 32,
    APFS_NX_EPH_INFO_COUNT = 4,

    APFS_NX_INCOMPAT_VERSION2 = 0x2ULL,

    APFS_OBJ_VIRTUAL = 0x00000000u,
    APFS_OBJ_EPHEMERAL = 0x80000000u,
    APFS_OBJ_PHYSICAL = 0x40000000u,
    APFS_OBJ_TYPE_MASK = 0x0000FFFFu,
    APFS_OBJ_STORAGE_MASK = 0xFFFF0000u,

    APFS_OBJECT_TYPE_NX_SUPERBLOCK = 0x00000001u,
    APFS_OBJECT_TYPE_BTREE = 0x00000002u,
    APFS_OBJECT_TYPE_BTREE_NODE = 0x00000003u,
    APFS_OBJECT_TYPE_SPACEMAN = 0x00000005u,
    APFS_OBJECT_TYPE_SPACEMAN_CAB = 0x00000006u,
    APFS_OBJECT_TYPE_SPACEMAN_CIB = 0x00000007u,
    APFS_OBJECT_TYPE_SPACEMAN_BITMAP = 0x00000008u,
    APFS_OBJECT_TYPE_SPACEMAN_FREE_QUEUE = 0x00000009u,
    APFS_OBJECT_TYPE_OMAP = 0x0000000Bu,
    APFS_OBJECT_TYPE_CHECKPOINT_MAP = 0x0000000Cu,
    APFS_OBJECT_TYPE_FS = 0x0000000Du,
    APFS_OBJECT_TYPE_FSTREE = 0x0000000Eu,
    APFS_OBJECT_TYPE_BLOCKREFTREE = 0x0000000Fu,
    APFS_OBJECT_TYPE_SNAPMETATREE = 0x00000010u,
    APFS_OBJECT_TYPE_NX_REAPER = 0x00000011u,

    APFS_CHECKPOINT_MAP_LAST = 0x00000001u,

    APFS_SM_FLAG_VERSIONED = 0x00000001u,
    APFS_SD_MAIN = 0,
    APFS_SD_TIER2 = 1,
    APFS_SD_COUNT = 2,
    APFS_SFQ_IP = 0,
    APFS_SFQ_MAIN = 1,
    APFS_SFQ_TIER2 = 2,
    APFS_SFQ_COUNT = 3,
    APFS_SM_DATAZONE_ALLOCZONE_COUNT = 8,
    APFS_SM_ALLOCZONE_INVALID_END_BOUNDARY = 0,
    APFS_SM_IP_BM_INDEX_INVALID = 0xFFFFu,
    APFS_BLOCKS_PER_CHUNK = 32768u,
    APFS_CHUNKS_PER_CIB = 126u,
    APFS_CIBS_PER_CAB = 507u,
    APFS_IP_BM_TX_MULT = 16u,
    // The bitmap of the internal pool, which has 3 blocks per chunk and chunk info block, is a single block here.
    APFS_MAX_CHUNKS = 10752u,

    APFS_NR_BHM_FLAG = 0x00000001u,

    APFS_OMAP_MANUALLY_MANAGED = 0x00000001u,

    APFS_BTNODE_ROOT = 0x0001u,
    APFS_BTNODE_LEAF = 0x0002u,
    APFS_BTNODE_FIXED_KV_SIZE = 0x0004u,
    APFS_BTOFFSET_INVALID = 0xFFFFu,

    APFS_BTREE_UINT64_KEYS = 0x00000001u,
    APFS_BTREE_SEQUENTIAL_INSERT = 0x00000002u,
    APFS_BTREE_ALLOW_GHOSTS = 0x00000004u,
    APFS_BTREE_EPHEMERAL = 0x00000008u,
    APFS_BTREE_PHYSICAL = 0x00000010u,
    APFS_BTREE_KV_NONALIGNED = 0x00000040u,

    APFS_FEATURE_HARDLINK_MAP_RECORDS = 0x02ULL,
    APFS_INCOMPAT_CASE_INSENSITIVE = 0x01ULL,
    APFS_INCOMPAT_NORMALIZATION_INSENSITIVE = 0x08ULL,
    APFS_FS_UNENCRYPTED = 0x01ULL,

    APFS_OID_NX_SUPERBLOCK = 1ULL,
    APFS_OID_MIN_CONTAINER = 1024ULL,
    APFS_ROOT_DIR_PARENT = 1ULL,
    APFS_MIN_USER_INO = 16ULL,

    APFS_TYPE_SNAP_METADATA = 1u,
    APFS_TYPE_EXTENT = 2u,
    APFS_TYPE_INODE = 3u,
    APFS_TYPE_XATTR = 4u,
    APFS_TYPE_SIBLING_LINK = 5u,
    APFS_TYPE_DSTREAM_ID = 6u,
    APFS_TYPE_CRYPTO_STATE = 7u,
    APFS_TYPE_FILE_EXTENT = 8u,
    APFS_TYPE_DIR_REC = 9u,
    APFS_TYPE_DIR_STATS = 10u,
    APFS_TYPE_SNAP_NAME = 11u,
    APFS_TYPE_SIBLING_MAP = 12u,
    APFS_TYPE_FILE_INFO = 13u,

    APFS_OBJ_ID_MASK = 0x0FFFFFFFFFFFFFFFULL,
    APFS_OBJ_TYPE_SHIFT = 60u,

    APFS_J_DREC_LEN_MASK = 0x000003FFu,
    APFS_J_DREC_HASH_MASK = 0xFFFFFC00u,
    APFS_J_DREC_HASH_SHIFT = 10u,

    APFS_J_FILE_EXTENT_LEN_MASK = 0x00FFFFFFFFFFFFFFULL,
    APFS_J_FILE_EXTENT_FLAG_SHIFT = 56u,

    APFS_PEXT_LEN_MASK = 0x0FFFFFFFFFFFFFFFULL,
    APFS_PEXT_KIND_SHIFT = 60u,
    APFS_KIND_NEW = 1u,
    APFS_KIND_UPDATE = 2u,

    APFS_INODE_HAS_RSRC_FORK = 0x00004000ULL,
    APFS_INODE_NO_RSRC_FORK = 0x00008000ULL,
    APFS_INODE_WAS_CLONED = 0x00000010ULL,
    APFS_INODE_HAS_SECURITY_EA = 0x00000040ULL,
    APFS_INODE_IS_SPARSE = 0x00000200ULL,

    APFS_DREC_EXT_TYPE_SIBLING_ID = 1u,

    APFS_INO_EXT_TYPE_SNAP_XID = 1u,
    APFS_INO_EXT_TYPE_DELTA_TREE_OID = 2u,
    APFS_INO_EXT_TYPE_DOCUMENT_ID = 3u,
    APFS_INO_EXT_TYPE_NAME = 4u,
    APFS_INO_EXT_TYPE_PREV_FSIZE = 5u,
    APFS_INO_EXT_TYPE_RESERVED_6 = 6u,
    APFS_INO_EXT_TYPE_FINDER_INFO = 7u,
    APFS_INO_EXT_TYPE_DSTREAM = 8u,
    APFS_INO_EXT_TYPE_RESERVED_9 = 9u,
    APFS_INO_EXT_TYPE_DIR_STATS_KEY = 10u,
    APFS_INO_EXT_TYPE_FS_UUID = 11u,
    APFS_INO_EXT_TYPE_RESERVED_12 = 12u,
    APFS_INO_EXT_TYPE_SPARSE_BYTES = 13u,
    APFS_INO_EXT_TYPE_RDEV = 14u,

    APFS_XF_DATA_DEPENDENT = 0x01u,
    APFS_XF_DO_NOT_COPY = 0x02u,
    APFS_XF_SYSTEM_FIELD = 0x08u,
    APFS_XF_CHILDREN_INHERIT = 0x10u,
    APFS_XF_USER_FIELD = 0x20u,

    APFS_XATTR_DATA_STREAM = 0x0001u,
    APFS_XATTR_DATA_EMBEDDED = 0x0002u,
    APFS_XATTR_FILE_SYSTEM_OWNED = 0x0004u,
    APFS_XATTR_MAX_EMBEDDED_SIZE = 3804u,

    APFS_MODIFIED_MAX = 8u,
};

typedef struct APFS_PACKED {
    uint64_t o_cksum;
    uint64_t o_oid;
    uint64_t o_xid;
    uint32_t o_type;
    uint32_t o_subtype;
} apfs_obj_phys_t;

_Static_assert(sizeof(apfs_obj_phys_t) == 32, "obj_phys_t size");

typedef struct APFS_PACKED {
    int64_t pr_start_paddr;
    uint64_t pr_block_count;
} apfs_prange_t;

typedef struct APFS_PACKED {
    apfs_obj_phys_t nx_o;
    uint32_t nx_magic;
    uint32_t nx_block_size;
    uint64_t nx_block_count;
    uint64_t nx_features;
    uint64_t nx_readonly_compatible_features;
    uint64_t nx_incompatible_features;
    uint8_t nx_uuid[16];
    uint64_t nx_next_oid;
    uint64_t nx_next_xid;
    uint32_t nx_xp_desc_blocks;
    uint32_t nx_xp_data_blocks;
    int64_t nx_xp_desc_base;
    int64_t nx_xp_data_base;
    uint32_t nx_xp_desc_next;
    uint32_t nx_xp_data_next;
    uint32_t nx_xp_desc_index;
    uint32_t nx_xp_desc_len;
    uint32_t nx_xp_data_index;
    uint32_t nx_xp_data_len;
    uint64_t nx_spaceman_oid;
    uint64_t nx_omap_oid;
    uint64_t nx_reaper_oid;
    uint32_t nx_test_type;
    uint32_t nx_max_file_systems;
    uint64_t nx_fs_oid[APFS_NX_MAX_FILE_SYSTEMS];
    uint64_t nx_counters[APFS_NX_NUM_COUNTERS];
    apfs_prange_t nx_blocked_out_prange;
    uint64_t nx_evict_mapping_tree_oid;
    uint64_t nx_flags;
    int64_t nx_efi_jumpstart;
    uint8_t nx_fusion_uuid[16];
    apfs_prange_t nx_keylocker;
    uint64_t nx_ephemeral_info[APFS_NX_EPH_INFO_COUNT];
    uint64_t nx_test_oid;
    uint64_t nx_fusion_mt_oid;
    uint64_t nx_fusion_wbc_oid;
    apfs_prange_t nx_fusion_wbc;
    uint64_t nx_newest_mounted_version;
    apfs_prange_t nx_mkb_locker;
} apfs_nx_superblock_t;

_Static_assert(offsetof(apfs_nx_superblock_t, nx_spaceman_oid) == 152, "nx_spaceman_oid offset");
_Static_assert(offsetof(apfs_nx_superblock_t, nx_fs_oid) == 184, "nx_fs_oid offset");
_Static_assert(sizeof(apfs_nx_superblock_t) == 1408, "nx_superblock_t size");

typedef struct APFS_PACKED {
    uint32_t cpm_type;
    uint32_t cpm_subtype;
    uint32_t cpm_size;
    uint32_t cpm_pad;
    uint64_t cpm_fs_oid;
    uint64_t cpm_oid;
    uint64_t cpm_paddr;
} apfs_checkpoint_mapping_t;

_Static_assert(sizeof(apfs_checkpoint_mapping_t) == 40, "checkpoint_mapping_t size");

typedef struct APFS_PACKED {
    apfs_obj_phys_t cpm_o;
    uint32_t cpm_flags;
    uint32_t cpm_count;
    apfs_checkpoint_mapping_t cpm_map[];
} apfs_checkpoint_map_phys_t;

_Static_assert(sizeof(apfs_checkpoint_map_phys_t) == 40, "checkpoint_map_phys_t header size");

typedef struct APFS_PACKED {
    uint64_t dev_block_count;
    uint64_t dev_chunk_count;
    uint32_t dev_cib_count;
    uint32_t dev_cab_count;
    uint64_t dev_free_count;
    uint32_t dev_addr_offset;
    uint32_t dev_reserved;
    uint64_t dev_reserved2;
} apfs_spaceman_device_t;

_Static_assert(sizeof(apfs_spaceman_device_t) == 48, "spaceman_device_t size");

typedef struct APFS_PACKED {
    uint64_t sfq_count;
    uint64_t sfq_tree_oid;
    uint64_t sfq_oldest_xid;
    uint16_t sfq_tree_node_limit;
    uint16_t sfq_pad16;
    uint32_t sfq_pad32;
    uint64_t sfq_reserved;
} apfs_spaceman_free_queue_t;

_Static_assert(sizeof(apfs_spaceman_free_queue_t) == 40, "spaceman_free_queue_t size");

typedef struct APFS_PACKED {
    uint64_t sbs_zone_start;
    uint64_t sbs_zone_end;
} apfs_spaceman_alloczone_boundaries_t;

typedef struct APFS_PACKED {
    apfs_spaceman_alloczone_boundaries_t saz_current_boundaries;
    apfs_spaceman_alloczone_boundaries_t saz_previous_boundaries[7];
    uint16_t saz_zone_id;
    uint16_t saz_previous_boundary_index;
    uint32_t saz_reserved;
} apfs_spaceman_alloczone_info_phys_t;

_Static_assert(sizeof(apfs_spaceman_alloczone_info_phys_t) == 136, "alloczone_info size");

typedef struct APFS_PACKED {
    apfs_spaceman_alloczone_info_phys_t sdz_allocation_zones[APFS_SD_COUNT][APFS_SM_DATAZONE_ALLOCZONE_COUNT];
} apfs_spaceman_datazone_info_phys_t;

_Static_assert(sizeof(apfs_spaceman_datazone_info_phys_t) == 2176, "datazone_info size");

typedef struct APFS_PACKED {
    apfs_obj_phys_t sm_o;
    uint32_t sm_block_size;
    uint32_t sm_blocks_per_chunk;
    uint32_t sm_chunks_per_cib;
    uint32_t sm_cibs_per_cab;
    apfs_spaceman_device_t sm_dev[APFS_SD_COUNT];
    uint32_t sm_flags;
    uint32_t sm_ip_bm_tx_multiplier;
    uint64_t sm_ip_block_count;
    uint32_t sm_ip_bm_size_in_blocks;
    uint32_t sm_ip_bm_block_count;
    int64_t sm_ip_bm_base;
    int64_t sm_ip_base;
    uint64_t sm_fs_reserve_block_count;
    uint64_t sm_fs_reserve_alloc_count;
    apfs_spaceman_free_queue_t sm_fq[APFS_SFQ_COUNT];
    uint16_t sm_ip_bm_free_head;
    uint16_t sm_ip_bm_free_tail;
    uint32_t sm_ip_bm_xid_offset;
    uint32_t sm_ip_bitmap_offset;
    uint32_t sm_ip_bm_free_next_offset;
    uint32_t sm_version;
    uint32_t sm_struct_size;
    apfs_spaceman_datazone_info_phys_t sm_datazone;
} apfs_spaceman_phys_t;

_Static_assert(offsetof(apfs_spaceman_phys_t, sm_flags) == 144, "sm_flags offset");
_Static_assert(offsetof(apfs_spaceman_phys_t, sm_fq) == 200, "sm_fq offset");
_Static_assert(offsetof(apfs_spaceman_phys_t, sm_ip_bm_free_head) == 320, "sm_ip_bm_free_head offset");
_Static_assert(sizeof(apfs_spaceman_phys_t) == 2520, "spaceman_phys_t size");

typedef struct APFS_PACKED {
    uint64_t ci_xid;
    uint64_t ci_addr;
    uint32_t ci_block_count;
    uint32_t ci_free_count;
    uint64_t ci_bitmap_addr;
} apfs_chunk_info_t;

_Static_assert(sizeof(apfs_chunk_info_t) == 32, "chunk_info_t size");

typedef struct APFS_PACKED {
    apfs_obj_phys_t cib_o;
    uint32_t cib_index;
    uint32_t cib_chunk_info_count;
    apfs_chunk_info_t cib_chunk_info[];
} apfs_chunk_info_block_t;

_Static_assert(sizeof(apfs_chunk_info_block_t) == 40, "cib header size");

typedef struct APFS_PACKED {
    apfs_obj_phys_t cab_o;
    uint32_t cab_index;
    uint32_t cab_cib_count;
    uint64_t cab_cib_addr[];
} apfs_cib_addr_block_t;

typedef struct APFS_PACKED {
    uint64_t sfqk_xid;
    int64_t sfqk_paddr;
} apfs_sfq_key_t;

_Static_assert(sizeof(apfs_sfq_key_t) == 16, "sfq_key size");

typedef struct APFS_PACKED {
    apfs_obj_phys_t nr_o;
    uint64_t nr_next_reap_id;
    uint64_t nr_completed_id;
    uint64_t nr_head;
    uint64_t nr_tail;
    uint32_t nr_flags;
    uint32_t nr_rlcount;
    uint32_t nr_type;
    uint32_t nr_size;
    uint64_t nr_fs_oid;
    uint64_t nr_oid;
    uint64_t nr_xid;
    uint32_t nr_nrle_flags;
    uint32_t nr_state_buffer_size;
} apfs_nx_reaper_phys_t;

_Static_assert(sizeof(apfs_nx_reaper_phys_t) == 112, "nx_reaper_phys_t size");

typedef struct APFS_PACKED {
    apfs_obj_phys_t om_o;
    uint32_t om_flags;
    uint32_t om_snap_count;
    uint32_t om_tree_type;
    uint32_t om_snapshot_tree_type;
    uint64_t om_tree_oid;
    uint64_t om_snapshot_tree_oid;
    uint64_t om_most_recent_snap;
    uint64_t om_pending_revert_min;
    uint64_t om_pending_revert_max;
} apfs_omap_phys_t;

_Static_assert(sizeof(apfs_omap_phys_t) == 88, "omap_phys_t size");

typedef struct APFS_PACKED {
    uint64_t ok_oid;
    uint64_t ok_xid;
} apfs_omap_key_t;

typedef struct APFS_PACKED {
    uint32_t ov_flags;
    uint32_t ov_size;
    int64_t ov_paddr;
} apfs_omap_val_t;

_Static_assert(sizeof(apfs_omap_key_t) == 16 && sizeof(apfs_omap_val_t) == 16, "omap kv size");

typedef struct APFS_PACKED {
    uint16_t off;
    uint16_t len;
} apfs_nloc_t;

typedef struct APFS_PACKED {
    apfs_nloc_t k;
    apfs_nloc_t v;
} apfs_kvloc_t;

typedef struct APFS_PACKED {
    uint16_t k;
    uint16_t v;
} apfs_kvoff_t;

typedef struct APFS_PACKED {
    apfs_obj_phys_t btn_o;
    uint16_t btn_flags;
    uint16_t btn_level;
    uint32_t btn_nkeys;
    apfs_nloc_t btn_table_space;
    apfs_nloc_t btn_free_space;
    apfs_nloc_t btn_key_free_list;
    apfs_nloc_t btn_val_free_list;
    uint8_t btn_data[];
} apfs_btree_node_phys_t;

_Static_assert(sizeof(apfs_btree_node_phys_t) == 56, "btree_node_phys_t size");

typedef struct APFS_PACKED {
    uint32_t bt_flags;
    uint32_t bt_node_size;
    uint32_t bt_key_size;
    uint32_t bt_val_size;
} apfs_btree_info_fixed_t;

typedef struct APFS_PACKED {
    apfs_btree_info_fixed_t bt_fixed;
    uint32_t bt_longest_key;
    uint32_t bt_longest_val;
    uint64_t bt_key_count;
    uint64_t bt_node_count;
} apfs_btree_info_t;

_Static_assert(sizeof(apfs_btree_info_t) == 40, "btree_info_t size");

typedef struct APFS_PACKED {
    uint16_t major_version;
    uint16_t minor_version;
    uint32_t cpflags;
    uint32_t persistent_class;
    uint32_t key_os_version;
    uint16_t key_revision;
    uint16_t unused;
} apfs_wrapped_meta_crypto_state_t;

_Static_assert(sizeof(apfs_wrapped_meta_crypto_state_t) == 20, "meta_crypto size");

typedef struct APFS_PACKED {
    uint8_t id[32];
    uint64_t timestamp;
    uint64_t last_xid;
} apfs_modified_by_t;

_Static_assert(sizeof(apfs_modified_by_t) == 48, "modified_by size");

typedef struct APFS_PACKED {
    apfs_obj_phys_t apfs_o;
    uint32_t apfs_magic;
    uint32_t apfs_fs_index;
    uint64_t apfs_features;
    uint64_t apfs_readonly_compatible_features;
    uint64_t apfs_incompatible_features;
    uint64_t apfs_unmount_time;
    uint64_t apfs_fs_reserve_block_count;
    uint64_t apfs_fs_quota_block_count;
    uint64_t apfs_fs_alloc_count;
    apfs_wrapped_meta_crypto_state_t apfs_meta_crypto;
    uint32_t apfs_root_tree_type;
    uint32_t apfs_extentref_tree_type;
    uint32_t apfs_snap_meta_tree_type;
    uint64_t apfs_omap_oid;
    uint64_t apfs_root_tree_oid;
    uint64_t apfs_extentref_tree_oid;
    uint64_t apfs_snap_meta_tree_oid;
    uint64_t apfs_revert_to_xid;
    uint64_t apfs_revert_to_sblock_oid;
    uint64_t apfs_next_obj_id;
    uint64_t apfs_num_files;
    uint64_t apfs_num_dirs;
    uint64_t apfs_num_symlinks;
    uint64_t apfs_num_other_fsobjects;
    uint64_t apfs_num_snapshots;
    uint64_t apfs_total_blocks_alloced;
    uint64_t apfs_total_blocks_freed;
    uint8_t apfs_vol_uuid[16];
    uint64_t apfs_last_mod_time;
    uint64_t apfs_fs_flags;
    apfs_modified_by_t apfs_formatted_by;
    apfs_modified_by_t apfs_modified_by[APFS_MODIFIED_MAX];
    uint8_t apfs_volname[256];
    uint32_t apfs_next_doc_id;
    uint16_t apfs_role;
    uint16_t reserved;
    uint64_t apfs_root_to_xid;
    uint64_t apfs_er_state_oid;
    uint64_t apfs_cloneinfo_id_epoch;
    uint64_t apfs_cloneinfo_xid;
    uint64_t apfs_snap_meta_ext_oid;
    uint8_t apfs_volume_group_id[16];
    uint64_t apfs_integrity_meta_oid;
    uint64_t apfs_fext_tree_oid;
    uint32_t apfs_fext_tree_type;
    uint32_t reserved_type;
    uint64_t reserved_oid;
} apfs_superblock_t;

_Static_assert(offsetof(apfs_superblock_t, apfs_omap_oid) == 128, "apfs_omap_oid offset");
_Static_assert(offsetof(apfs_superblock_t, apfs_next_obj_id) == 176, "apfs_next_obj_id offset");
_Static_assert(offsetof(apfs_superblock_t, apfs_fs_flags) == 264, "apfs_fs_flags offset");
_Static_assert(offsetof(apfs_superblock_t, apfs_volname) == 704, "apfs_volname offset");

typedef struct APFS_PACKED {
    uint64_t obj_id_and_type;
} apfs_j_key_t;

typedef struct APFS_PACKED {
    uint16_t xf_num_exts;
    uint16_t xf_used_data;
    uint8_t xf_data[];
} apfs_xf_blob_t;

typedef struct APFS_PACKED {
    uint8_t x_type;
    uint8_t x_flags;
    uint16_t x_size;
} apfs_x_field_t;

typedef struct APFS_PACKED {
    uint64_t size;
    uint64_t alloced_size;
    uint64_t default_crypto_id;
    uint64_t total_bytes_written;
    uint64_t total_bytes_read;
} apfs_j_dstream_t;

_Static_assert(sizeof(apfs_j_dstream_t) == 40, "j_dstream_t size");

typedef struct APFS_PACKED {
    uint64_t parent_id;
    uint64_t private_id;
    uint64_t create_time;
    uint64_t mod_time;
    uint64_t change_time;
    uint64_t access_time;
    uint64_t internal_flags;

    union {
        int32_t nchildren;
        int32_t nlink;
    };

    uint32_t default_protection_class;
    uint32_t write_generation_counter;
    uint32_t bsd_flags;
    uint32_t owner;
    uint32_t group;
    uint16_t mode;
    uint16_t pad1;
    uint64_t uncompressed_size;
} apfs_j_inode_val_t;

_Static_assert(sizeof(apfs_j_inode_val_t) == 92, "j_inode_val_t size");

typedef struct APFS_PACKED {
    apfs_j_key_t hdr;
    uint32_t name_len_and_hash;
    uint8_t name[];
} apfs_j_drec_hashed_key_t;

typedef struct APFS_PACKED {
    uint64_t file_id;
    uint64_t date_added;
    uint16_t flags;
    uint8_t xfields[];
} apfs_j_drec_val_t;

_Static_assert(sizeof(apfs_j_drec_val_t) == 18, "j_drec_val_t size");

typedef struct APFS_PACKED {
    apfs_j_key_t hdr;
    uint64_t logical_addr;
} apfs_j_file_extent_key_t;

typedef struct APFS_PACKED {
    uint64_t len_and_flags;
    uint64_t phys_block_num;
    uint64_t crypto_id;
} apfs_j_file_extent_val_t;

_Static_assert(sizeof(apfs_j_file_extent_val_t) == 24, "j_file_extent_val_t size");

typedef struct APFS_PACKED {
    uint32_t refcnt;
} apfs_j_dstream_id_val_t;

typedef struct APFS_PACKED {
    uint64_t len_and_kind;
    uint64_t owning_obj_id;
    int32_t refcnt;
} apfs_j_phys_ext_val_t;

_Static_assert(sizeof(apfs_j_phys_ext_val_t) == 20, "j_phys_ext_val_t size");

typedef struct APFS_PACKED {
    apfs_j_key_t hdr;
    uint64_t sibling_id;
} apfs_j_sibling_key_t;

typedef struct APFS_PACKED {
    uint64_t parent_id;
    uint16_t name_len;
    uint8_t name[];
} apfs_j_sibling_val_t;

typedef struct APFS_PACKED {
    uint64_t file_id;
} apfs_j_sibling_map_val_t;

typedef struct APFS_PACKED {
    apfs_j_key_t hdr;
    uint16_t name_len;
    uint8_t name[];
} apfs_j_xattr_key_t;

typedef struct APFS_PACKED {
    uint16_t flags;
    uint16_t xdata_len;
    uint8_t xdata[];
} apfs_j_xattr_val_t;

typedef struct APFS_PACKED {
    uint64_t xattr_obj_id;
    apfs_j_dstream_t dstream;
} apfs_j_xattr_dstream_t;

_Static_assert(sizeof(apfs_j_xattr_dstream_t) == 48, "j_xattr_dstream_t size");

static inline uint64_t apfs_make_jkey(uint64_t oid, uint32_t jtype) {
    return (oid & APFS_OBJ_ID_MASK) | ((uint64_t)jtype << APFS_OBJ_TYPE_SHIFT);
}

static inline uint64_t apfs_jkey_oid(uint64_t v) {
    return v & APFS_OBJ_ID_MASK;
}

static inline uint32_t apfs_jkey_type(uint64_t v) {
    return (uint32_t)(v >> APFS_OBJ_TYPE_SHIFT);
}

static inline uint64_t apfs_fletcher_mod(uint64_t x) {
    x = (x & 0xFFFFFFFFULL) + (x >> 32);
    x = (x & 0xFFFFFFFFULL) + (x >> 32);
    return x == 0xFFFFFFFFULL ? 0ULL : x;
}

static inline void apfs_fletcher64_accum(const uint32_t *words, size_t count, uint64_t *out_s1, uint64_t *out_s2) {
    uint64_t sum1 = 0;
    uint64_t sum2 = 0;
    size_t i = 2;
#if defined(__ARM_NEON)
    if (count >= 8u) {
        sum1 += words[2];
        sum2 += sum1;
        sum1 += words[3];
        sum2 += sum1;
        i = 4;
        while (i + 4u <= count) {
            size_t groups = (count - i) / 4u;
            if (groups > 256u) {
                groups = 256u;
            }
            uint64x2_t vs1_lo = vdupq_n_u64(0);
            uint64x2_t vs1_hi = vdupq_n_u64(0);
            uint64x2_t vs2_lo = vdupq_n_u64(0);
            uint64x2_t vs2_hi = vdupq_n_u64(0);
            for (size_t g = 0; g < groups; g++, i += 4u) {
                uint32x4_t w = vld1q_u32(words + i);
                vs1_lo = vaddw_u32(vs1_lo, vget_low_u32(w));
                vs1_hi = vaddw_high_u32(vs1_hi, w);
                vs2_lo = vaddq_u64(vs2_lo, vs1_lo);
                vs2_hi = vaddq_u64(vs2_hi, vs1_hi);
            }
            uint64_t s1_0 = vgetq_lane_u64(vs1_lo, 0);
            uint64_t s1_1 = vgetq_lane_u64(vs1_lo, 1);
            uint64_t s1_2 = vgetq_lane_u64(vs1_hi, 0);
            uint64_t s1_3 = vgetq_lane_u64(vs1_hi, 1);
            uint64_t s2_all = vgetq_lane_u64(vs2_lo, 0) + vgetq_lane_u64(vs2_lo, 1) + vgetq_lane_u64(vs2_hi, 0) +
                              vgetq_lane_u64(vs2_hi, 1);
            sum2 += 4u * (uint64_t)groups * sum1 + 4u * s2_all - (s1_1 + 2u * s1_2 + 3u * s1_3);
            sum1 += s1_0 + s1_1 + s1_2 + s1_3;
            sum1 = apfs_fletcher_mod(sum1);
            sum2 = apfs_fletcher_mod(sum2);
        }
    }
#endif
    for (; i < count; i++) {
        sum1 += words[i];
        sum2 += sum1;
        if ((i & 1023u) == 1023u) {
            sum1 = apfs_fletcher_mod(sum1);
            sum2 = apfs_fletcher_mod(sum2);
        }
    }
    *out_s1 = apfs_fletcher_mod(sum1);
    *out_s2 = apfs_fletcher_mod(sum2);
}

static inline uint64_t apfs_fletcher64(const void *block, size_t size) {
    uint64_t sum1 = 0;
    uint64_t sum2 = 0;
    apfs_fletcher64_accum((const uint32_t *)block, size / 4u, &sum1, &sum2);
    uint64_t c1 = 0xFFFFFFFFULL - apfs_fletcher_mod(sum1 + sum2);
    uint64_t c2 = 0xFFFFFFFFULL - apfs_fletcher_mod(sum1 + c1);
    return (c2 << 32) | c1;
}

static inline bool apfs_fletcher64_verify(const void *block, size_t size) {
    const uint32_t *words = (const uint32_t *)block;
    if (words[0] == 0 && words[1] == 0) {
        return false;
    }
    uint64_t sum1 = 0;
    uint64_t sum2 = 0;
    apfs_fletcher64_accum(words, size / 4u, &sum1, &sum2);
    sum1 = apfs_fletcher_mod(sum1 + words[0]);
    sum2 = apfs_fletcher_mod(sum2 + sum1);
    sum1 = apfs_fletcher_mod(sum1 + words[1]);
    sum2 = apfs_fletcher_mod(sum2 + sum1);
    return sum1 == 0 && sum2 == 0;
}
