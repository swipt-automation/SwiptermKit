#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/root.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/descriptors.h"
#include "shared/metadata.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/time.h>
#include <unistd.h>
#include <utime.h>
#ifdef DARWIN_WORKER
#include "worker/terminal.h"
#endif

// MARK: - Attribute lists

static void fullpath_attributes(const struct attrlist *request, unsigned int options, const char *guest, void *buffer,
                                size_t size) {
    if ((request->commonattr & ATTR_CMN_FULLPATH) == 0 || size < sizeof(uint32_t)) {
        return;
    }
    uint32_t total;
    memcpy(&total, buffer, sizeof(total));
    size_t valid = total < size ? total : size;
    size_t offset = sizeof(uint32_t);
    attrgroup_t present = request->commonattr;
    if ((present & ATTR_CMN_RETURNED_ATTRS) != 0) {
        if (offset + sizeof(attribute_set_t) > valid) {
            return;
        }
        attribute_set_t returned;
        memcpy(&returned, (const char *)buffer + offset, sizeof(returned));
        present = returned.commonattr;
        offset += sizeof(attribute_set_t);
        if ((present & ATTR_CMN_FULLPATH) == 0) {
            return;
        }
    }
    static const uint8_t common_sizes[27] = {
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
    };
    for (unsigned bit = 0; bit < 27; ++bit) {
        if ((present & (1u << bit)) != 0) {
            offset += bit == 20 && (options & FSOPT_ATTR_CMN_EXTENDED) != 0 ? sizeof(uint32_t) : common_sizes[bit];
        }
    }
    if (offset + sizeof(attrreference_t) > valid) {
        return;
    }
    attrreference_t ref;
    memcpy(&ref, (const char *)buffer + offset, sizeof(ref));
    if (ref.attr_dataoffset <= 0) {
        return;
    }
    size_t target = offset + (size_t)ref.attr_dataoffset;
    size_t length = strlen(guest) + 1;
    size_t old_padded = (ref.attr_length + 3u) & ~3u;
    size_t new_padded = (length + 3u) & ~3u;
    size_t aligned_total = (total + 3u) & ~3u;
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
        strlcpy((char *)buffer + target, guest, size - target);
    }
}

int shim_fgetattrlist(int fd, void *list, void *buffer, size_t size, unsigned int options) {
    if (!darwin_fd_visible(fd) || fgetattrlist(fd, list, buffer, size, options) != 0) {
        return -1;
    }
    const struct attrlist *request = list;
    if ((request->commonattr & ATTR_CMN_FULLPATH) != 0) {
        DARWIN_NODE(node);
        if (darwin_fd_resolve(fd, &node)) {
            darwin_root_strip(node.guest);
            fullpath_attributes(request, options, guest_display(node.guest), buffer, size);
        }
    }
    return 0;
}
DARWIN_SHIM(fgetattrlist)

int shim_getattrlistat(int dirfd, const char *path, void *list, void *buffer, size_t size, unsigned long options) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!darwin_node_lookup_host(dirfd, path, (options & FSOPT_NOFOLLOW) == 0, DARWIN_ACCESS_READ, &node, host)) {
        return -1;
    }
    if (getattrlist(host, list, buffer, size, (unsigned int)options | FSOPT_NOFOLLOW) != 0) {
        return -1;
    }
    darwin_root_strip(node.guest);
    fullpath_attributes(list, (unsigned int)options, guest_display(node.guest), buffer, size);
    return 0;
}
DARWIN_SHIM(getattrlistat)

int shim_getattrlist(const char *path, void *list, void *buffer, size_t size, unsigned int options) {
    return shim_getattrlistat(AT_FDCWD, path, list, buffer, size, options);
}
DARWIN_SHIM(getattrlist)

int shim_fsetattrlist(int fd, void *list, void *buffer, size_t size, unsigned int options) {
    DARWIN_NODE(node);
    return darwin_fd_writable(fd, "file-write-flags", &node) ? fsetattrlist(fd, list, buffer, size, options) : -1;
}
DARWIN_SHIM(fsetattrlist)

int shim_setattrlistat(int dirfd, const char *path, void *list, void *buffer, size_t size, uint32_t options) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!darwin_node_lookup_host(dirfd, path, (options & FSOPT_NOFOLLOW) == 0, DARWIN_ACCESS_OWNER, &node, host)) {
        return -1;
    }
    return setattrlist(host, list, buffer, size, options | FSOPT_NOFOLLOW);
}
DARWIN_SHIM(setattrlistat)

int shim_setattrlist(const char *path, void *list, void *buffer, size_t size, unsigned int options) {
    return shim_setattrlistat(AT_FDCWD, path, list, buffer, size, options);
}
DARWIN_SHIM(setattrlist)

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
    if (set_mode) {
        if (!root && !S_ISDIR(attr.mode) && (mode & S_ISTXT) != 0) {
            errno = EFTYPE;
            return -1;
        }
        attr.mode = (attr.mode & S_IFMT) | (mode & ALLPERMS);
        if (!root && !darwin_cred_member(cred, attr.gid)) {
            attr.mode &= ~S_ISGID;
        }
    } else {
        if (!root &&
            ((uid != keep_id && uid != attr.uid) || (gid != (gid_t)keep_id && !darwin_cred_member(cred, gid)))) {
            errno = EPERM;
            return -1;
        }
        attr.uid = uid == keep_id ? attr.uid : uid;
        attr.gid = gid == (gid_t)keep_id ? attr.gid : gid;
        if (!root) {
            attr.mode &= ~(S_ISUID | S_ISGID);
        }
    }
#ifdef DARWIN_WORKER
    int error;
    if (terminal_set_mode(node->guest, attr.mode & ACCESSPERMS, &error)) {
        return error ? shim_fail(error) : 0;
    }
#endif
    return darwin_meta_set(node->mount, fd, node->rel, &node->host, &attr);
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
    if (!darwin_fd_writable(fd, operation, &node) || (node.mount != nullptr && fstat(fd, &node.host) != 0)) {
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

int shim_chmodx_np(const char *path, filesec_t security) {
    (void)path;
    (void)security;
    errno = ENOTSUP;
    return -1;
}
DARWIN_SHIM(chmodx_np)

int shim_fchmodx_np(int fd, filesec_t security) {
    (void)fd;
    (void)security;
    errno = ENOTSUP;
    return -1;
}
DARWIN_SHIM(fchmodx_np)

// MARK: - Times

static bool times_permitted(darwin_node *node, int fd, const struct timespec times[2]) {
    const darwin_cred *cred = darwin_cred_current();
    if (cred->uid == 0 || node->mount == nullptr) {
        return true;
    }
    if (fd >= 0 && fstat(fd, &node->host) != 0) {
        return false;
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
    return futimens(fd, times);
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
    darwin_at at = darwin_node_location(&node);
    return utimensat(at.fd, at.name, times, AT_SYMLINK_NOFOLLOW);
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

int shim_fchflags(int fd, unsigned int flags) {
    DARWIN_NODE(node);
    if (!darwin_fd_writable(fd, "file-write-flags", &node)) {
        return -1;
    }
    if (node.mount == nullptr) {
        return fchflags(fd, flags);
    }
    if (fstat(fd, &node.host) != 0) {
        return -1;
    }
    const darwin_cred *cred = darwin_cred_current();
    if (cred->uid != 0) {
        darwin_attr attr;
        darwin_meta_get(node.mount, fd, node.rel, &node.host, &attr);
        if (cred->uid != attr.uid) {
            errno = EPERM;
            return -1;
        }
    }
    uint32_t hidden = darwin_meta_hidden_flags();
    return fchflags(fd, (flags & ~hidden) | (node.host.st_flags & hidden));
}
DARWIN_SHIM(fchflags)

static int flags_change(int dirfd, const char *path, bool follow, unsigned int flags) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!darwin_node_lookup_host(dirfd, path, follow, DARWIN_ACCESS_OWNER, &node, host)) {
        return -1;
    }
    uint32_t hidden = darwin_meta_hidden_flags();
    return lchflags(host, (flags & ~hidden) | (node.host.st_flags & hidden));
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
