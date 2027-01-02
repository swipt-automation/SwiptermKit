// The files of the image that the app has open. What programs have not told the app about yet goes there first when an
// operation depends on it.
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/kernel.h"
#include "runner/system/users.h"
#include "shared/allocation.h"
#include "shared/credentials.h"
#include "shared/descriptors.h"
#include "shared/fs_client.h"
#include "shared/gate.h"
#include "shared/volume.h"
#include "shared/wait.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/acl.h>
#include <sys/clonefile.h>
#include <sys/kauth.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

static int finish(int error) {
    if (error != 0) {
        errno = -error;
        return -1;
    }
    return 0;
}

static ssize_t finish_size(ssize_t length) {
    if (length < 0) {
        errno = -(int)length;
        return -1;
    }
    return length;
}

static fs_client *client_of(const darwin_node *node) {
    return node->mount->options.image;
}

// MARK: - Mounts and lookup

static int image_attach(darwin_mount *mount, char **) {
    if ((mount->options.image = fs_client_of(mount->options.image_device)) == nullptr) {
        return ENOMEM;
    }
    mount->fd = -1;
    mount->leaf = ".";
    mount->directory = true;
    return 0;
}

static int read_lookup(void *client, apfs_ino_t dir, const char *name, size_t length, apfs_ino_t *ino, uint8_t *type,
                       apfs_stat *stat) {
    return fs_client_lookup(client, dir, name, length, ino, type, stat);
}

static int read_getattr(void *client, apfs_ino_t ino, apfs_stat *stat) {
    return fs_client_getattr(client, ino, stat);
}

static int image_find(darwin_node *node, darwin_walk *walk) {
    static const darwin_image_reader reader = {.lookup = read_lookup, .getattr = read_getattr};
    return darwin_image_find(node, walk, &reader);
}

static int image_path_of_inode(const darwin_mounts *mounts, const darwin_mount *mount, uint64_t inode,
                               char guest[DARWIN_PATH_MAX]) {
    return finish(darwin_vfd_inode_path(mounts, mount->options.image, inode, guest));
}

static int image_statfs(const darwin_mount *mount, struct statfs *info) {
    apfs_statfs_info volume = {};
    if (finish(fs_client_statfs(mount->options.image, &volume)) != 0) {
        return -1;
    }
    *info = (struct statfs){
        .f_bsize = volume.block_size,
        .f_iosize = 65536,
        .f_blocks = volume.total_blocks,
        .f_bfree = volume.free_blocks,
        .f_bavail = volume.free_blocks,
        .f_files = volume.num_files + volume.num_dirs + volume.num_symlinks + volume.num_other + volume.free_blocks,
        .f_ffree = volume.free_blocks,
        .f_flags = MNT_LOCAL | MNT_DOVOLFS,
    };
    strlcpy(info->f_fstypename, "apfs", sizeof(info->f_fstypename));
    return 0;
}

// MARK: - Attributes

static int image_stat(const darwin_node *node, int fd, struct stat *info) {
    // A pipe has a descriptor of the host.
    if (fd >= 0 && darwin_vfd_is_virtual(fd)) {
        return finish(darwin_vfd_fstat(fd, info));
    }
    *info = node->host;
    return 0;
}

static int change(const darwin_node *node, uint32_t mask, const apfs_stat *stat) {
    return mask == 0 ? 0 : finish(fs_client_setattr(client_of(node), node->ino, mask, stat, nullptr));
}

static int image_set_attr(const darwin_node *node, int, const darwin_attr *attr) {
    apfs_stat stat = {.mode = (uint16_t)attr->mode, .uid = attr->uid, .gid = attr->gid};
    return change(node,
                  APFS_SETATTR_MODE | (attr->uid == node->host.st_uid ? 0 : APFS_SETATTR_UID) |
                      (attr->gid == node->host.st_gid ? 0 : APFS_SETATTR_GID),
                  &stat);
}

static int image_set_times(const darwin_node *node, int, const struct timespec times[2]) {
    apfs_stat stat = {};
    uint32_t mask = darwin_image_times(times, &stat);
    return change(node, mask, &stat);
}

// Programs take success for a sign that they can write com.apple.decmpfs instead of data.
static bool check_flags(uint32_t flags) {
    if ((flags & UF_COMPRESSED) != 0) {
        errno = EINVAL;
        return false;
    }
    return true;
}

static int image_set_flags(const darwin_node *node, int, uint32_t flags) {
    return check_flags(flags)
               ? change(node, APFS_SETATTR_BSD_FLAGS, &(apfs_stat){.bsd_flags = flags & ~(uint32_t)SF_DATALESS})
               : -1;
}

typedef struct {
    uint8_t *buffer;
    size_t capacity;
    size_t size;
} attribute_writer;

static size_t write_attribute(attribute_writer *writer, const void *value, size_t size) {
    size_t offset = writer->size;
    if (offset + size <= writer->capacity) {
        memcpy(writer->buffer + offset, value, size);
    }
    writer->size += size;
    return offset;
}

#define WRITE(writer, type, ...) write_attribute(writer, &(type){__VA_ARGS__}, sizeof(type))

static void write_blob(attribute_writer *writer, size_t reference, const void *data, size_t length) {
    attrreference_t value = {
        .attr_dataoffset = (int32_t)(writer->size - reference),
        .attr_length = (uint32_t)length,
    };
    if (reference + sizeof(value) <= writer->capacity) {
        memcpy(writer->buffer + reference, &value, sizeof(value));
    }
    if (length > 0) {
        write_attribute(writer, data, length);
        writer->size = (writer->size + 3) & ~(size_t)3;
    }
}

static void write_string(attribute_writer *writer, size_t reference, const char *string) {
    write_blob(writer, reference, string, strlen(string) + 1);
}

static fsobj_type_t object_type(mode_t mode) {
    static const fsobj_type_t types[] = {
        [DT_REG] = 1, [DT_DIR] = 2, [DT_BLK] = 3, [DT_CHR] = 4, [DT_LNK] = 5, [DT_SOCK] = 6, [DT_FIFO] = 7,
    };
    unsigned type = IFTODT(mode);
    return type < sizeof(types) / sizeof(types[0]) ? types[type] : 0;
}

static uint32_t user_access(const darwin_attr *attr) {
    uint32_t access = 0;
    for (int mode = X_OK; mode <= R_OK; mode <<= 1) {
        access |= darwin_cred_permits(darwin_cred_current(), attr, mode, true) ? (uint32_t)mode : 0;
    }
    return access;
}

static const attrgroup_t common_attributes =
    ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_DEVID | ATTR_CMN_FSID | ATTR_CMN_OBJTYPE | ATTR_CMN_OBJTAG |
    ATTR_CMN_OBJID | ATTR_CMN_OBJPERMANENTID | ATTR_CMN_PAROBJID | ATTR_CMN_SCRIPT | ATTR_CMN_CRTIME |
    ATTR_CMN_MODTIME | ATTR_CMN_CHGTIME | ATTR_CMN_ACCTIME | ATTR_CMN_BKUPTIME | ATTR_CMN_FNDRINFO | ATTR_CMN_OWNERID |
    ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS | ATTR_CMN_GEN_COUNT | ATTR_CMN_USERACCESS |
    ATTR_CMN_EXTENDED_SECURITY | ATTR_CMN_UUID | ATTR_CMN_GRPUUID | ATTR_CMN_FILEID | ATTR_CMN_PARENTID |
    ATTR_CMN_FULLPATH | ATTR_CMN_ADDEDTIME | ATTR_CMN_DATA_PROTECT_FLAGS;
// With FSOPT_ATTR_CMN_EXTENDED, which also gives those of a fork this meaning.
static const attrgroup_t extended_attributes = ATTR_CMN_DOCUMENT_ID;
static const attrgroup_t more_attributes = ATTR_CMNEXT_RELPATH | ATTR_CMNEXT_PRIVATESIZE | ATTR_CMNEXT_LINKID |
                                           ATTR_CMNEXT_NOFIRMLINKPATH | ATTR_CMNEXT_REALDEVID | ATTR_CMNEXT_REALFSID |
                                           ATTR_CMNEXT_CLONEID | ATTR_CMNEXT_EXT_FLAGS;
static const attrgroup_t directory_attributes = ATTR_DIR_LINKCOUNT | ATTR_DIR_ENTRYCOUNT | ATTR_DIR_MOUNTSTATUS |
                                                ATTR_DIR_ALLOCSIZE | ATTR_DIR_IOBLOCKSIZE | ATTR_DIR_DATALENGTH;
static const attrgroup_t file_attributes = ATTR_FILE_LINKCOUNT | ATTR_FILE_TOTALSIZE | ATTR_FILE_ALLOCSIZE |
                                           ATTR_FILE_IOBLOCKSIZE | ATTR_FILE_DEVTYPE | ATTR_FILE_DATALENGTH |
                                           ATTR_FILE_DATAALLOCSIZE | ATTR_FILE_RSRCLENGTH | ATTR_FILE_RSRCALLOCSIZE;
static const attrgroup_t volume_attributes =
    ATTR_VOL_INFO | ATTR_VOL_FSTYPE | ATTR_VOL_SIGNATURE | ATTR_VOL_SIZE | ATTR_VOL_SPACEFREE | ATTR_VOL_SPACEAVAIL |
    ATTR_VOL_MINALLOCATION | ATTR_VOL_ALLOCATIONCLUMP | ATTR_VOL_IOBLOCKSIZE | ATTR_VOL_OBJCOUNT | ATTR_VOL_FILECOUNT |
    ATTR_VOL_DIRCOUNT | ATTR_VOL_MAXOBJCOUNT | ATTR_VOL_MOUNTPOINT | ATTR_VOL_NAME | ATTR_VOL_MOUNTFLAGS |
    ATTR_VOL_MOUNTEDDEVICE | ATTR_VOL_ENCODINGSUSED | ATTR_VOL_CAPABILITIES | ATTR_VOL_UUID | ATTR_VOL_SPACEUSED |
    ATTR_VOL_ATTRIBUTES;

static int write_volume_attributes(attribute_writer *writer, const darwin_node *node, const char *volume_name,
                                   attrgroup_t present) {
    static const uint32_t formats = VOL_CAP_FMT_PERSISTENTOBJECTIDS | VOL_CAP_FMT_SYMBOLICLINKS |
                                    VOL_CAP_FMT_HARDLINKS | VOL_CAP_FMT_JOURNAL | VOL_CAP_FMT_JOURNAL_ACTIVE |
                                    VOL_CAP_FMT_SPARSE_FILES | VOL_CAP_FMT_ZERO_RUNS | VOL_CAP_FMT_CASE_PRESERVING |
                                    VOL_CAP_FMT_FAST_STATFS | VOL_CAP_FMT_2TB_FILESIZE | VOL_CAP_FMT_HIDDEN_FILES |
                                    VOL_CAP_FMT_PATH_FROM_ID | VOL_CAP_FMT_64BIT_OBJECT_IDS;
    static const uint32_t interfaces = VOL_CAP_INT_ATTRLIST | VOL_CAP_INT_ADVLOCK | VOL_CAP_INT_FLOCK |
                                       VOL_CAP_INT_USERACCESS | VOL_CAP_INT_EXTENDED_SECURITY |
                                       VOL_CAP_INT_EXTENDED_ATTR | VOL_CAP_INT_CLONE | VOL_CAP_INT_RENAME_SWAP |
                                       VOL_CAP_INT_RENAME_EXCL;
    apfs_statfs_info counts = {};
    struct statfs info;
    if (finish(fs_client_statfs(client_of(node), &counts)) != 0 || darwin_node_statfs(node, &info) != 0) {
        return -1;
    }
    size_t point = 0, name = 0, device = 0;
    for (attrgroup_t bit = 1; bit != ATTR_VOL_INFO; bit <<= 1) {
        switch (present & bit) {
        case ATTR_VOL_FSTYPE:
            WRITE(writer, uint32_t, 0x1a); // What APFS reports.
            break;
        case ATTR_VOL_SIGNATURE:
            WRITE(writer, uint32_t, 0x4244);
            break;
        case ATTR_VOL_SIZE:
            WRITE(writer, off_t, (off_t)(info.f_blocks * info.f_bsize));
            break;
        case ATTR_VOL_SPACEFREE:
            WRITE(writer, off_t, (off_t)(info.f_bfree * info.f_bsize));
            break;
        case ATTR_VOL_SPACEAVAIL:
            WRITE(writer, off_t, (off_t)(info.f_bavail * info.f_bsize));
            break;
        case ATTR_VOL_SPACEUSED:
            WRITE(writer, off_t, (off_t)(counts.used_blocks * counts.block_size));
            break;
        case ATTR_VOL_MINALLOCATION:
        case ATTR_VOL_ALLOCATIONCLUMP:
            WRITE(writer, off_t, counts.block_size);
            break;
        case ATTR_VOL_IOBLOCKSIZE:
            WRITE(writer, uint32_t, (uint32_t)info.f_iosize);
            break;
        case ATTR_VOL_OBJCOUNT:
            WRITE(writer, uint32_t,
                  (uint32_t)(counts.num_files + counts.num_dirs + counts.num_symlinks + counts.num_other));
            break;
        case ATTR_VOL_FILECOUNT:
            WRITE(writer, uint32_t, (uint32_t)counts.num_files);
            break;
        case ATTR_VOL_DIRCOUNT:
            WRITE(writer, uint32_t, (uint32_t)counts.num_dirs);
            break;
        case ATTR_VOL_MAXOBJCOUNT:
            WRITE(writer, uint32_t, UINT32_MAX);
            break;
        case ATTR_VOL_MOUNTPOINT:
            point = WRITE(writer, attrreference_t, 0);
            break;
        case ATTR_VOL_NAME:
            name = WRITE(writer, attrreference_t, 0);
            break;
        case ATTR_VOL_MOUNTFLAGS:
            WRITE(writer, uint32_t, info.f_flags);
            break;
        case ATTR_VOL_MOUNTEDDEVICE:
            device = WRITE(writer, attrreference_t, 0);
            break;
        case ATTR_VOL_ENCODINGSUSED:
            WRITE(writer, uint64_t, UINT64_MAX);
            break;
        case ATTR_VOL_CAPABILITIES:
            WRITE(writer, vol_capabilities_attr_t,
                  .capabilities = {formats |
                                       (fs_client_case_insensitive(client_of(node)) ? 0 : VOL_CAP_FMT_CASE_SENSITIVE),
                                   interfaces},
                  .valid = {0x07ffffff, 0x01ffffff}); // All that are known.
            break;
        case ATTR_VOL_UUID:
            write_attribute(writer, counts.uuid, sizeof(counts.uuid));
            break;
        case ATTR_VOL_ATTRIBUTES: {
            attribute_set_t supported = {
                .commonattr = common_attributes,
                .volattr = volume_attributes,
                .dirattr = directory_attributes,
                .fileattr = file_attributes,
            };
            WRITE(writer, vol_attributes_attr_t, supported, supported);
            break;
        }
        }
    }
    if (point != 0) {
        write_string(writer, point, info.f_mntonname);
    }
    if (name != 0) {
        write_string(writer, name, volume_name);
    }
    if (device != 0) {
        write_string(writer, device, info.f_mntfromname);
    }
    return 0;
}

static darwin_identity *identities;
static size_t identity_count;

void darwin_identities_set(darwin_identity *entries, size_t count) {
    os_unfair_lock_lock(&darwin_kernel_locks.exec);
    darwin_identity *previous = identities;
    identities = entries;
    identity_count = count;
    os_unfair_lock_unlock(&darwin_kernel_locks.exec);
    runtime_free(previous);
}
DARWIN_ENTRY(darwin_identities_set)

void darwin_identity_uuid(bool group, id_t id, uuid_t uuid) {
    static const uint8_t prefixes[2][12] = {
        {0xFF, 0xFF, 0xEE, 0xEE, 0xDD, 0xDD, 0xCC, 0xCC, 0xBB, 0xBB, 0xAA, 0xAA},
        {0xAB, 0xCD, 0xEF, 0xAB, 0xCD, 0xEF, 0xAB, 0xCD, 0xEF, 0xAB, 0xCD, 0xEF},
    };

    memcpy(uuid, prefixes[group], sizeof(prefixes[group]));
    uint32_t number = htonl(id);
    memcpy(uuid + sizeof(prefixes[group]), &number, sizeof(number));
}
DARWIN_ENTRY(darwin_identity_uuid)

static void find_uuid(bool group, id_t id, uuid_t uuid) {
    darwin_identity_uuid(group, id, uuid);
    os_unfair_lock_lock(&darwin_kernel_locks.exec);
    for (size_t index = 0; index < identity_count; ++index) {
        const darwin_identity *identity = &identities[index];
        if (identity->group == group && identity->id == id) {
            memcpy(uuid, identity->uuid, sizeof(uuid_t));
            break;
        }
    }
    os_unfair_lock_unlock(&darwin_kernel_locks.exec);
}

static int image_get_attributes(const darwin_node *node, int, struct attrlist *list, void *buffer, size_t size,
                                uint32_t options) {
    bool extended = (options & FSOPT_ATTR_CMN_EXTENDED) != 0;
    bool returning = (list->commonattr & ATTR_CMN_RETURNED_ATTRS) != 0;
    // Without the set of those that are there, the caller could not tell where the others are.
    if (list->bitmapcount != ATTR_BIT_MAP_COUNT ||
        (list->volattr != 0 && (list->dirattr | list->fileattr | list->forkattr) != 0) ||
        (list->forkattr != 0 && !extended) || ((options & FSOPT_PACK_INVAL_ATTRS) != 0 && !returning) ||
        (!returning && ((list->commonattr & ~(common_attributes | (extended ? extended_attributes : 0))) != 0 ||
                        (list->volattr & ~(volume_attributes)) != 0 || (list->dirattr & ~directory_attributes) != 0 ||
                        (list->fileattr & ~file_attributes) != 0 || (list->forkattr & ~more_attributes) != 0))) {
        errno = EINVAL;
        return -1;
    }
    // Those of a volume come with the common ones of its root.
    bool of_volume = list->volattr != 0;
    const char *slash = strrchr(node->mount->volume->guest, '/');
    const char *file_name = !of_volume                             ? darwin_node_name(node)
                            : slash == nullptr || slash[1] == '\0' ? "/"
                                                                   : slash + 1;
    apfs_stat stat = {};
    if (finish(fs_client_getattr(client_of(node), of_volume ? APFS_ROOT_INO : node->ino, &stat)) != 0) {
        return -1;
    }
    struct stat info;
    darwin_image_stat(&stat, node->mount->device, &info);
    attribute_set_t present = {
        .commonattr = list->commonattr & (common_attributes | (extended ? extended_attributes : 0)),
        .volattr = list->volattr & volume_attributes,
        .dirattr = !of_volume && S_ISDIR(info.st_mode) ? list->dirattr & directory_attributes : 0,
        .fileattr = of_volume || S_ISDIR(info.st_mode) ? 0 : list->fileattr & file_attributes,
        .forkattr = !of_volume && extended ? list->forkattr & more_attributes : 0,
    };
    uint8_t security_raw[KAUTH_FILESEC_SIZE(KAUTH_ACL_MAX_ENTRIES)];
    ssize_t security_length = 0;
    attribute_set_t returned = present;
    if ((present.commonattr & ATTR_CMN_EXTENDED_SECURITY) != 0) {
        security_length = darwin_image_get_filesec(node, stat.ino, security_raw, sizeof(security_raw));
        if (security_length < 0) {
            return -1;
        }
        const struct kauth_filesec *fsec = (const struct kauth_filesec *)security_raw;
        if (security_length == 0 || fsec->fsec_entrycount == 0 || fsec->fsec_entrycount == KAUTH_FILESEC_NOACL) {
            security_length = 0;
            if (returning) {
                returned.commonattr &= ~(attrgroup_t)ATTR_CMN_EXTENDED_SECURITY;
                if ((options & FSOPT_PACK_INVAL_ATTRS) == 0) {
                    present.commonattr = returned.commonattr;
                }
            }
        }
    }
    attribute_writer writer = {.buffer = buffer, .capacity = size, .size = sizeof(uint32_t)};
    size_t name = 0, security = 0, path = 0, real_path = 0, relative_path = 0;
    fsobj_id_t object = {.fid_objno = (uint32_t)stat.ino, .fid_generation = (uint32_t)(stat.ino >> 32)};
    if ((present.commonattr & ATTR_CMN_RETURNED_ATTRS) != 0) {
        write_attribute(&writer, &returned, sizeof(returned));
    }
    for (attrgroup_t bit = 1; bit != ATTR_CMN_RETURNED_ATTRS; bit <<= 1) {
        switch (present.commonattr & bit) {
        case ATTR_CMN_NAME:
            name = WRITE(&writer, attrreference_t, 0);
            break;
        case ATTR_CMN_DEVID:
            write_attribute(&writer, &info.st_dev, sizeof(info.st_dev));
            break;
        case ATTR_CMN_FSID:
            WRITE(&writer, fsid_t, {info.st_dev, 0});
            break;
        case ATTR_CMN_OBJTYPE:
            WRITE(&writer, fsobj_type_t, object_type(info.st_mode));
            break;
        case ATTR_CMN_OBJTAG:
            WRITE(&writer, fsobj_tag_t, 25); // VT_APFS
            break;
        case ATTR_CMN_OBJID:
        case ATTR_CMN_OBJPERMANENTID:
            write_attribute(&writer, &object, sizeof(object));
            break;
        case ATTR_CMN_PAROBJID:
            WRITE(&writer, fsobj_id_t, (uint32_t)stat.parent_ino, (uint32_t)(stat.parent_ino >> 32));
            break;
        case ATTR_CMN_SCRIPT:
            WRITE(&writer, text_encoding_t, 0x08000100); // kTextEncodingUnicodeDefault, UTF-8
            break;
        case ATTR_CMN_CRTIME:
            write_attribute(&writer, &info.st_birthtimespec, sizeof(info.st_birthtimespec));
            break;
        case ATTR_CMN_MODTIME:
            write_attribute(&writer, &info.st_mtimespec, sizeof(info.st_mtimespec));
            break;
        case ATTR_CMN_CHGTIME:
            write_attribute(&writer, &info.st_ctimespec, sizeof(info.st_ctimespec));
            break;
        case ATTR_CMN_ACCTIME:
            write_attribute(&writer, &info.st_atimespec, sizeof(info.st_atimespec));
            break;
        case ATTR_CMN_BKUPTIME:
            WRITE(&writer, struct timespec, 0);
            break;
        case ATTR_CMN_FNDRINFO: {
            uint8_t finder[32] = {};
            fs_client_getxattr(client_of(node), stat.ino, XATTR_FINDERINFO_NAME, finder, sizeof(finder), 0);
            write_attribute(&writer, finder, sizeof(finder));
            break;
        }
        case ATTR_CMN_OWNERID:
            write_attribute(&writer, &info.st_uid, sizeof(info.st_uid));
            break;
        case ATTR_CMN_GRPID:
            write_attribute(&writer, &info.st_gid, sizeof(info.st_gid));
            break;
        case ATTR_CMN_ACCESSMASK:
            WRITE(&writer, uint32_t, info.st_mode);
            break;
        case ATTR_CMN_FLAGS:
            write_attribute(&writer, &info.st_flags, sizeof(info.st_flags));
            break;
        case ATTR_CMN_GEN_COUNT:
            WRITE(&writer, uint32_t, 0);
            break;
        case ATTR_CMN_DOCUMENT_ID:
            WRITE(&writer, uint32_t, 0);
            break;
        case ATTR_CMN_USERACCESS:
            WRITE(&writer, uint32_t, user_access(&(darwin_attr){info.st_uid, info.st_gid, info.st_mode}));
            break;
        case ATTR_CMN_EXTENDED_SECURITY:
            security = WRITE(&writer, attrreference_t, 0);
            break;
        case ATTR_CMN_UUID: {
            uuid_t identifier = {};
            find_uuid(false, info.st_uid, identifier);
            write_attribute(&writer, identifier, sizeof(identifier));
            break;
        }
        case ATTR_CMN_GRPUUID: {
            uuid_t identifier = {};
            find_uuid(true, info.st_gid, identifier);
            write_attribute(&writer, identifier, sizeof(identifier));
            break;
        }
        case ATTR_CMN_FILEID:
            write_attribute(&writer, &stat.ino, sizeof(stat.ino));
            break;
        case ATTR_CMN_PARENTID:
            write_attribute(&writer, &stat.parent_ino, sizeof(stat.parent_ino));
            break;
        case ATTR_CMN_FULLPATH:
            path = WRITE(&writer, attrreference_t, 0);
            break;
        case ATTR_CMN_ADDEDTIME:
            write_attribute(&writer, &info.st_birthtimespec, sizeof(info.st_birthtimespec));
            break;
        case ATTR_CMN_DATA_PROTECT_FLAGS:
            WRITE(&writer, uint32_t, S_ISREG(info.st_mode) ? 3 : 0); // Until the first authentication.
            break;
        }
    }
    if (of_volume && write_volume_attributes(&writer, node, file_name, present.volattr) != 0) {
        return -1;
    }
    if ((present.dirattr & ATTR_DIR_LINKCOUNT) != 0) {
        WRITE(&writer, uint32_t, stat.nchildren + 2);
    }
    if ((present.dirattr & ATTR_DIR_ENTRYCOUNT) != 0) {
        write_attribute(&writer, &stat.nchildren, sizeof(stat.nchildren));
    }
    if ((present.dirattr & ATTR_DIR_MOUNTSTATUS) != 0) {
        WRITE(&writer, uint32_t,
              strcmp(guest_display(node->guest), guest_display(node->mount->guest)) == 0 ? DIR_MNTSTATUS_MNTPOINT : 0);
    }
    if ((present.dirattr & ATTR_DIR_ALLOCSIZE) != 0) {
        WRITE(&writer, off_t, 0);
    }
    if ((present.dirattr & ATTR_DIR_IOBLOCKSIZE) != 0) {
        WRITE(&writer, uint32_t, APFS_BLOCK_SIZE);
    }
    if ((present.dirattr & ATTR_DIR_DATALENGTH) != 0) {
        write_attribute(&writer, &info.st_size, sizeof(info.st_size));
    }
    off_t resource_size = 0;
    if ((present.fileattr &
         (ATTR_FILE_TOTALSIZE | ATTR_FILE_ALLOCSIZE | ATTR_FILE_RSRCLENGTH | ATTR_FILE_RSRCALLOCSIZE)) != 0) {
        resource_size =
            MAX(fs_client_getxattr(client_of(node), stat.ino, XATTR_RESOURCEFORK_NAME, nullptr, 0, 0), (ssize_t)0);
    }
    off_t resource_allocated = (resource_size + APFS_BLOCK_SIZE - 1) / APFS_BLOCK_SIZE * APFS_BLOCK_SIZE;
    if ((present.fileattr & ATTR_FILE_LINKCOUNT) != 0) {
        write_attribute(&writer, &stat.nlink, sizeof(stat.nlink));
    }
    if ((present.fileattr & ATTR_FILE_TOTALSIZE) != 0) {
        WRITE(&writer, off_t, info.st_size + resource_size);
    }
    if ((present.fileattr & ATTR_FILE_ALLOCSIZE) != 0) {
        WRITE(&writer, off_t, (off_t)stat.alloced_size + resource_allocated);
    }
    if ((present.fileattr & ATTR_FILE_IOBLOCKSIZE) != 0) {
        WRITE(&writer, uint32_t, APFS_BLOCK_SIZE);
    }
    if ((present.fileattr & ATTR_FILE_DEVTYPE) != 0) {
        write_attribute(&writer, &stat.rdev, sizeof(stat.rdev));
    }
    if ((present.fileattr & ATTR_FILE_DATALENGTH) != 0) {
        write_attribute(&writer, &info.st_size, sizeof(info.st_size));
    }
    if ((present.fileattr & ATTR_FILE_DATAALLOCSIZE) != 0) {
        write_attribute(&writer, &stat.alloced_size, sizeof(stat.alloced_size));
    }
    if ((present.fileattr & ATTR_FILE_RSRCLENGTH) != 0) {
        write_attribute(&writer, &resource_size, sizeof(resource_size));
    }
    if ((present.fileattr & ATTR_FILE_RSRCALLOCSIZE) != 0) {
        write_attribute(&writer, &resource_allocated, sizeof(resource_allocated));
    }
    for (attrgroup_t bit = 1; bit <= ATTR_CMNEXT_EXT_FLAGS; bit <<= 1) {
        switch (present.forkattr & bit) {
        case ATTR_CMNEXT_RELPATH:
            relative_path = WRITE(&writer, attrreference_t, 0);
            break;
        case ATTR_CMNEXT_PRIVATESIZE:
            write_attribute(&writer, &stat.alloced_size, sizeof(stat.alloced_size));
            break;
        case ATTR_CMNEXT_LINKID:
        case ATTR_CMNEXT_CLONEID:
            write_attribute(&writer, &stat.ino, sizeof(stat.ino));
            break;
        case ATTR_CMNEXT_NOFIRMLINKPATH:
            real_path = WRITE(&writer, attrreference_t, 0);
            break;
        case ATTR_CMNEXT_REALDEVID:
            write_attribute(&writer, &info.st_dev, sizeof(info.st_dev));
            break;
        case ATTR_CMNEXT_REALFSID:
            WRITE(&writer, fsid_t, {info.st_dev, 0});
            break;
        case ATTR_CMNEXT_EXT_FLAGS:
            WRITE(&writer, uint64_t, 0);
            break;
        }
    }
    if (name != 0) {
        write_string(&writer, name, node->guest[0] == '\0' ? "/" : file_name);
    }
    if (security != 0) {
        write_blob(&writer, security, security_raw, (size_t)security_length);
    }
    if (path != 0) {
        write_string(&writer, path, guest_display(node->guest));
    }
    if (relative_path != 0) {
        write_string(&writer, relative_path, darwin_volume_relative_path(node));
    }
    if (real_path != 0) {
        write_string(&writer, real_path, guest_display(node->guest));
    }
    if (size >= sizeof(uint32_t)) {
        memcpy(buffer, &(uint32_t){(uint32_t)writer.size}, sizeof(uint32_t));
    }
    return 0;
}

static int image_set_attributes(const darwin_node *node, int, struct attrlist *list, void *buffer, size_t size,
                                uint32_t) {
    apfs_stat stat = {};
    text_encoding_t script = 0;
    struct timespec created = {}, modified = {}, changed = {}, accessed = {}, backup, added;
    uint8_t finder[32];
    uint32_t mode = 0, protection = 0;
    guid_t owner_uuid, group_uuid;

    const struct {
        attrgroup_t attribute;
        uint32_t mask;
        void *value;
        size_t size;
    } fields[] = {
        {ATTR_CMN_SCRIPT, 0, &script, sizeof(script)},
        {ATTR_CMN_CRTIME, APFS_SETATTR_BIRTHTIME, &created, sizeof(created)},
        {ATTR_CMN_MODTIME, APFS_SETATTR_MTIME, &modified, sizeof(modified)},
        {ATTR_CMN_CHGTIME, APFS_SETATTR_CTIME, &changed, sizeof(changed)},
        {ATTR_CMN_ACCTIME, APFS_SETATTR_ATIME, &accessed, sizeof(accessed)},
        {ATTR_CMN_BKUPTIME, 0, &backup, sizeof(backup)},
        {ATTR_CMN_FNDRINFO, 0, finder, sizeof(finder)},
        {ATTR_CMN_OWNERID, APFS_SETATTR_UID, &stat.uid, sizeof(stat.uid)},
        {ATTR_CMN_GRPID, APFS_SETATTR_GID, &stat.gid, sizeof(stat.gid)},
        {ATTR_CMN_ACCESSMASK, APFS_SETATTR_MODE, &mode, sizeof(mode)},
        {ATTR_CMN_FLAGS, APFS_SETATTR_BSD_FLAGS, &stat.bsd_flags, sizeof(stat.bsd_flags)},
    };

    uint32_t mask = 0;
    size_t offset = 0;
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        if ((list->commonattr & fields[i].attribute) == 0) {
            continue;
        }
        if (offset + fields[i].size > size) {
            errno = EINVAL;
            return -1;
        }
        memcpy(fields[i].value, (const uint8_t *)buffer + offset, fields[i].size);
        offset += fields[i].size;
        mask |= fields[i].mask;
    }
    const void *security_data = nullptr;
    size_t security_length = 0;
    if ((list->commonattr & ATTR_CMN_EXTENDED_SECURITY) != 0) {
        if (offset + sizeof(attrreference_t) > size) {
            errno = EINVAL;
            return -1;
        }
        attrreference_t ref;
        memcpy(&ref, (const uint8_t *)buffer + offset, sizeof(ref));
        if (ref.attr_dataoffset < (int32_t)sizeof(ref) || (size_t)ref.attr_dataoffset > size - offset ||
            ref.attr_length < KAUTH_FILESEC_SIZE(0) ||
            ref.attr_length > size - (offset + (size_t)ref.attr_dataoffset)) {
            errno = EINVAL;
            return -1;
        }
        security_data = (const uint8_t *)buffer + offset + ref.attr_dataoffset;
        security_length = ref.attr_length;
        offset += sizeof(ref);
    }

    const struct {
        attrgroup_t attribute;
        void *value;
        size_t size;
    } trailing[] = {
        {ATTR_CMN_UUID, &owner_uuid, sizeof(owner_uuid)},
        {ATTR_CMN_GRPUUID, &group_uuid, sizeof(group_uuid)},
        {ATTR_CMN_ADDEDTIME, &added, sizeof(added)},
        {ATTR_CMN_DATA_PROTECT_FLAGS, &protection, sizeof(protection)},
    };

    for (size_t i = 0; i < sizeof(trailing) / sizeof(trailing[0]); ++i) {
        if ((list->commonattr & trailing[i].attribute) == 0) {
            continue;
        }
        if (offset + trailing[i].size > size) {
            errno = EINVAL;
            return -1;
        }
        memcpy(trailing[i].value, (const uint8_t *)buffer + offset, trailing[i].size);
        offset += trailing[i].size;
    }
    stat.create_ns = darwin_image_time(created);
    stat.mod_ns = darwin_image_time(modified);
    stat.change_ns = darwin_image_time(changed);
    stat.access_ns = darwin_image_time(accessed);
    stat.mode = (uint16_t)((node->host.st_mode & S_IFMT) | (mode & ALLPERMS));
    if (!check_flags(stat.bsd_flags)) {
        return -1;
    }
    if (security_data != nullptr) {
        const darwin_cred *cred = darwin_cred_current();
        if (cred->uid != 0 && cred->uid != node->host.st_uid) {
            errno = EPERM;
            return -1;
        }
        if (darwin_image_set_filesec(node, security_data, security_length) != 0) {
            return -1;
        }
    }
    if ((list->commonattr & ATTR_CMN_FNDRINFO) != 0 &&
        finish(fs_client_setxattr(client_of(node), node->ino, XATTR_FINDERINFO_NAME, finder, sizeof(finder), 0, 0)) !=
            0) {
        return -1;
    }
    return change(node, mask, &stat);
}

static long image_pathconf(const darwin_node *node, int, int name) {
    switch (name) {
    case _PC_LINK_MAX:
        return LINK_MAX;
    case _PC_NAME_MAX:
        return APFS_NAME_MAX;
    case _PC_PATH_MAX:
        return DARWIN_PATH_MAX;
    case _PC_CHOWN_RESTRICTED:
    case _PC_NO_TRUNC:
    case _PC_CASE_PRESERVING:
    case _PC_EXTENDED_SECURITY_NP:
        return 1;
    case _PC_CASE_SENSITIVE:
        return fs_client_case_insensitive(client_of(node)) ? 0 : 1;
    case _PC_MIN_HOLE_SIZE:
        return APFS_BLOCK_SIZE;
    default:
        return pathconf("/", name);
    }
}

// MARK: - Extended attributes

static int check_name(const char *name) {
    size_t length = strlen(name);
    errno = length == 0 ? EINVAL : length > APFS_XATTR_NAME_MAX ? ENAMETOOLONG : fs_xattr_hidden(name) ? EPERM : 0;
    return errno == 0 ? 0 : -1;
}

static ssize_t image_getxattr(const darwin_node *node, int, const char *name, void *value, size_t size,
                              uint32_t position, int) {
    return check_name(name) == 0 ? finish_size(fs_client_getxattr(client_of(node), node->ino, name, value,
                                                                  value != nullptr ? size : 0, position))
                                 : -1;
}

static int image_setxattr(const darwin_node *node, int, const char *name, const void *value, size_t size,
                          uint32_t position, int options) {
    if (check_name(name) != 0) {
        return -1;
    }
    uint32_t flags = ((options & XATTR_CREATE) != 0 ? APFS_XATTR_CREATE : 0) |
                     ((options & XATTR_REPLACE) != 0 ? APFS_XATTR_REPLACE : 0);
    if (flags == (APFS_XATTR_CREATE | APFS_XATTR_REPLACE) || (value == nullptr && size > 0)) {
        errno = EINVAL;
        return -1;
    }
    return finish(fs_client_setxattr(client_of(node), node->ino, name, value, size, position, flags));
}

static int image_removexattr(const darwin_node *node, int, const char *name, int) {
    return check_name(name) == 0 ? finish(fs_client_removexattr(client_of(node), node->ino, name)) : -1;
}

static ssize_t image_listxattr(const darwin_node *node, int, char *names, size_t size, int) {
    return finish_size(fs_client_listxattr(client_of(node), node->ino, names, names != nullptr ? size : 0));
}

// MARK: - Content

static ssize_t image_read(const darwin_node *node, void *buffer, size_t size, off_t offset) {
    fs_io io = fs_client_pread(client_of(node), node->ino, 0, buffer, size, (uint64_t)offset);
    return finish_size(io.error ?: (ssize_t)io.done);
}

static ssize_t image_write(const darwin_node *node, const void *buffer, size_t size, off_t offset) {
    const struct iovec vector = {.iov_base = (void *)buffer, .iov_len = size};
    fs_io io = fs_client_pwrite(client_of(node), node->ino, 0, &vector, 1, (uint64_t)offset);
    return finish_size(io.error ?: (ssize_t)io.done);
}

static int image_truncate(const darwin_node *node, off_t size) {
    // Not for a descriptor, which was opened before the file got the flags.
    if ((node->host.st_flags & (UF_IMMUTABLE | SF_IMMUTABLE | UF_APPEND | SF_APPEND)) != 0) {
        errno = EPERM;
        return -1;
    }
    return finish(fs_client_truncate(client_of(node), node->ino, (uint64_t)size));
}

static ssize_t image_readlink(const darwin_node *node, int, char *target, size_t size) {
    if (!S_ISLNK(node->host.st_mode)) {
        errno = EINVAL;
        return -1;
    }
    return finish_size(fs_client_readlink(client_of(node), node->ino, target, size));
}

static int image_list(const darwin_node *node, bool (^entry)(const char *name, uint8_t type)) {
    apfs_dirent entries[32];
    size_t count = 0;
    uint64_t cookie = 0;
    do {
        if (finish(fs_client_readdir(client_of(node), node->ino, &cookie, entries, sizeof(entries) / sizeof(entries[0]),
                                     &count)) != 0) {
            return -1;
        }
        for (size_t i = 0; i < count; ++i) {
            if (!entry(entries[i].name, entries[i].dtype)) {
                return 0;
            }
        }
    } while (count != 0);
    return 0;
}

// MARK: - Creation

// Completes the node for the file that was made for it.
static int made(darwin_node *node, int error, const apfs_stat *stat) {
    if (finish(error) != 0) {
        return -1;
    }
    darwin_image_found(node, stat);
    return 0;
}

static int create_file(darwin_node *node, int flags, const darwin_attr *attr, uint32_t *ofd) {
    const char *name = darwin_node_name(node);
    apfs_stat stat = {};
    return made(node,
                fs_client_create(client_of(node), node->parent_ino, name, strlen(name), (uint16_t)attr->mode,
                                 (uint32_t)flags, attr->uid, attr->gid, ofd, &stat),
                &stat);
}

static int image_remove(const darwin_node *node, bool directory) {
    const char *name = darwin_node_name(node);
    if (directory) {
        return finish(fs_client_rmdir(client_of(node), node->parent_ino, name, strlen(name)));
    }
    return finish(fs_client_unlink(client_of(node), node->parent_ino, name, strlen(name)));
}

static int image_make(darwin_node *node, const darwin_attr *attr) {
    const char *name = darwin_node_name(node);
    apfs_stat stat = {};
    switch (attr->mode & S_IFMT) {
    case S_IFDIR:
        return made(node,
                    fs_client_mkdir(client_of(node), node->parent_ino, name, strlen(name), (uint16_t)attr->mode,
                                    attr->uid, attr->gid, &stat),
                    &stat);
    case S_IFREG: {
        uint32_t ofd;
        return create_file(node, O_WRONLY | O_EXCL, attr, &ofd) == 0 ? finish(fs_client_close(client_of(node), ofd))
                                                                     : -1;
    }
    default:
        return made(node,
                    fs_client_mknod(client_of(node), node->parent_ino, name, strlen(name), (uint16_t)attr->mode,
                                    attr->uid, attr->gid, 0, &stat),
                    &stat);
    }
}

static int image_endpoint(const darwin_node *node, char host[PATH_MAX]) {
    return finish(fs_client_endpoint_path(client_of(node), node->ino, host));
}

static int image_make_socket(darwin_node *node, const darwin_attr *attr, int (^bind)(const char *host)) {
    char host[PATH_MAX];
    if (image_make(node, attr) != 0) {
        return -1;
    }
    if (image_endpoint(node, host) == 0 && bind(host) == 0) {
        return 0;
    }
    HOST_CALL(image_remove(node, false));
    node->exists = false;
    return -1;
}

static int image_symlink(darwin_node *node, const char *target, const darwin_attr *attr) {
    const char *name = darwin_node_name(node);
    apfs_stat stat = {};
    return made(node,
                fs_client_symlink(client_of(node), node->parent_ino, name, strlen(name), target, strlen(target),
                                  (uint16_t)attr->mode, attr->uid, attr->gid, &stat),
                &stat);
}

static int image_link(const darwin_node *from, const darwin_node *to) {
    const char *name = darwin_node_name(to);
    return finish(fs_client_link(client_of(from), from->ino, to->parent_ino, name, strlen(name)));
}

static int image_clone(const darwin_node *from, int, darwin_node *to, const darwin_attr *attr, uint32_t flags) {
    const char *name = darwin_node_name(to);
    apfs_clone_options options = {
        .uid = attr->uid,
        .gid = attr->gid,
        .mode = (uint16_t)attr->mode,
        .keep_owner = darwin_cred_current()->uid == 0 && (flags & CLONE_NOOWNERCOPY) == 0,
        .security = (flags & CLONE_ACL) != 0,
    };
    apfs_stat stat = {};
    return made(to,
                fs_client_clonefile(client_of(from), from->ino, to->parent_ino, name, strlen(name), &options,
                                    S_ISDIR(from->host.st_mode), &stat),
                &stat);
}

static int image_rename(const darwin_node *from, const darwin_node *to, unsigned flags) {
    static const unsigned known =
        RENAME_SECLUDE | RENAME_SWAP | RENAME_EXCL | RENAME_NOFOLLOW_ANY | RENAME_RESOLVE_BENEATH;
    if ((flags & ~known) != 0 || (flags & (RENAME_SWAP | RENAME_EXCL)) == (RENAME_SWAP | RENAME_EXCL)) {
        errno = EINVAL;
        return -1;
    }
    const char *old_name = darwin_node_name(from);
    const char *new_name = darwin_node_name(to);
    return finish(fs_client_rename(client_of(from), from->parent_ino, old_name, strlen(old_name), to->parent_ino,
                                   new_name, strlen(new_name), darwin_image_rename_flags(flags)));
}

// MARK: - Descriptors

static int install(uint32_t ofd, const darwin_node *node, int flags) {
    bool locked = (flags & (O_EXLOCK | O_SHLOCK)) != 0;
    int err = locked ? fs_client_lock(client_of(node), ofd, FS_LOCK_FLOCK, (flags & O_EXLOCK) != 0, 0, INT64_MAX,
                                      (flags & O_NONBLOCK) == 0 ? FS_LOCK_WAIT_FOREVER : FS_LOCK_NO_WAIT)
                     : 0;
    // XNU does not touch the content before it has the lock.
    if (err == 0 && locked && (flags & O_TRUNC) != 0) {
        err = fs_client_truncate(client_of(node), node->ino, 0);
    }
    if (err != 0) {
        fs_client_close(client_of(node), ofd);
        return finish(err);
    }
    int fd = darwin_vfd_install(
        &(darwin_vfd_file){.client = client_of(node), .ino = node->ino, .ofd_id = ofd, .device = node->mount->device},
        (flags & O_CLOEXEC) != 0, (flags & O_CLOFORK) != 0);
    if (fd < 0) {
        fs_client_close(client_of(node), ofd);
        return finish(fd);
    }
    return fd;
}

static int image_open(const darwin_node *node, int flags, const darwin_protection *) {
    if (S_ISSOCK(node->host.st_mode)) {
        errno = EOPNOTSUPP;
        return -1;
    }
    if (S_ISFIFO(node->host.st_mode)) {
        char host[PATH_MAX];
        if (image_endpoint(node, host) != 0) {
            return -1;
        }
        int result = HOST_CALL(mkfifo(host, S_IRUSR | S_IWUSR));
        if (result != 0 && result != -EEXIST) {
            return finish(result);
        }
        flags &= ~(O_CREAT | O_EXCL | O_RESOLVE_BENEATH | O_NOFOLLOW_ANY | O_EXEC);
        return darwin_fd_created(wait_open(host, flags | O_NOFOLLOW, 0));
    }
    uint32_t ofd = 0;
    int kept = (flags & (O_EXLOCK | O_SHLOCK)) != 0 ? ~O_TRUNC : ~0;
    if (finish(fs_client_open(client_of(node), node->ino, (uint32_t)(flags & kept), &ofd, nullptr)) != 0) {
        return -1;
    }
    return install(ofd, node, flags);
}

static int image_create(darwin_node *node, int flags, const darwin_attr *attr, const darwin_protection *) {
    uint32_t ofd = 0;
    return create_file(node, flags, attr, &ofd) == 0 ? install(ofd, node, flags) : -1;
}

// MARK: - Host files

static int image_host_path(const darwin_node *, char[PATH_MAX]) {
    errno = ENOTSUP;
    return -1;
}

static int image_materialize(const darwin_node *node, char host[PATH_MAX]) {
    return finish(fs_client_materialize(client_of(node), node->ino, host, nullptr));
}

static void image_release(const darwin_node *node) {
    fs_client_lease_release(client_of(node), node->ino);
}

const darwin_volume_ops darwin_image_volume = {
    .attach = image_attach,
    .find = image_find,
    .stat = image_stat,
    .set_attr = image_set_attr,
    .set_times = image_set_times,
    .set_flags = image_set_flags,
    .get_attributes = image_get_attributes,
    .set_attributes = image_set_attributes,
    .pathconf = image_pathconf,
    .statfs = image_statfs,
    .getxattr = image_getxattr,
    .setxattr = image_setxattr,
    .removexattr = image_removexattr,
    .listxattr = image_listxattr,
    .read_at = image_read,
    .write_at = image_write,
    .truncate = image_truncate,
    .readlink = image_readlink,
    .list = image_list,
    .make = image_make,
    .make_socket = image_make_socket,
    .symlink = image_symlink,
    .link = image_link,
    .clone = image_clone,
    .rename = image_rename,
    .remove = image_remove,
    .open = image_open,
    .create = image_create,
    .host_path = image_host_path,
    .materialize = image_materialize,
    .release = image_release,
    .endpoint = image_endpoint,
    .path_of_inode = image_path_of_inode,
};
