#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/root.h"
#include "runner/filesystem/vfd.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/metadata.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/acl.h>
#include <sys/attr.h>
#include <sys/kauth.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

int shim_mkfifoat(int dirfd, const char *path, mode_t mode);

#ifdef DARWIN_WORKER
#include "worker/terminal.h"
#endif

// MARK: - Attribute lists

typedef enum {
    COMMON_ATTRIBUTE,
    VOLUME_ATTRIBUTE,
    DIRECTORY_ATTRIBUTE,
    FILE_ATTRIBUTE,
    EXTENDED_ATTRIBUTE,
    ATTRIBUTE_GROUPS,
} attribute_group;

// Where the buffer has the attribute, or 0.
static size_t attribute_offset(const struct attrlist *request, uint32_t options, const void *buffer, size_t size,
                               attribute_group group, attrgroup_t attribute) {
    static const uint8_t common_sizes[] = {
        sizeof(attrreference_t), // ATTR_CMN_NAME
        sizeof(dev_t),           // ATTR_CMN_DEVID
        sizeof(fsid_t),          // ATTR_CMN_FSID
        sizeof(fsobj_type_t),    // ATTR_CMN_OBJTYPE
        sizeof(fsobj_tag_t),     // ATTR_CMN_OBJTAG
        sizeof(fsobj_id_t),      // ATTR_CMN_OBJID
        sizeof(fsobj_id_t),      // ATTR_CMN_OBJPERMANENTID
        sizeof(fsobj_id_t),      // ATTR_CMN_PAROBJID
        sizeof(text_encoding_t), // ATTR_CMN_SCRIPT
        sizeof(struct timespec), // ATTR_CMN_CRTIME
        sizeof(struct timespec), // ATTR_CMN_MODTIME
        sizeof(struct timespec), // ATTR_CMN_CHGTIME
        sizeof(struct timespec), // ATTR_CMN_ACCTIME
        sizeof(struct timespec), // ATTR_CMN_BKUPTIME
        32,                      // ATTR_CMN_FNDRINFO
        sizeof(uid_t),           // ATTR_CMN_OWNERID
        sizeof(gid_t),           // ATTR_CMN_GRPID
        sizeof(uint32_t),        // ATTR_CMN_ACCESSMASK
        sizeof(uint32_t),        // ATTR_CMN_FLAGS
        sizeof(uint32_t),        // ATTR_CMN_GEN_COUNT / NAMEDATTRCOUNT
        sizeof(attrreference_t), // ATTR_CMN_DOCUMENT_ID / NAMEDATTRLIST
        sizeof(uint32_t),        // ATTR_CMN_USERACCESS
        sizeof(attrreference_t), // ATTR_CMN_EXTENDED_SECURITY
        16,                      // ATTR_CMN_UUID
        16,                      // ATTR_CMN_GRPUUID
        sizeof(uint64_t),        // ATTR_CMN_FILEID
        sizeof(uint64_t),        // ATTR_CMN_PARENTID
        sizeof(attrreference_t), // ATTR_CMN_FULLPATH
        sizeof(struct timespec), // ATTR_CMN_ADDEDTIME
        sizeof(uint32_t),        // ATTR_CMN_ERROR
        sizeof(uint32_t),        // ATTR_CMN_DATA_PROTECT_FLAGS
    };
    static const uint8_t volume_sizes[] = {
        sizeof(uint32_t),        // ATTR_VOL_FSTYPE
        sizeof(uint32_t),        // ATTR_VOL_SIGNATURE
        sizeof(off_t),           // ATTR_VOL_SIZE
        sizeof(off_t),           // ATTR_VOL_SPACEFREE
        sizeof(off_t),           // ATTR_VOL_SPACEAVAIL
        sizeof(off_t),           // ATTR_VOL_MINALLOCATION
        sizeof(off_t),           // ATTR_VOL_ALLOCATIONCLUMP
        sizeof(uint32_t),        // ATTR_VOL_IOBLOCKSIZE
        sizeof(uint32_t),        // ATTR_VOL_OBJCOUNT
        sizeof(uint32_t),        // ATTR_VOL_FILECOUNT
        sizeof(uint32_t),        // ATTR_VOL_DIRCOUNT
        sizeof(uint32_t),        // ATTR_VOL_MAXOBJCOUNT
        sizeof(attrreference_t), // ATTR_VOL_MOUNTPOINT
        sizeof(attrreference_t), // ATTR_VOL_NAME
        sizeof(uint32_t),        // ATTR_VOL_MOUNTFLAGS
        sizeof(attrreference_t), // ATTR_VOL_MOUNTEDDEVICE
    };
    static const uint8_t directory_sizes[] = {
        sizeof(uint32_t), // ATTR_DIR_LINKCOUNT
        sizeof(uint32_t), // ATTR_DIR_ENTRYCOUNT
        sizeof(uint32_t), // ATTR_DIR_MOUNTSTATUS
        sizeof(off_t),    // ATTR_DIR_ALLOCSIZE
        sizeof(uint32_t), // ATTR_DIR_IOBLOCKSIZE
        sizeof(off_t),    // ATTR_DIR_DATALENGTH
    };
    static const uint8_t file_sizes[] = {
        sizeof(uint32_t),        // ATTR_FILE_LINKCOUNT
        sizeof(off_t),           // ATTR_FILE_TOTALSIZE
        sizeof(off_t),           // ATTR_FILE_ALLOCSIZE
        sizeof(uint32_t),        // ATTR_FILE_IOBLOCKSIZE
        sizeof(uint32_t),        // ATTR_FILE_CLUMPSIZE
        sizeof(uint32_t),        // ATTR_FILE_DEVTYPE
        sizeof(uint32_t),        // ATTR_FILE_FILETYPE
        sizeof(uint32_t),        // ATTR_FILE_FORKCOUNT
        sizeof(attrreference_t), // ATTR_FILE_FORKLIST
        sizeof(off_t),           // ATTR_FILE_DATALENGTH
        sizeof(off_t),           // ATTR_FILE_DATAALLOCSIZE
        sizeof(extentrecord),    // ATTR_FILE_DATAEXTENTS
        sizeof(off_t),           // ATTR_FILE_RSRCLENGTH
        sizeof(off_t),           // ATTR_FILE_RSRCALLOCSIZE
        sizeof(extentrecord),    // ATTR_FILE_RSRCEXTENTS
    };
    static const uint8_t extended_sizes[] = {
        0,                       // Unused
        0,                       // Unused
        sizeof(attrreference_t), // ATTR_CMNEXT_RELPATH
        sizeof(off_t),           // ATTR_CMNEXT_PRIVATESIZE
        sizeof(uint64_t),        // ATTR_CMNEXT_LINKID
        sizeof(attrreference_t), // ATTR_CMNEXT_NOFIRMLINKPATH
        sizeof(dev_t),           // ATTR_CMNEXT_REALDEVID
        sizeof(fsid_t),          // ATTR_CMNEXT_REALFSID
    };

    static const struct {
        const uint8_t *sizes;
        unsigned count;
    } groups[ATTRIBUTE_GROUPS] = {
        [COMMON_ATTRIBUTE] = {common_sizes, sizeof(common_sizes)},
        [VOLUME_ATTRIBUTE] = {volume_sizes, sizeof(volume_sizes)},
        [DIRECTORY_ATTRIBUTE] = {directory_sizes, sizeof(directory_sizes)},
        [FILE_ATTRIBUTE] = {file_sizes, sizeof(file_sizes)},
        [EXTENDED_ATTRIBUTE] = {extended_sizes, sizeof(extended_sizes)},
    };

    if (group == EXTENDED_ATTRIBUTE && (options & FSOPT_ATTR_CMN_EXTENDED) == 0) {
        return 0;
    }
    uint32_t total;
    if (size < sizeof(total)) {
        return 0;
    }
    memcpy(&total, buffer, sizeof(total));
    size_t offset = sizeof(total);
    attribute_set_t present = {request->commonattr, request->volattr, request->dirattr, request->fileattr,
                               request->forkattr};
    if ((present.commonattr & ATTR_CMN_RETURNED_ATTRS) != 0) {
        if (offset + sizeof(present) > MIN(total, size)) {
            return 0;
        }
        memcpy(&present, (const char *)buffer + offset, sizeof(present));
        offset += sizeof(present);
    }
    const attrgroup_t returned_set[ATTRIBUTE_GROUPS] = {present.commonattr, present.volattr, present.dirattr,
                                                        present.fileattr, present.forkattr};
    if ((returned_set[group] & attribute) == 0) {
        return 0;
    }
    if ((options & FSOPT_PACK_INVAL_ATTRS) != 0) {
        // The attributes of directories are still not there for a file, and the other way round.
        present = (attribute_set_t){
            .commonattr = request->commonattr,
            .volattr = request->volattr,
            .dirattr = present.dirattr == 0 ? 0 : request->dirattr,
            .fileattr = present.fileattr == 0 ? 0 : request->fileattr,
            .forkattr = request->forkattr,
        };
    }
    const attrgroup_t returned[ATTRIBUTE_GROUPS] = {present.commonattr, present.volattr, present.dirattr,
                                                    present.fileattr, present.forkattr};
    for (attribute_group earlier = COMMON_ATTRIBUTE; earlier <= group; ++earlier) {
        for (unsigned bit = 0; bit < groups[earlier].count; ++bit) {
            if (earlier == group && 1u << bit == attribute) {
                size_t length = groups[group].sizes[bit];
                return offset + length > MIN(total, size) ? 0 : offset;
            }
            if ((returned[earlier] & 1u << bit) != 0) {
                bool document_id = earlier == COMMON_ATTRIBUTE && bit == 20 && (options & FSOPT_ATTR_CMN_EXTENDED) != 0;
                offset += document_id ? sizeof(uint32_t) : groups[earlier].sizes[bit];
            }
        }
    }
    return 0;
}

// Replaces the string of the attribute at `offset`, unless that is 0.
static void replace_string(void *buffer, size_t size, size_t offset, const char *string) {
    if (offset == 0) {
        return;
    }
    uint32_t total;
    memcpy(&total, buffer, sizeof(total));
    attrreference_t ref;
    memcpy(&ref, (const char *)buffer + offset, sizeof(ref));
    if (ref.attr_dataoffset <= 0) {
        return;
    }
    size_t target = offset + (size_t)ref.attr_dataoffset;
    size_t length = strlen(string) + 1;
    size_t old_padded = (ref.attr_length + 3u) & ~3u;
    size_t new_padded = (length + 3u) & ~3u;
    size_t aligned_total = (total + 3u) & ~3u;
    if (target < size && ref.attr_length != length) {
        memset((char *)buffer + target, 0, MIN(ref.attr_length, size - target));
    }
    if (length <= ref.attr_length || target + old_padded == aligned_total) {
        if (target + old_padded == aligned_total && new_padded > old_padded) {
            total = (uint32_t)(target + length);
            memcpy(buffer, &total, sizeof(total));
        }
    } else {
        target = aligned_total;
        ref.attr_dataoffset = (int32_t)(target - offset);
        total = (uint32_t)(target + length);
        memcpy(buffer, &total, sizeof(total));
    }
    ref.attr_length = (uint32_t)length;
    memcpy((char *)buffer + offset, &ref, sizeof(ref));
    if (target < size) {
        strlcpy((char *)buffer + target, string, size - target);
    }
}

static void attributes_set_owner(const struct attrlist *request, uint32_t options, const darwin_node *node, int fd,
                                 void *buffer, size_t size) {
    if (!node->mount->ops->host_files) {
        return;
    }
    bool extended = (options & FSOPT_ATTR_CMN_EXTENDED) != 0;
    const attrgroup_t owner_attrs =
        ATTR_CMN_OWNERID | ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS | ATTR_CMN_USERACCESS;
    const attrgroup_t device_attrs = ATTR_CMN_DEVID | ATTR_CMN_FSID;
    const attrgroup_t extended_device = ATTR_CMNEXT_REALDEVID | ATTR_CMNEXT_REALFSID;
    bool want_owner = (request->commonattr & owner_attrs) != 0;
    bool want_device =
        (request->commonattr & device_attrs) != 0 || (extended && (request->forkattr & extended_device) != 0);
    if (!want_owner && !want_device) {
        return;
    }
    if (want_device) {
        dev_t device = node->mount->device;
        fsid_t fsid = {.val = {(int32_t)device, 0}};
        size_t offset = (request->commonattr & ATTR_CMN_DEVID) == 0
                            ? 0
                            : attribute_offset(request, options, buffer, size, COMMON_ATTRIBUTE, ATTR_CMN_DEVID);
        if (offset != 0) {
            memcpy((char *)buffer + offset, &device, sizeof(device));
        }
        offset = (request->commonattr & ATTR_CMN_FSID) == 0
                     ? 0
                     : attribute_offset(request, options, buffer, size, COMMON_ATTRIBUTE, ATTR_CMN_FSID);
        if (offset != 0) {
            memcpy((char *)buffer + offset, &fsid, sizeof(fsid));
        }
        if (extended) {
            offset = (request->forkattr & ATTR_CMNEXT_REALDEVID) == 0
                         ? 0
                         : attribute_offset(request, options, buffer, size, EXTENDED_ATTRIBUTE, ATTR_CMNEXT_REALDEVID);
            if (offset != 0) {
                memcpy((char *)buffer + offset, &device, sizeof(device));
            }
            offset = (request->forkattr & ATTR_CMNEXT_REALFSID) == 0
                         ? 0
                         : attribute_offset(request, options, buffer, size, EXTENDED_ATTRIBUTE, ATTR_CMNEXT_REALFSID);
            if (offset != 0) {
                memcpy((char *)buffer + offset, &fsid, sizeof(fsid));
            }
        }
    }
    struct stat info;
    if (!want_owner || darwin_node_ops(node)->stat(node, fd, &info) != 0) {
        return;
    }

    uint32_t access = 0;
    for (int mode = X_OK; mode <= R_OK; mode <<= 1) {
        access |= darwin_cred_permits(darwin_cred_current(), &(darwin_attr){info.st_uid, info.st_gid, info.st_mode},
                                      mode, true)
                      ? (uint32_t)mode
                      : 0;
    }

    const struct {
        attrgroup_t attribute;
        uint32_t value;
    } values[] = {
        {ATTR_CMN_OWNERID, info.st_uid}, {ATTR_CMN_GRPID, info.st_gid}, {ATTR_CMN_ACCESSMASK, info.st_mode},
        {ATTR_CMN_FLAGS, info.st_flags}, {ATTR_CMN_USERACCESS, access},
    };

    for (size_t i = 0; i < sizeof(values) / sizeof(*values); ++i) {
        size_t offset = (request->commonattr & values[i].attribute) == 0
                            ? 0
                            : attribute_offset(request, options, buffer, size, COMMON_ATTRIBUTE, values[i].attribute);
        if (offset != 0) {
            memcpy((char *)buffer + offset, &values[i].value, sizeof(values[i].value));
        }
    }
}

// Replaces what the volume knows with what the process sees.
static void attributes_strip_root(const struct attrlist *request, uint32_t options, darwin_node *node, void *buffer,
                                  size_t size) {
    if ((request->volattr & (ATTR_VOL_MOUNTPOINT | ATTR_VOL_MOUNTEDDEVICE)) != 0) {
        struct statfs info;
        if (darwin_node_statfs(node, &info) == 0) {
            replace_string(buffer, size,
                           attribute_offset(request, options, buffer, size, VOLUME_ATTRIBUTE, ATTR_VOL_MOUNTPOINT),
                           info.f_mntonname);
            replace_string(buffer, size,
                           attribute_offset(request, options, buffer, size, VOLUME_ATTRIBUTE, ATTR_VOL_MOUNTEDDEVICE),
                           info.f_mntfromname);
        }
    }
    if (node->mount->ops->host_files) {
        bool mounted = strcmp(guest_display(node->guest), guest_display(node->mount->guest)) == 0;
        if ((request->commonattr & ATTR_CMN_NAME) != 0 && (request->volattr != 0 || mounted)) {
            const char *path = request->volattr != 0 ? node->mount->volume->guest : node->guest;
            const char *slash = strrchr(path, '/');
            size_t offset = attribute_offset(request, options, buffer, size, COMMON_ATTRIBUTE, ATTR_CMN_NAME);
            replace_string(buffer, size, offset, slash == nullptr || slash[1] == '\0' ? "/" : slash + 1);
        }
        if ((request->dirattr & ATTR_DIR_MOUNTSTATUS) != 0 && S_ISDIR(node->host.st_mode)) {
            size_t offset = attribute_offset(request, options, buffer, size, DIRECTORY_ATTRIBUTE, ATTR_DIR_MOUNTSTATUS);
            if (offset != 0) {
                uint32_t status = mounted ? DIR_MNTSTATUS_MNTPOINT : 0;
                memcpy((char *)buffer + offset, &status, sizeof(status));
            }
        }
        if ((options & FSOPT_ATTR_CMN_EXTENDED) != 0 && (request->forkattr & ATTR_CMNEXT_RELPATH) != 0) {
            size_t offset = attribute_offset(request, options, buffer, size, EXTENDED_ATTRIBUTE, ATTR_CMNEXT_RELPATH);
            replace_string(buffer, size, offset, darwin_volume_relative_path(node));
        }
    }
    darwin_root_strip(node->guest);
    replace_string(buffer, size, attribute_offset(request, options, buffer, size, COMMON_ATTRIBUTE, ATTR_CMN_FULLPATH),
                   guest_display(node->guest));
    replace_string(buffer, size,
                   attribute_offset(request, options, buffer, size, EXTENDED_ATTRIBUTE, ATTR_CMNEXT_NOFIRMLINKPATH),
                   guest_display(node->guest));
}

static void path_to_host(void *buffer, size_t size, size_t offset) {
    attrreference_t ref;
    if (offset == 0) {
        return;
    }
    memcpy(&ref, (const char *)buffer + offset, sizeof(ref));
    size_t start = offset + (size_t)ref.attr_dataoffset;
    char host[PATH_MAX];
    if (start + ref.attr_length <= size && darwin_guest_path_alias((const char *)buffer + start, host)) {
        replace_string(buffer, size, offset, host);
    }
}

void darwin_attributes_to_host(const void *list, uint32_t options, void *buffer, size_t size) {
    path_to_host(buffer, size, attribute_offset(list, options, buffer, size, COMMON_ATTRIBUTE, ATTR_CMN_FULLPATH));
    path_to_host(buffer, size, attribute_offset(list, options, buffer, size, VOLUME_ATTRIBUTE, ATTR_VOL_MOUNTPOINT));
    path_to_host(buffer, size,
                 attribute_offset(list, options, buffer, size, EXTENDED_ATTRIBUTE, ATTR_CMNEXT_NOFIRMLINKPATH));
}

int shim_fgetattrlist(int fd, void *list, void *buffer, size_t size, unsigned int options) {
    DARWIN_NODE(node);
    const struct attrlist *request = list;
    bool extended = (options & FSOPT_ATTR_CMN_EXTENDED) != 0;
    bool need_path = (request->commonattr & (ATTR_CMN_NAME | ATTR_CMN_FULLPATH)) != 0 || request->volattr != 0 ||
                     (request->dirattr & ATTR_DIR_MOUNTSTATUS) != 0 ||
                     (extended && (request->forkattr & (ATTR_CMNEXT_RELPATH | ATTR_CMNEXT_NOFIRMLINKPATH)) != 0);
    bool need_mount =
        need_path || (!darwin_vfd_is_virtual(fd) &&
                      ((request->commonattr & (ATTR_CMN_DEVID | ATTR_CMN_FSID | ATTR_CMN_OWNERID | ATTR_CMN_GRPID |
                                               ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS | ATTR_CMN_USERACCESS)) != 0 ||
                       (extended && (request->forkattr & (ATTR_CMNEXT_REALDEVID | ATTR_CMNEXT_REALFSID)) != 0)));
    if (!darwin_fd_find(fd, &node, need_mount) ||
        darwin_node_ops(&node)->get_attributes(&node, fd, list, buffer, size, options) != 0) {
        return -1;
    }
    if (node.mount != nullptr) {
        attributes_set_owner(request, options, &node, fd, buffer, size);
    }
    if (need_path && node.mount != nullptr) {
        attributes_strip_root(request, options, &node, buffer, size);
    }
    return 0;
}
DARWIN_SHIM(fgetattrlist)

int shim_getattrlistat(int dirfd, const char *path, void *list, void *buffer, size_t size, unsigned long options) {
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at(dirfd, path, (options & FSOPT_NOFOLLOW) == 0, &node) ||
        !darwin_node_permits(&node, DARWIN_ACCESS_READ)) {
        return -1;
    }
    if (!node.exists) {
        errno = ENOENT;
        return -1;
    }
    if (darwin_node_ops(&node)->get_attributes(&node, -1, list, buffer, size, (uint32_t)options) != 0) {
        return -1;
    }
    attributes_set_owner(list, (uint32_t)options, &node, -1, buffer, size);
    attributes_strip_root(list, (uint32_t)options, &node, buffer, size);
    return 0;
}
DARWIN_SHIM(getattrlistat)

int shim_getattrlist(const char *path, void *list, void *buffer, size_t size, unsigned int options) {
    return shim_getattrlistat(AT_FDCWD, path, list, buffer, size, options);
}
DARWIN_SHIM(getattrlist)

// Replaces what the kernel knows about the entries with what the process sees.
static void entries_translate(int fd, const struct attrlist *list, char *buffer, int count, uint64_t options) {
    int saved = errno;
    struct attrlist request = *list;
    request.commonattr &= ~(attrgroup_t)ATTR_CMN_ERROR;
    uint32_t length;
    for (char *target = buffer; count > 0; --count, target += length) {
        memcpy(&length, target, sizeof(length));
        attribute_set_t present;
        memcpy(&present, target + sizeof(length), sizeof(present));
        if ((present.commonattr & ATTR_CMN_NAME) == 0) {
            continue;
        }
        size_t header = sizeof(length) + sizeof(present);
        attrgroup_t packed = (options & FSOPT_PACK_INVAL_ATTRS) != 0 ? list->commonattr : present.commonattr;
        size_t error_size = (packed & ATTR_CMN_ERROR) != 0 ? sizeof(uint32_t) : 0;
        size_t offset = header + error_size;
        attrreference_t name;
        memcpy(&name, target + offset, sizeof(name));
        size_t start = offset + (size_t)name.attr_dataoffset;
        size_t capacity = length - error_size;
        char *entry = malloc(capacity);
        uint32_t total = 0;
        if (entry != nullptr && shim_getattrlistat(fd, target + start, &request, entry, capacity,
                                                   options | FSOPT_NOFOLLOW | FSOPT_REPORT_FULLSIZE) == 0) {
            memcpy(&total, entry, sizeof(total));
        }
        if (total >= header && total <= capacity) {
            attribute_set_t returned;
            memcpy(&returned, entry + sizeof(length), sizeof(returned));
            if (error_size != 0) {
                returned.commonattr |= ATTR_CMN_ERROR;
                memset(target + header, 0, error_size);
            }
            memcpy(target + sizeof(length), &returned, sizeof(returned));
            memcpy(target + offset, entry + header, total - header);
            memset(target + total + error_size, 0, capacity - total);
        } else if ((present.commonattr & ATTR_CMN_FULLPATH) != 0 ||
                   (present.forkattr & (ATTR_CMNEXT_RELPATH | ATTR_CMNEXT_NOFIRMLINKPATH)) != 0) {
            attribute_set_t kept = {.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME};
            if (error_size != 0) {
                uint32_t error = total != 0 ? ERANGE : errno;
                kept.commonattr |= ATTR_CMN_ERROR;
                memcpy(target + header, &error, sizeof(error));
            }
            memcpy(target + sizeof(length), &kept, sizeof(kept));
            memset(target + offset + sizeof(name), 0, start - offset - sizeof(name));
            memset(target + start + name.attr_length, 0, length - start - name.attr_length);
        }
        free(entry);
    }
    errno = saved;
}

static int entries_read(int fd, const struct attrlist *list, char *buffer, size_t size, uint64_t options) {
    if ((list->commonattr & ATTR_CMN_NAME) == 0 || (list->commonattr & ATTR_CMN_RETURNED_ATTRS) == 0) {
        errno = EINVAL;
        return -1;
    }
    int saved = errno;
    char entries[4096];
    size_t used = 0;
    int count = 0;
    // Of the entry that comes next.
    off_t position;
    ssize_t length;
    while ((length = darwin_vfd_getdirentries(fd, entries, sizeof(entries), &position)) > 0) {
        const struct dirent *entry;
        for (ssize_t offset = 0; offset < length; offset += entry->d_reclen, position = (off_t)entry->d_seekoff) {
            entry = (const struct dirent *)(entries + offset);
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
                continue;
            }
            size_t left = size - used;
            uint32_t total = 0;
            errno = ERANGE;
            if (left > sizeof(total) && shim_getattrlistat(fd, entry->d_name, (void *)list, buffer + used, left,
                                                           options | FSOPT_NOFOLLOW) == 0) {
                memcpy(&total, buffer + used, sizeof(total));
                total = (total + 7u) & ~7u;
                errno = ERANGE;
            } else if (errno == ENOENT) {
                continue;
            }
            if (total == 0 || total > left) {
                int error = errno;
                darwin_vfd_lseek(fd, position, SEEK_SET);
                errno = count > 0 ? saved : error;
                return count > 0 ? count : -1;
            }
            memcpy(buffer + used, &total, sizeof(total));
            used += total;
            ++count;
        }
    }
    if (length < 0 && count == 0) {
        return -1;
    }
    errno = saved;
    return count;
}

static int shim_getattrlistbulk(int fd, void *list, void *buffer, size_t size, uint64_t options) {
    if (darwin_vfd_is_virtual(fd)) {
        return entries_read(fd, list, buffer, size, options);
    }
    int count = darwin_fd_visible(fd) ? getattrlistbulk(fd, list, buffer, size, options) : -1;
    if (count > 0) {
        entries_translate(fd, list, buffer, count, options);
    }
    return count;
}
DARWIN_SHIM(getattrlistbulk)

// MARK: - Owner and mode

static const uid_t keep_id = (uid_t)-1;

static int attr_change(const darwin_node *node, int fd, bool set_mode, mode_t mode, uid_t uid, gid_t gid) {
    const darwin_cred *cred = darwin_cred_current();
    bool root = cred->uid == 0;
    if (node->mount == nullptr) {
        if (set_mode) {
            return fchmod(fd, mode & ALLPERMS);
        }
        if (!root &&
            ((uid != keep_id && uid != cred->uid) || (gid != (gid_t)keep_id && !darwin_cred_member(cred, gid)))) {
            errno = EPERM;
            return -1;
        }
        return fchown(fd, keep_id, (gid_t)keep_id);
    }
    darwin_attr attr;
    darwin_meta_get(node->mount, fd, node->rel, &node->host, &attr);
    if (!root && cred->uid != attr.uid) {
        errno = EPERM;
        return -1;
    }
    if (!set_mode || uid != keep_id || gid != (gid_t)keep_id) {
        if (!root && ((uid != keep_id && uid != attr.uid) ||
                      (gid != (gid_t)keep_id && gid != attr.gid && !darwin_cred_member(cred, gid)))) {
            errno = EPERM;
            return -1;
        }
        attr.uid = uid == keep_id ? attr.uid : uid;
        attr.gid = gid == (gid_t)keep_id ? attr.gid : gid;
        if (!root) {
            attr.mode &= ~(S_ISUID | S_ISGID);
        }
    }
    if (set_mode) {
        if (!root && !S_ISDIR(attr.mode) && (mode & S_ISTXT) != 0) {
            errno = EFTYPE;
            return -1;
        }
        attr.mode = (attr.mode & S_IFMT) | (mode & ALLPERMS);
        if (!root && !darwin_cred_member(cred, attr.gid)) {
            attr.mode &= ~S_ISGID;
        }
    }
#ifdef DARWIN_WORKER
    int error;
    if (terminal_set_mode(node->guest, attr.mode & ACCESSPERMS, &error)) {
        return error ? shim_fail(error) : 0;
    }
#endif
    return darwin_node_ops(node)->set_attr(node, fd, &attr);
}

static bool path_writable(int dirfd, const char *path, int flags, const char *operation, darwin_node *node) {
    if (!darwin_node_resolve_at_flags(dirfd, path, flags, node)) {
        return false;
    }
    if (!node->exists) {
        errno = ENOENT;
        return false;
    }
    return darwin_node_writable(node, operation);
}

static int file_attr_change(int fd, bool set_mode, mode_t mode, uid_t uid, gid_t gid) {
    DARWIN_NODE(node);
    const char *operation = set_mode ? "file-write-mode" : "file-write-owner";
#ifdef DARWIN_WORKER
    char terminal[PATH_MAX];
    if (terminal_slave_path(fd, terminal, sizeof(terminal))) {
        if (!darwin_namespace_resolve(&darwin_runtime, terminal, false, &node) ||
            !darwin_node_writable(&node, operation)) {
            return -1;
        }
        return attr_change(&node, -1, set_mode, mode, uid, gid);
    }
#endif
    if (!darwin_fd_writable(fd, operation, &node)) {
        return -1;
    }
    return attr_change(&node, fd, set_mode, mode, uid, gid);
}

int shim_fchmod(int fd, mode_t mode) {
    return file_attr_change(fd, true, mode, keep_id, (gid_t)keep_id);
}
DARWIN_SHIM(fchmod)

int shim_fchown(int fd, uid_t owner, gid_t group) {
    return file_attr_change(fd, false, 0, owner, group);
}
DARWIN_SHIM(fchown)

int shim_fchmodat(int dirfd, const char *path, mode_t mode, int flags) {
    DARWIN_NODE(node);
    if (!path_writable(dirfd, path, flags, "file-write-mode", &node)) {
        return -1;
    }
    return attr_change(&node, -1, true, mode, keep_id, (gid_t)keep_id);
}
DARWIN_SHIM(fchmodat)

int shim_chmod(const char *path, mode_t mode) {
    return shim_fchmodat(AT_FDCWD, path, mode, 0);
}
DARWIN_SHIM(chmod)

int shim_lchmod(const char *path, mode_t mode) {
    return shim_fchmodat(AT_FDCWD, path, mode, AT_SYMLINK_NOFOLLOW);
}
DARWIN_SHIM(lchmod)

int shim_fchownat(int dirfd, const char *path, uid_t owner, gid_t group, int flags) {
    DARWIN_NODE(node);
    if (!path_writable(dirfd, path, flags, "file-write-owner", &node)) {
        return -1;
    }
    return attr_change(&node, -1, false, 0, owner, group);
}
DARWIN_SHIM(fchownat)

int shim_chown(const char *path, uid_t owner, gid_t group) {
    return shim_fchownat(AT_FDCWD, path, owner, group, 0);
}
DARWIN_SHIM(chown)

int shim_lchown(const char *path, uid_t owner, gid_t group) {
    return shim_fchownat(AT_FDCWD, path, owner, group, AT_SYMLINK_NOFOLLOW);
}
DARWIN_SHIM(lchown)

static int apply_filesec_security(const darwin_node *node, int fd, bool has_owner_uuid, const guid_t *owner_uuid,
                                  bool has_group_uuid, const guid_t *group_uuid, bool has_acl, acl_t acl) {
    const darwin_cred *cred = darwin_cred_current();
    if (cred->uid != 0 && node->mount != nullptr) {
        struct stat info;
        if (darwin_node_ops(node)->stat(node, fd, &info) != 0) {
            return -1;
        }
        if (cred->uid != info.st_uid) {
            errno = EPERM;
            return -1;
        }
    }
    if (!darwin_node_ops(node)->host_files) {
        uint8_t raw[KAUTH_FILESEC_SIZE(KAUTH_ACL_MAX_ENTRIES)];
        ssize_t length = darwin_image_get_filesec(node, 0, raw, sizeof(raw));
        if (length < 0) {
            return -1;
        }
        struct kauth_filesec *fsec = (struct kauth_filesec *)raw;
        if (length == 0) {
            memset(fsec, 0, KAUTH_FILESEC_SIZE(0));
            fsec->fsec_magic = KAUTH_FILESEC_MAGIC;
            fsec->fsec_entrycount = KAUTH_FILESEC_NOACL;
            length = (ssize_t)KAUTH_FILESEC_SIZE(0);
        }
        if (has_acl) {
            if (acl == nullptr || acl == _FILESEC_REMOVE_ACL) {
                fsec->fsec_entrycount = KAUTH_FILESEC_NOACL;
                fsec->fsec_flags = 0;
                length = (ssize_t)KAUTH_FILESEC_SIZE(0);
            } else {
                ssize_t acl_len = acl_size(acl);
                if (acl_len < (ssize_t)KAUTH_FILESEC_SIZE(0) || acl_len > (ssize_t)sizeof(raw)) {
                    errno = EINVAL;
                    return -1;
                }
                guid_t saved_owner = fsec->fsec_owner;
                guid_t saved_group = fsec->fsec_group;
                ssize_t copied = acl_copy_ext_native(raw, acl, acl_len);
                if (copied < (ssize_t)KAUTH_FILESEC_SIZE(0)) {
                    errno = EINVAL;
                    return -1;
                }
                fsec->fsec_owner = saved_owner;
                fsec->fsec_group = saved_group;
                length = copied;
            }
        }
        if (has_owner_uuid) {
            fsec->fsec_owner = *owner_uuid;
        }
        if (has_group_uuid) {
            fsec->fsec_group = *group_uuid;
        }
        return darwin_image_set_filesec(node, raw, (size_t)length);
    }
    filesec_t host_sec = filesec_init();
    if (host_sec == nullptr) {
        return -1;
    }
    int result = 0;
    if (has_owner_uuid && filesec_set_property(host_sec, FILESEC_UUID, owner_uuid) != 0) {
        result = -1;
    }
    if (result == 0 && has_group_uuid && filesec_set_property(host_sec, FILESEC_GRPUUID, group_uuid) != 0) {
        result = -1;
    }
    if (result == 0 && has_acl &&
        filesec_set_property(host_sec, FILESEC_ACL, acl == _FILESEC_REMOVE_ACL ? _FILESEC_REMOVE_ACL : &acl) != 0) {
        result = -1;
    }
    if (result == 0) {
        char host[PATH_MAX];
        result = fd >= 0                                             ? fchmodx_np(fd, host_sec)
                 : darwin_node_ops(node)->host_path(node, host) == 0 ? chmodx_np(host, host_sec)
                                                                     : -1;
    }
    int saved = errno;
    filesec_free(host_sec);
    errno = saved;
    return result;
}

static int apply_filesec(const darwin_node *node, int fd, filesec_t security, bool apply_mode) {
    if (security == nullptr) {
        return 0;
    }
    int entry_errno = errno;
    uid_t uid = keep_id;
    gid_t gid = (gid_t)keep_id;
    mode_t mode = 0;
    guid_t owner_uuid = {}, group_uuid = {};
    acl_t acl = nullptr;
    if (filesec_get_property(security, FILESEC_OWNER, &uid) != 0) {
        uid = keep_id;
    }
    if (filesec_get_property(security, FILESEC_GROUP, &gid) != 0) {
        gid = (gid_t)keep_id;
    }
    bool has_mode = apply_mode && filesec_get_property(security, FILESEC_MODE, &mode) == 0;
    bool has_owner_uuid = filesec_get_property(security, FILESEC_UUID, &owner_uuid) == 0;
    bool has_group_uuid = filesec_get_property(security, FILESEC_GRPUUID, &group_uuid) == 0;
    bool has_acl = filesec_get_property(security, FILESEC_ACL, &acl) == 0;
    int result = 0;
    if ((uid != keep_id || gid != (gid_t)keep_id || has_mode) && attr_change(node, fd, has_mode, mode, uid, gid) != 0) {
        result = -1;
    }
    if (result == 0 && (has_acl || has_owner_uuid || has_group_uuid)) {
        result =
            apply_filesec_security(node, fd, has_owner_uuid, &owner_uuid, has_group_uuid, &group_uuid, has_acl, acl);
    }
    int saved = result == 0 ? entry_errno : errno;
    if (has_acl && acl != nullptr && acl != _FILESEC_REMOVE_ACL) {
        acl_free(acl);
    }
    errno = saved;
    return result;
}

int shim_chmodx_np(const char *path, filesec_t security) {
    DARWIN_NODE(node);
    if (!path_writable(AT_FDCWD, path, 0, "file-write-mode", &node)) {
        return -1;
    }
    return apply_filesec(&node, -1, security, true);
}
DARWIN_SHIM(chmodx_np)

int shim_fchmodx_np(int fd, filesec_t security) {
    DARWIN_NODE(node);
    if (!darwin_fd_writable(fd, "file-write-mode", &node)) {
        return -1;
    }
    return apply_filesec(&node, fd, security, true);
}
DARWIN_SHIM(fchmodx_np)

static int fill_filesec(const darwin_node *node, int fd, const struct stat *info, filesec_t security) {
    if (security == nullptr) {
        return 0;
    }
    int entry_errno = errno;
    if (!darwin_node_ops(node)->host_files) {
        uint8_t raw[KAUTH_FILESEC_SIZE(KAUTH_ACL_MAX_ENTRIES)];
        ssize_t length = darwin_image_get_filesec(node, 0, raw, sizeof(raw));
        if (length < 0) {
            return -1;
        }
        filesec_set_property(security, FILESEC_OWNER, &info->st_uid);
        filesec_set_property(security, FILESEC_GROUP, &info->st_gid);
        filesec_set_property(security, FILESEC_MODE, &info->st_mode);
        static const guid_t none = {};
        if (length > 0) {
            const struct kauth_filesec *fsec = (const struct kauth_filesec *)raw;
            if (memcmp(&fsec->fsec_owner, &none, sizeof(none)) != 0) {
                filesec_set_property(security, FILESEC_UUID, &fsec->fsec_owner);
            } else {
                filesec_unset_property(security, FILESEC_UUID);
            }
            if (memcmp(&fsec->fsec_group, &none, sizeof(none)) != 0) {
                filesec_set_property(security, FILESEC_GRPUUID, &fsec->fsec_group);
            } else {
                filesec_unset_property(security, FILESEC_GRPUUID);
            }
            if (fsec->fsec_entrycount != 0 && fsec->fsec_entrycount != KAUTH_FILESEC_NOACL) {
                acl_t acl = acl_copy_int_native(raw);
                if (acl == nullptr) {
                    return -1;
                }
                int rc = filesec_set_property(security, FILESEC_ACL, &acl);
                int saved = errno;
                acl_free(acl);
                if (rc != 0) {
                    errno = saved;
                    return -1;
                }
            } else {
                filesec_unset_property(security, FILESEC_ACL);
            }
        } else {
            filesec_unset_property(security, FILESEC_UUID);
            filesec_unset_property(security, FILESEC_GRPUUID);
            filesec_unset_property(security, FILESEC_ACL);
        }
        errno = entry_errno;
        return 0;
    }
    struct stat host_sb;
    char host[PATH_MAX];
    int rc = fd >= 0                                             ? fstatx_np(fd, &host_sb, security)
             : darwin_node_ops(node)->host_path(node, host) == 0 ? lstatx_np(host, &host_sb, security)
                                                                 : -1;
    if (rc != 0) {
        return -1;
    }
    filesec_set_property(security, FILESEC_OWNER, &info->st_uid);
    filesec_set_property(security, FILESEC_GROUP, &info->st_gid);
    filesec_set_property(security, FILESEC_MODE, &info->st_mode);
    errno = entry_errno;
    return 0;
}

static int stat_extended_path(const char *path, bool follow, struct stat *info, filesec_t security) {
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at(AT_FDCWD, path, follow, &node) || darwin_node_stat(&node, info) != 0) {
        return -1;
    }
    return fill_filesec(&node, -1, info, security);
}

static int shim_statx_np(const char *path, struct stat *info, filesec_t security) {
    return stat_extended_path(path, true, info, security);
}
DARWIN_SHIM(statx_np)

static int shim_lstatx_np(const char *path, struct stat *info, filesec_t security) {
    return stat_extended_path(path, false, info, security);
}
DARWIN_SHIM(lstatx_np)

static int shim_fstatx_np(int fd, struct stat *info, filesec_t security) {
    if (shim_fstat(fd, info) != 0) {
        return -1;
    }
    if (security == nullptr) {
        return 0;
    }
    DARWIN_NODE(node);
    return darwin_fd_find(fd, &node, !darwin_vfd_is_virtual(fd)) ? fill_filesec(&node, fd, info, security) : -1;
}
DARWIN_SHIM(fstatx_np)

static mode_t filesec_mode(filesec_t security, mode_t fallback) {
    mode_t mode = fallback;
    return security != nullptr && filesec_get_property(security, FILESEC_MODE, &mode) == 0 ? mode : fallback;
}

static int shim_openx_np(const char *path, int flags, filesec_t security) {
    bool creates = (flags & O_CREAT) != 0 && shim_access(path, F_OK) != 0;
    int fd = shim_open(path, flags, filesec_mode(security, 0666));
    if (fd >= 0 && creates && security != nullptr) {
        DARWIN_NODE(node);
        if (!darwin_fd_find(fd, &node, !darwin_vfd_is_virtual(fd)) || apply_filesec(&node, fd, security, false) != 0) {
            int saved = errno;
            shim_close(fd);
            shim_unlink(path);
            errno = saved;
            return -1;
        }
    }
    return fd;
}
DARWIN_SHIM(openx_np)

static int shim_mkdirx_np(const char *path, filesec_t security) {
    int result = shim_mkdirat(AT_FDCWD, path, filesec_mode(security, 0777));
    if (result == 0 && security != nullptr) {
        DARWIN_NODE(node);
        if (!darwin_node_resolve_at(AT_FDCWD, path, false, &node) || !node.exists ||
            apply_filesec(&node, -1, security, false) != 0) {
            int saved = errno;
            shim_rmdir(path);
            errno = saved;
            return -1;
        }
    }
    return result;
}
DARWIN_SHIM(mkdirx_np)

static int shim_mkfifox_np(const char *path, filesec_t security) {
    int result = shim_mkfifoat(AT_FDCWD, path, filesec_mode(security, 0666));
    if (result == 0 && security != nullptr) {
        DARWIN_NODE(node);
        if (!darwin_node_resolve_at(AT_FDCWD, path, false, &node) || !node.exists ||
            apply_filesec(&node, -1, security, false) != 0) {
            int saved = errno;
            shim_unlink(path);
            errno = saved;
            return -1;
        }
    }
    return result;
}
DARWIN_SHIM(mkfifox_np)

// MARK: - Times

static bool times_permitted(darwin_node *node, int fd, const struct timespec times[2]) {
    const darwin_cred *cred = darwin_cred_current();
    if (cred->uid == 0 || node->mount == nullptr) {
        return true;
    }
    darwin_attr attr;
    darwin_meta_get(node->mount, fd, node->rel, &node->host, &attr);
    if (cred->uid == attr.uid) {
        return true;
    }
    bool now = times == nullptr || (times[0].tv_nsec == UTIME_NOW && times[1].tv_nsec == UTIME_NOW);
    if (now && darwin_cred_permits(cred, &attr, W_OK, true)) {
        return true;
    }
    errno = now ? EACCES : EPERM;
    return false;
}

int shim_futimens(int fd, const struct timespec times[2]) {
    DARWIN_NODE(node);
    if (!darwin_fd_writable(fd, "file-write-times", &node) || !times_permitted(&node, fd, times)) {
        return -1;
    }
    return darwin_node_ops(&node)->set_times(&node, fd, times);
}
DARWIN_SHIM(futimens)

static const struct timespec *timespecs_from(const struct timeval times[2], struct timespec out[2]) {
    if (times == nullptr) {
        return nullptr;
    }
    for (int index = 0; index < 2; ++index) {
        out[index] = (struct timespec){.tv_sec = times[index].tv_sec, .tv_nsec = (long)times[index].tv_usec * 1000};
    }
    return out;
}

int shim_futimes(int fd, const struct timeval times[2]) {
    struct timespec converted[2];
    return shim_futimens(fd, timespecs_from(times, converted));
}
DARWIN_SHIM(futimes)

int shim_utimensat(int dirfd, const char *path, const struct timespec times[2], int flags) {
    DARWIN_NODE(node);
    if (!path_writable(dirfd, path, flags, "file-write-times", &node) || !times_permitted(&node, -1, times)) {
        return -1;
    }
    return darwin_node_ops(&node)->set_times(&node, -1, times);
}
DARWIN_SHIM(utimensat)

int shim_utimes(const char *path, const struct timeval times[2]) {
    struct timespec converted[2];
    return shim_utimensat(AT_FDCWD, path, timespecs_from(times, converted), 0);
}
DARWIN_SHIM(utimes)

int shim_lutimes(const char *path, const struct timeval times[2]) {
    struct timespec converted[2];
    return shim_utimensat(AT_FDCWD, path, timespecs_from(times, converted), AT_SYMLINK_NOFOLLOW);
}
DARWIN_SHIM(lutimes)

int shim_utime(const char *path, const struct utimbuf *times) {
    struct timespec converted[2];
    if (times != nullptr) {
        converted[0] = (struct timespec){.tv_sec = times->actime};
        converted[1] = (struct timespec){.tv_sec = times->modtime};
    }
    return shim_utimensat(AT_FDCWD, path, times == nullptr ? nullptr : converted, 0);
}
DARWIN_SHIM(utime)

// MARK: - Flags

static bool owner_permitted(const darwin_node *node, int fd) {
    const darwin_cred *cred = darwin_cred_current();
    if (cred->uid == 0 || node->mount == nullptr) {
        return true;
    }
    darwin_attr attr;
    darwin_meta_get(node->mount, fd, node->rel, &node->host, &attr);
    if (cred->uid != attr.uid) {
        errno = EPERM;
        return false;
    }
    return true;
}

static int set_flags(const darwin_node *node, int fd, uint32_t flags) {
    if (node->mount != nullptr && darwin_cred_current()->uid != 0 &&
        ((flags ^ node->host.st_flags) & SF_SETTABLE & ~(uint32_t)SF_DATALESS) != 0) {
        errno = EPERM;
        return -1;
    }
    return darwin_node_ops(node)->set_flags(node, fd, flags);
}

int shim_fchflags(int fd, unsigned int flags) {
    DARWIN_NODE(node);
    return darwin_fd_writable(fd, "file-write-flags", &node) && owner_permitted(&node, fd) ? set_flags(&node, fd, flags)
                                                                                           : -1;
}
DARWIN_SHIM(fchflags)

static int flags_change(int dirfd, const char *path, bool follow, unsigned int flags) {
    DARWIN_NODE(node);
    return darwin_node_lookup(dirfd, path, follow, DARWIN_ACCESS_OWNER, &node) ? set_flags(&node, -1, flags) : -1;
}

int shim_chflags(const char *path, unsigned int flags) {
    return flags_change(AT_FDCWD, path, true, flags);
}
DARWIN_SHIM(chflags)

int shim_lchflags(const char *path, unsigned int flags) {
    return flags_change(AT_FDCWD, path, false, flags);
}
DARWIN_SHIM(lchflags)

int shim_fchflagsat(int dirfd, const char *path, uint32_t flags, int at_flags) {
    return flags_change(dirfd, path, (at_flags & AT_SYMLINK_NOFOLLOW) == 0, flags);
}
DARWIN_SHIM(fchflagsat)

// MARK: - Setting attributes

// Host files keep the owner and mode together with a flag, so that each change needs the outcome of the one before.
static int reload(darwin_node *node, int fd) {
    if (!node->mount->ops->host_files) {
        return 0;
    }
    darwin_at at = darwin_node_location(node);
    return fd >= 0 ? fstat(fd, &node->host) : fstatat(at.fd, at.name, &node->host, AT_SYMLINK_NOFOLLOW);
}

// Changes the owner, mode and flags as their own calls do, and leaves the other attributes to the volume.
static int set_attributes(const darwin_node *node, int fd, const struct attrlist *list, const void *buffer, size_t size,
                          uint32_t options) {
    static const attrgroup_t own = ATTR_CMN_OWNERID | ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS;
    if (list->bitmapcount != ATTR_BIT_MAP_COUNT || (list->commonattr & ~ATTR_CMN_SETMASK) != 0 ||
        (list->volattr & ~ATTR_VOL_SETMASK) != 0 || (list->dirattr | list->fileattr | list->forkattr) != 0) {
        errno = EINVAL;
        return -1;
    }
    if (node->mount == nullptr || (list->commonattr & own) == 0) {
        return darwin_node_ops(node)->set_attributes(node, fd, (struct attrlist *)list, (void *)buffer, size, options);
    }

    size_t start = 0;
    for (attrgroup_t bit = ATTR_CMN_SCRIPT; bit < ATTR_CMN_OWNERID; bit <<= 1) {
        if ((list->commonattr & bit) != 0) {
            start += bit == ATTR_CMN_SCRIPT     ? sizeof(text_encoding_t)
                     : bit == ATTR_CMN_FNDRINFO ? 32
                                                : sizeof(struct timespec);
        }
    }
    uint32_t values[4] = {keep_id, (gid_t)keep_id};
    size_t length = 0;
    for (size_t i = 0; i < 4; ++i) {
        if ((list->commonattr & ((attrgroup_t)ATTR_CMN_OWNERID << i)) == 0) {
            continue;
        }
        if (start + length + sizeof(values[i]) > size) {
            errno = EINVAL;
            return -1;
        }
        memcpy(&values[i], (const uint8_t *)buffer + start + length, sizeof(values[i]));
        length += sizeof(values[i]);
    }

    bool flags = (list->commonattr & ATTR_CMN_FLAGS) != 0;
    // Otherwise they would stop the changes that come with them.
    bool flags_first = (node->host.st_flags & (UF_IMMUTABLE | SF_IMMUTABLE | UF_APPEND | SF_APPEND)) != 0;
    if (flags && flags_first && set_flags(node, fd, values[3]) != 0) {
        return -1;
    }
    struct attrlist others = *list;
    others.commonattr &= ~own;
    if (others.commonattr != 0 || others.volattr != 0) {
        // References are relative to themselves and so stay right.
        uint8_t *kept = malloc(size - length + 1);
        if (kept == nullptr) {
            return -1;
        }
        memcpy(kept, buffer, start);
        memcpy(kept + start, (const uint8_t *)buffer + start + length, size - start - length);
        int result = darwin_node_ops(node)->set_attributes(node, fd, &others, kept, size - length, options);
        int saved = errno;
        free(kept);
        errno = saved;
        if (result != 0) {
            return -1;
        }
    }
    bool mode = (list->commonattr & ATTR_CMN_ACCESSMASK) != 0;
    if (mode || values[0] != keep_id || values[1] != (gid_t)keep_id) {
        darwin_node changed = *node;
        if (reload(&changed, fd) != 0 ||
            attr_change(&changed, fd, mode, (mode_t)values[2], values[0], values[1]) != 0) {
            return -1;
        }
    }
    if (flags && !flags_first) {
        darwin_node changed = *node;
        return reload(&changed, fd) == 0 ? set_flags(&changed, fd, values[3]) : -1;
    }
    return 0;
}

int shim_fsetattrlist(int fd, void *list, void *buffer, size_t size, unsigned int options) {
    DARWIN_NODE(node);
    return darwin_fd_writable(fd, "file-write-flags", &node) && owner_permitted(&node, fd)
               ? set_attributes(&node, fd, list, buffer, size, options)
               : -1;
}
DARWIN_SHIM(fsetattrlist)

int shim_setattrlistat(int dirfd, const char *path, void *list, void *buffer, size_t size, uint32_t options) {
    DARWIN_NODE(node);
    return darwin_node_lookup(dirfd, path, (options & FSOPT_NOFOLLOW) == 0, DARWIN_ACCESS_OWNER, &node)
               ? set_attributes(&node, -1, list, buffer, size, options)
               : -1;
}
DARWIN_SHIM(setattrlistat)

int shim_setattrlist(const char *path, void *list, void *buffer, size_t size, unsigned int options) {
    return shim_setattrlistat(AT_FDCWD, path, list, buffer, size, options);
}
DARWIN_SHIM(setattrlist)
