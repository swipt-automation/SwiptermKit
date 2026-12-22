#include "darwin_namespace.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/fat.h>
#include <nl_types.h>
#include <paths.h>
#include <util.h>
#include <stdlib.h>
#include <string.h>
#include <copyfile.h>
#include <db.h>
#include <ndbm.h>
#include <dlfcn.h>
#include <removefile.h>
#include <glob.h>
#include <sys/acl.h>
#include <sys/clonefile.h>
#include <sys/xattr.h>
#include <utime.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

enum : int {
    // Private in <sys/fcntl.h>; rm(1) removes directories with it.
    AT_REMOVEDIR_DATALESS = 0x0100,
};

// MARK: - Open and close

int shim_openat(int dirfd, const char *path, int flags, ...) {
    mode_t mode = 0;
    if ((flags & O_CREAT) != 0) {
        va_list arguments;
        va_start(arguments, flags);
        mode = (mode_t)va_arg(arguments, int);
        va_end(arguments);
    }
    return darwin_open_at(dirfd, path, flags, mode);
}
DARWIN_SHIM(openat)

int shim_open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if ((flags & O_CREAT) != 0) {
        va_list arguments;
        va_start(arguments, flags);
        mode = (mode_t)va_arg(arguments, int);
        va_end(arguments);
    }
    return darwin_open_at(AT_FDCWD, path, flags, mode);
}
DARWIN_SHIM(open)

int shim_creat(const char *path, mode_t mode) {
    return darwin_open_at(AT_FDCWD, path, O_WRONLY | O_CREAT | O_TRUNC, mode);
}
DARWIN_SHIM(creat)

int shim_opendev(char *path, int flags, int device_flags, char **real_path) {
    static char opendev_path[PATH_MAX];
    if (real_path != nullptr) {
        *real_path = path;
    }
    if (strchr(path, '/') != nullptr) {
        return darwin_open_at(AT_FDCWD, path, flags, 0);
    }
    const char *prefix = (device_flags & OPENDEV_BLCK) != 0 ? "" : "r";
    int fd = -1;
    errno = ENOENT;
    if ((device_flags & OPENDEV_PART) != 0) {
        if (snprintf(opendev_path, PATH_MAX, "%s%s%s", _PATH_DEV, prefix, path) >= PATH_MAX) {
            errno = ENAMETOOLONG;
        } else {
            char *slice;
            while ((slice = strrchr(opendev_path, 's')) != nullptr && slice > opendev_path &&
                   isdigit((unsigned char)slice[-1])) {
                *slice = '\0';
            }
            fd = darwin_open_at(AT_FDCWD, opendev_path, flags, 0);
            if (real_path != nullptr) {
                *real_path = opendev_path;
            }
        }
    }
    if (fd == -1 && errno == ENOENT) {
        if (snprintf(opendev_path, PATH_MAX, "%s%s%s", _PATH_DEV, prefix, path) >= PATH_MAX) {
            errno = ENAMETOOLONG;
        } else {
            fd = darwin_open_at(AT_FDCWD, opendev_path, flags, 0);
            if (real_path != nullptr) {
                *real_path = opendev_path;
            }
        }
    }
    return fd;
}
DARWIN_SHIM(opendev)

// Rewrites ATTR_CMN_FULLPATH in a getattrlist(2) buffer to report the guest path.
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
            fullpath_attributes(request, options, guest_display(node.guest), buffer, size);
        }
    }
    return 0;
}
DARWIN_SHIM(fgetattrlist)

static bool node_writable(const darwin_node *node, const char *operation) {
    if ((node->mount->options.flags & MNT_RDONLY) != 0) {
        errno = EROFS;
        return false;
    }
    return darwin_sandbox_permits(operation, node->guest);
}

static bool fd_writable(int fd, const char *operation, darwin_node *node) {
    return darwin_fd_visible(fd) && (!darwin_fd_resolve(fd, node) || node_writable(node, operation));
}

// MARK: - Attributes

static const uid_t keep_id = (uid_t)-1;

static int attr_change(const darwin_node *node, int fd, bool set_mode, mode_t mode, uid_t uid, gid_t gid) {
    const darwin_cred *cred = darwin_cred_current();
    bool root = cred->uid == 0;
    if (node->mount == nullptr) {
        if (set_mode) {
            return fchmod(fd, mode & ALLPERMS);
        }
        if (!root && ((uid != keep_id && uid != cred->uid) || (gid != (gid_t)keep_id && !darwin_cred_member(cred, gid)))) {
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
        if (!root && ((uid != keep_id && uid != attr.uid) || (gid != (gid_t)keep_id && !darwin_cred_member(cred, gid)))) {
            errno = EPERM;
            return -1;
        }
        attr.uid = uid == keep_id ? attr.uid : uid;
        attr.gid = gid == (gid_t)keep_id ? attr.gid : gid;
        if (!root) {
            attr.mode &= ~(S_ISUID | S_ISGID);
        }
    }
    return darwin_meta_set(node->mount, fd, node->rel, &node->host, &attr);
}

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

// Gives a file that a copy or clone just wrote the owner that the copy would get on macOS: the source's for root,
// which `source` (nullable) holds, and otherwise the current process, which does not take over set-ID bits.
static int copy_claim(const darwin_mount *mount, int fd, const char *rel, const darwin_attr *source,
                      copyfile_flags_t flags) {
    const darwin_cred *cred = darwin_cred_current();
    bool copy_mode = source != nullptr && (flags & COPYFILE_STAT) != 0 &&
                     (flags & (COPYFILE_PACK | COPYFILE_UNPACK)) == 0;
    struct stat info;
    if ((fd >= 0 ? fstat(fd, &info) : fstatat(mount->fd, rel, &info, AT_SYMLINK_NOFOLLOW)) != 0) {
        return copy_mode ? -1 : 0;
    }
    darwin_attr attr;
    darwin_meta_get(mount, fd, rel, &info, &attr);
    if (copy_mode) {
        attr.mode = (attr.mode & ~ACCESSPERMS) | (source->mode & ACCESSPERMS);
    }
    if (cred->uid == 0) {
        if (source == nullptr) {
            return 0;
        }
        attr.uid = source->uid;
        attr.gid = source->gid;
    } else {
        attr.uid = cred->uid;
        if (!darwin_cred_member(cred, attr.gid)) {
            attr.gid = cred->groups[0];
        }
        attr.mode &= ~(S_ISUID | S_ISGID);
    }
    int result = darwin_meta_set(mount, fd, rel, &info, &attr);
    return copy_mode ? result : 0;
}

static int file_attr_change(int fd, bool set_mode, mode_t mode, uid_t uid, gid_t gid) {
    DARWIN_NODE(node);
    if (!fd_writable(fd, set_mode ? "file-write-mode" : "file-write-owner", &node) ||
        (node.mount != nullptr && fstat(fd, &node.host) != 0)) {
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

int shim_futimens(int fd, const struct timespec times[2]) {
    DARWIN_NODE(node);
    if (!fd_writable(fd, "file-write-times", &node) || !times_permitted(&node, fd, times)) {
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

int shim_fchflags(int fd, unsigned int flags) {
    DARWIN_NODE(node);
    if (!fd_writable(fd, "file-write-flags", &node)) {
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

int shim_fsetattrlist(int fd, void *list, void *buffer, size_t size, unsigned int options) {
    DARWIN_NODE(node);
    return fd_writable(fd, "file-write-flags", &node) ? fsetattrlist(fd, list, buffer, size, options) : -1;
}
DARWIN_SHIM(fsetattrlist)

// MARK: - Path operations

// Resolves `path` and checks that the current process may perform `access` on the node, giving where host *at() calls
// find it.
static bool node_at(int dirfd, const char *path, bool follow, darwin_access access, darwin_node *node, darwin_at *at) {
    return darwin_node_resolve_at(dirfd, path, follow, node) && darwin_node_at(node, access, at);
}

// node_at, also giving the host path for host calls that take no directory descriptor. Symbolic links before the
// last component are already followed, so those calls must not follow the last one either.
static bool node_host(int dirfd, const char *path, bool follow, darwin_access access, darwin_node *node,
                      char host[PATH_MAX]) {
    darwin_at at;
    return node_at(dirfd, path, follow, access, node, &at) && darwin_node_host_path(node, host) == 0;
}

#define HOST_OR_FAIL(dirfd, path, follow, access)                                                                      \
    DARWIN_NODE(node);                                                                                                  \
    char host[PATH_MAX];                                                                                               \
    if (!node_host(dirfd, path, follow, access, &node, host)) {                                                        \
        return -1;                                                                                                     \
    }

static bool path_writable(int dirfd, const char *path, int flags, const char *operation, darwin_node *node) {
    if (!darwin_node_resolve_at_flags(dirfd, path, flags, node)) {
        return false;
    }
    if (!node->exists) {
        errno = ENOENT;
        return false;
    }
    return node_writable(node, operation);
}

// Gives a node that the current process just created its guest owner and permissions.
static void node_created(const darwin_node *node, mode_t mode) {
    darwin_attr attr = {.uid = darwin_cred_current()->uid, .gid = node->parent.gid, .mode = mode};
    struct stat info;
    if (fstatat(node->mount->fd, node->rel, &info, AT_SYMLINK_NOFOLLOW) == 0) {
        attr.mode &= info.st_mode | S_ISUID | S_ISGID | S_ISVTX;
        darwin_meta_set(node->mount, -1, node->rel, &info, &attr);
    }
}

int shim_fstatat(int dirfd, const char *path, struct stat *info, int flags) {
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at_flags(dirfd, path, flags, &node)) {
        return -1;
    }
    return darwin_node_stat(&node, info);
}
DARWIN_SHIM(fstatat)

int shim_stat(const char *path, struct stat *info) {
    return shim_fstatat(AT_FDCWD, path, info, 0);
}
DARWIN_SHIM(stat)

int shim_lstat(const char *path, struct stat *info) {
    return shim_fstatat(AT_FDCWD, path, info, AT_SYMLINK_NOFOLLOW);
}
DARWIN_SHIM(lstat)

int shim_statfs(const char *path, struct statfs *info) {
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at(AT_FDCWD, path, true, &node)) {
        return -1;
    }
    return darwin_node_statfs(&node, info);
}
DARWIN_SHIM(statfs)
DARWIN_SHIM_AS(stat64, shim_stat)
DARWIN_SHIM_AS(lstat64, shim_lstat)
DARWIN_SHIM_AS(fstatat64, shim_fstatat)
DARWIN_SHIM_AS(statfs64, shim_statfs)

int shim_fsctlat(int dirfd, const char *path, unsigned long command, void *data, unsigned int options) {
    HOST_OR_FAIL(dirfd, path, (options & FSOPT_NOFOLLOW) == 0, DARWIN_ACCESS_READ);
    return fsctl(host, command, data, options | FSOPT_NOFOLLOW);
}
DARWIN_SHIM(fsctlat)

int shim_fsctl(const char *path, unsigned long command, void *data, unsigned int options) {
    return shim_fsctlat(AT_FDCWD, path, command, data, options);
}
DARWIN_SHIM(fsctl)

int shim_ffsctl(int fd, unsigned long command, void *data, unsigned int options) {
    return darwin_fd_visible(fd) ? ffsctl(fd, command, data, options) : -1;
}
DARWIN_SHIM(ffsctl)

long shim_pathconf(const char *path, int name) {
    HOST_OR_FAIL(AT_FDCWD, path, true, DARWIN_ACCESS_READ);
    return pathconf(host, name);
}
DARWIN_SHIM(pathconf)

int shim_getattrlistat(int dirfd, const char *path, void *list, void *buffer, size_t size, unsigned long options) {
    HOST_OR_FAIL(dirfd, path, (options & FSOPT_NOFOLLOW) == 0, DARWIN_ACCESS_READ);
    if (getattrlist(host, list, buffer, size, (unsigned int)options | FSOPT_NOFOLLOW) != 0) {
        return -1;
    }
    fullpath_attributes(list, (unsigned int)options, guest_display(node.guest), buffer, size);
    return 0;
}
DARWIN_SHIM(getattrlistat)

int shim_getattrlist(const char *path, void *list, void *buffer, size_t size, unsigned int options) {
    return shim_getattrlistat(AT_FDCWD, path, list, buffer, size, options);
}
DARWIN_SHIM(getattrlist)

int shim_setattrlistat(int dirfd, const char *path, void *list, void *buffer, size_t size, uint32_t options) {
    HOST_OR_FAIL(dirfd, path, (options & FSOPT_NOFOLLOW) == 0, DARWIN_ACCESS_OWNER);
    return setattrlist(host, list, buffer, size, options | FSOPT_NOFOLLOW);
}
DARWIN_SHIM(setattrlistat)

int shim_setattrlist(const char *path, void *list, void *buffer, size_t size, unsigned int options) {
    return shim_setattrlistat(AT_FDCWD, path, list, buffer, size, options);
}
DARWIN_SHIM(setattrlist)

int shim_faccessat(int dirfd, const char *path, int mode, int flags) {
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at_flags(dirfd, path, flags, &node)) {
        return -1;
    }
    return darwin_node_access(&node, mode, (flags & AT_EACCESS) != 0);
}
DARWIN_SHIM(faccessat)

int shim_access(const char *path, int mode) {
    return shim_faccessat(AT_FDCWD, path, mode, 0);
}
DARWIN_SHIM(access)

int shim_unlinkat(int dirfd, const char *path, int flags) {
    DARWIN_NODE(node);
    darwin_at at;
    if (!node_at(dirfd, path, false, DARWIN_ACCESS_REMOVE, &node, &at)) {
        return -1;
    }
    return unlinkat(at.fd, at.name, flags & (AT_REMOVEDIR | AT_REMOVEDIR_DATALESS));
}
DARWIN_SHIM(unlinkat)

int shim_unlink(const char *path) {
    return shim_unlinkat(AT_FDCWD, path, 0);
}
DARWIN_SHIM(unlink)

int shim_rmdir(const char *path) {
    return shim_unlinkat(AT_FDCWD, path, AT_REMOVEDIR);
}
DARWIN_SHIM(rmdir)

int shim_remove(const char *path) {
    DARWIN_NODE(node);
    darwin_at at;
    if (!node_at(AT_FDCWD, path, false, DARWIN_ACCESS_REMOVE, &node, &at)) {
        return -1;
    }
    return unlinkat(at.fd, at.name, S_ISDIR(node.host.st_mode) ? AT_REMOVEDIR : 0);
}
DARWIN_SHIM(remove)

int shim_mkdirat(int dirfd, const char *path, mode_t mode) {
    DARWIN_NODE(node);
    darwin_at at;
    if (!node_at(dirfd, path, false, DARWIN_ACCESS_CREATE, &node, &at)) {
        return -1;
    }
    mode_t guest_mode = S_IFDIR | (mode & ALLPERMS);
    if (mkdirat(at.fd, at.name, darwin_meta_host_mode(guest_mode)) != 0) {
        return -1;
    }
    node_created(&node, guest_mode);
    return 0;
}
DARWIN_SHIM(mkdirat)

int shim_mkdir(const char *path, mode_t mode) {
    return shim_mkdirat(AT_FDCWD, path, mode);
}
DARWIN_SHIM(mkdir)

int shim_mkfifoat(int dirfd, const char *path, mode_t mode) {
    DARWIN_NODE(node);
    darwin_at at;
    if (!node_at(dirfd, path, false, DARWIN_ACCESS_CREATE, &node, &at)) {
        return -1;
    }
    mode_t guest_mode = S_IFIFO | (mode & ALLPERMS);
    mode_t host_mode = darwin_meta_host_mode(guest_mode);
    if (__builtin_available(iOS 16, *)) {
        if (mkfifoat(at.fd, at.name, host_mode) != 0) {
            return -1;
        }
    } else {
        char host[PATH_MAX];
        if (darwin_node_host_path(&node, host) != 0) {
            return -1;
        }
        if (mkfifo(host, host_mode) != 0) {
            return -1;
        }
    }
    node_created(&node, guest_mode);
    return 0;
}
DARWIN_SHIM(mkfifoat)

int shim_mkfifo(const char *path, mode_t mode) {
    return shim_mkfifoat(AT_FDCWD, path, mode);
}
DARWIN_SHIM(mkfifo)

int shim_mknodat(int dirfd, const char *path, mode_t mode, dev_t device) {
    (void)device;
    if (!S_ISFIFO(mode)) {
        errno = EPERM;
        return -1;
    }
    return shim_mkfifoat(dirfd, path, mode & ~S_IFMT);
}
DARWIN_SHIM(mknodat)

int shim_mknod(const char *path, mode_t mode, dev_t device) {
    return shim_mknodat(AT_FDCWD, path, mode, device);
}
DARWIN_SHIM(mknod)

int shim_renameatx_np(int fromfd, const char *from, int tofd, const char *to, unsigned int flags) {
    DARWIN_NODE(source);
    DARWIN_NODE(target);
    darwin_at source_at;
    darwin_at target_at;
    if (!darwin_node_resolve_pair(fromfd, from, tofd, to, false, &source, &target)) {
        return -1;
    }
    bool replaces = target.exists && (flags & RENAME_EXCL) == 0;
    if (!darwin_node_at(&source, DARWIN_ACCESS_REMOVE, &source_at) ||
        !darwin_node_at(&target, replaces ? DARWIN_ACCESS_REMOVE : DARWIN_ACCESS_CREATE, &target_at)) {
        return -1;
    }
    if (source.mount->device != target.mount->device) {
        errno = EXDEV;
        return -1;
    }
    return renameatx_np(source_at.fd, source_at.name, target_at.fd, target_at.name, flags);
}
DARWIN_SHIM(renameatx_np)

int shim_renamex_np(const char *from, const char *to, unsigned int flags) {
    return shim_renameatx_np(AT_FDCWD, from, AT_FDCWD, to, flags);
}
DARWIN_SHIM(renamex_np)

int shim_renameat(int fromfd, const char *from, int tofd, const char *to) {
    return shim_renameatx_np(fromfd, from, tofd, to, 0);
}
DARWIN_SHIM(renameat)

int shim_rename(const char *from, const char *to) {
    return shim_renameatx_np(AT_FDCWD, from, AT_FDCWD, to, 0);
}
DARWIN_SHIM(rename)

int shim_linkat(int fromfd, const char *from, int tofd, const char *to, int flags) {
    DARWIN_NODE(source);
    DARWIN_NODE(target);
    darwin_at source_at;
    darwin_at target_at;
    if (!darwin_node_resolve_pair(fromfd, from, tofd, to, (flags & AT_SYMLINK_FOLLOW) != 0, &source, &target) ||
        !darwin_node_at(&source, DARWIN_ACCESS_READ, &source_at) ||
        !darwin_node_at(&target, DARWIN_ACCESS_CREATE, &target_at)) {
        return -1;
    }
    if (source.mount->device != target.mount->device) {
        errno = EXDEV;
        return -1;
    }
    return linkat(source_at.fd, source_at.name, target_at.fd, target_at.name, 0);
}
DARWIN_SHIM(linkat)

int shim_link(const char *from, const char *to) {
    return shim_linkat(AT_FDCWD, from, AT_FDCWD, to, 0);
}
DARWIN_SHIM(link)

int shim_symlinkat(const char *target, int dirfd, const char *path) {
    DARWIN_NODE(node);
    darwin_at at;
    if (!node_at(dirfd, path, false, DARWIN_ACCESS_CREATE, &node, &at) || symlinkat(target, at.fd, at.name) != 0) {
        return -1;
    }
    node_created(&node, S_IFLNK | ACCESSPERMS);
    return 0;
}
DARWIN_SHIM(symlinkat)

int shim_symlink(const char *target, const char *path) {
    return shim_symlinkat(target, AT_FDCWD, path);
}
DARWIN_SHIM(symlink)

ssize_t shim_readlinkat(int dirfd, const char *path, char *buffer, size_t size) {
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at(dirfd, path, false, &node) ||
        (S_ISLNK(node.host.st_mode) && darwin_node_access(&node, R_OK, true) != 0)) {
        return -1;
    }
    return readlinkat(node.mount->fd, node.rel, buffer, size);
}
DARWIN_SHIM(readlinkat)

ssize_t shim_readlink(const char *path, char *buffer, size_t size) {
    return shim_readlinkat(AT_FDCWD, path, buffer, size);
}
DARWIN_SHIM(readlink)

ssize_t shim_freadlink(int fd, char *buffer, size_t size) {
    struct stat info;
    if (shim_fstat(fd, &info) != 0) {
        return -1;
    }
    darwin_attr attr = {.uid = info.st_uid, .gid = info.st_gid, .mode = info.st_mode};
    if (S_ISLNK(attr.mode) && !darwin_cred_permits(darwin_cred_current(), &attr, R_OK, true)) {
        errno = EACCES;
        return -1;
    }
    if (__builtin_available(iOS 16, *)) {
        return freadlink(fd, buffer, size);
    }
    DARWIN_NODE(node);
    if (darwin_fd_resolve(fd, &node)) {
        return readlinkat(node.mount->fd, node.rel, buffer, size);
    }
    errno = EINVAL;
    return -1;
}
DARWIN_SHIM(freadlink)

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

int shim_utimensat(int dirfd, const char *path, const struct timespec times[2], int flags) {
    DARWIN_NODE(node);
    if (!path_writable(dirfd, path, flags, "file-write-times", &node) || !times_permitted(&node, -1, times)) {
        return -1;
    }
    return utimensat(node.mount->fd, node.rel, times, AT_SYMLINK_NOFOLLOW);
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

int shim_truncate(const char *path, off_t length) {
    DARWIN_NODE(node);
    darwin_at at;
    if (!node_at(AT_FDCWD, path, true, DARWIN_ACCESS_WRITE, &node, &at)) {
        return -1;
    }
    int fd = openat(at.fd, at.name, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return -1;
    }
    int result = ftruncate(fd, length);
    int error = errno;
    close(fd);
    errno = error;
    return result;
}
DARWIN_SHIM(truncate)

static int flags_change(int dirfd, const char *path, bool follow, unsigned int flags) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!node_host(dirfd, path, follow, DARWIN_ACCESS_OWNER, &node, host)) {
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

acl_t shim_acl_get_file(const char *path, acl_type_t type) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    return node_host(AT_FDCWD, path, true, DARWIN_ACCESS_READ, &node, host) ? acl_get_link_np(host, type) : nullptr;
}
DARWIN_SHIM(acl_get_file)

acl_t shim_acl_get_link_np(const char *path, acl_type_t type) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    return node_host(AT_FDCWD, path, false, DARWIN_ACCESS_READ, &node, host) ? acl_get_link_np(host, type) : nullptr;
}
DARWIN_SHIM(acl_get_link_np)

char *shim_realpath(const char *path, char *resolved) {
    DARWIN_NODE(node);
    struct stat info;
    if (!darwin_node_resolve_at(AT_FDCWD, path, true, &node) || darwin_node_stat(&node, &info) != 0) {
        return nullptr;
    }
    const char *display = guest_display(node.guest);
    if (resolved == nullptr) {
        return strdup(display);
    }
    strlcpy(resolved, display, PATH_MAX);
    return resolved;
}
DARWIN_SHIM(realpath)

// MARK: - Working directory

extern int pthread_fchdir_np(int);

static int change_directory(int fd, bool thread) {
    struct stat info;
    if (shim_fstat(fd, &info) != 0) {
        return -1;
    }
    if (!S_ISDIR(info.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    darwin_attr attr = {.uid = info.st_uid, .gid = info.st_gid, .mode = info.st_mode};
    if (!darwin_cred_permits(darwin_cred_current(), &attr, X_OK, true)) {
        errno = EACCES;
        return -1;
    }
    return thread ? pthread_fchdir_np(fd) : fchdir(fd);
}

static int change_path(const char *path, bool thread) {
    int fd = darwin_open_at(AT_FDCWD, path, O_SEARCH | O_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    int result = thread ? pthread_fchdir_np(fd) : fchdir(fd);
    int saved = errno;
    close(fd);
    errno = saved;
    return result;
}

int shim_chdir(const char *path) {
    return change_path(path, false);
}
DARWIN_SHIM(chdir)

int shim_fchdir(int fd) {
    return change_directory(fd, false);
}
DARWIN_SHIM(fchdir)

int shim_pthread_chdir_np(const char *path) {
    return change_path(path, true);
}
DARWIN_SHIM(pthread_chdir_np)
DARWIN_SHIM_AS(__pthread_chdir, shim_pthread_chdir_np)

int shim_pthread_fchdir_np(int fd) {
    return fd == -1 ? pthread_fchdir_np(-1) : change_directory(fd, true);
}
DARWIN_SHIM(pthread_fchdir_np)
DARWIN_SHIM_AS(__pthread_fchdir, shim_pthread_fchdir_np)

char *shim_getcwd(char *buffer, size_t size) {
    char host[PATH_MAX];
    char guest[DARWIN_PATH_MAX];
    if (getcwd(host, sizeof(host)) == nullptr) {
        return nullptr;
    }
    if (!darwin_guest_path_from_host(&darwin_runtime, host, guest)) {
        errno = ENOENT;
        return nullptr;
    }
    size_t length = strlen(guest) + 1;
    if (buffer == nullptr && size == 0) {
        size = length;
    }
    if (size < length) {
        errno = ERANGE;
        return nullptr;
    }
    if (buffer == nullptr) {
        buffer = malloc(size);
        if (buffer == nullptr) {
            return nullptr;
        }
    }
    return memcpy(buffer, guest, length);
}
DARWIN_SHIM(getcwd)

char *shim_getwd(char *buffer) {
    return shim_getcwd(buffer, MAXPATHLEN);
}
DARWIN_SHIM(getwd)

DIR *shim_opendir(const char *path) {
    int fd = darwin_open_at(AT_FDCWD, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (fd < 0) {
        return nullptr;
    }
    DIR *dir = fdopendir(fd);
    if (dir == nullptr) {
        int saved = errno;
        close(fd);
        errno = saved;
    }
    return dir;
}
DARWIN_SHIM(opendir)

static bool process_fd_directory(int fd) {
    DARWIN_NODE(node);
    return darwin_fd_resolve(fd, &node) && node.mount->options.fd_directory == DARWIN_FD_DIR_PROCESS;
}

enum { FD_ENTRY_SIZE = (offsetof(struct dirent, d_name) + sizeof("2147483647") + 7) & ~7 };

static char *descriptor_entries(int directory, size_t *length) {
    darwin_fd_info *files;
    int count = darwin_fd_list(&files);
    if (count < 0) {
        return nullptr;
    }
    char *buffer = calloc((size_t)count + 2, FD_ENTRY_SIZE);
    if (!buffer) {
        free(files);
        return nullptr;
    }
    int saved = errno;
    size_t used = 0;
    for (int index = -2; index < count; ++index) {
        struct dirent *entry = (struct dirent *)(buffer + used);
        struct stat info;
        if (index < 0) {
            strcpy(entry->d_name, index == -2 ? "." : "..");
            if (fstatat(directory, entry->d_name, &info, 0) != 0) {
                continue;
            }
        } else {
            int fd = files[index].fd;
            if (fstat(fd, &info) != 0) {
                continue;
            }
            snprintf(entry->d_name, FD_ENTRY_SIZE - offsetof(struct dirent, d_name), "%d", fd);
        }
        used += FD_ENTRY_SIZE;
        entry->d_type = IFTODT(info.st_mode);
        entry->d_ino = info.st_ino ?: path_inode(entry->d_name);
        entry->d_seekoff = used;
        entry->d_namlen = (uint16_t)strlen(entry->d_name);
        entry->d_reclen = FD_ENTRY_SIZE;
    }
    free(files);
    *length = used;
    errno = saved;
    return buffer;
}

static void directory_mount_entry(int fd, struct dirent *entry) {
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
        return;
    }
    DARWIN_NODE(parent);
    parent.mounts = darwin_mounts_acquire(&darwin_runtime);
    darwin_mounts *mounts = parent.mounts;
    for (size_t i = 0; i < mounts->count; ++i) {
        const darwin_mount *mount = mounts->entries[i];
        if (mount->guest_length <= entry->d_namlen) {
            continue;
        }
        size_t length = mount->guest_length - entry->d_namlen - 1;
        if (mount->guest[length] != '/' || strcmp(mount->guest + length + 1, entry->d_name) != 0) {
            continue;
        }
        if (parent.mount == nullptr && !darwin_fd_resolve(fd, &parent)) {
            break;
        }
        if ((length == 0 && strcmp(parent.guest, "/") == 0) ||
            (length == strlen(parent.guest) && strncmp(parent.guest, mount->guest, length) == 0)) {
            struct stat info;
            if (fstatat(mount->fd, mount->leaf, &info, AT_SYMLINK_NOFOLLOW) == 0) {
                entry->d_type = IFTODT(info.st_mode);
                entry->d_ino = info.st_ino;
            }
            break;
        }
    }
}

struct dirent *shim_readdir(DIR *dir) {
    if (!dir->__dd_loc && process_fd_directory(dirfd(dir))) {
        size_t length;
        char *buffer = descriptor_entries(dirfd(dir), &length);
        if (!buffer) {
            return nullptr;
        }
        free(dir->__dd_buf);
        dir->__dd_buf = buffer;
        dir->__dd_len = (int)length;
        dir->__dd_size = length;
        dir->__dd_flags |= __DTF_SKIPREAD | __DTF_ATEND;
    }
    struct dirent *entry = readdir(dir);
    if (entry) {
        directory_mount_entry(dirfd(dir), entry);
    }
    return entry;
}
DARWIN_SHIM(readdir)

int shim_readdir_r(DIR *dir, struct dirent *entry, struct dirent **result) {
    int saved = errno;
    errno = 0;
    struct dirent *item = shim_readdir(dir);
    int error = item == nullptr ? errno : 0;
    *result = item != nullptr ? memcpy(entry, item, item->d_reclen) : nullptr;
    errno = saved;
    return error;
}
DARWIN_SHIM(readdir_r)

static bool fill_template(char *template_path, int suffix) {
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    size_t length = strlen(template_path);
    if ((size_t)suffix > length) {
        errno = EINVAL;
        return false;
    }
    char *end = template_path + length - suffix;
    char *cursor = end;
    while (cursor > template_path && cursor[-1] == 'X') {
        cursor--;
        *cursor = alphabet[arc4random_uniform(sizeof(alphabet) - 1)];
    }
    return true;
}

int shim_mkostempsat_np(int dirfd, char *template_path, int suffix, int flags) {
    char original[DARWIN_PATH_MAX];
    strlcpy(original, template_path, sizeof(original));
    for (int attempt = 0; attempt < 100; ++attempt) {
        strcpy(template_path, original);
        if (!fill_template(template_path, suffix)) {
            return -1;
        }
        int fd = darwin_open_at(dirfd, template_path,
                         O_RDWR | O_CREAT | O_EXCL | (flags & O_CLOEXEC), 0600);
        if (fd >= 0 || errno != EEXIST) {
            return fd;
        }
    }
    errno = EEXIST;
    return -1;
}
DARWIN_SHIM(mkostempsat_np)

int shim_mkstempsat_np(int dirfd, char *template_path, int suffix) {
    return shim_mkostempsat_np(dirfd, template_path, suffix, 0);
}
DARWIN_SHIM(mkstempsat_np)

int shim_mkostemps(char *template_path, int suffix, int flags) {
    return shim_mkostempsat_np(AT_FDCWD, template_path, suffix, flags);
}
DARWIN_SHIM(mkostemps)

int shim_mkstemp(char *template_path) {
    return shim_mkostemps(template_path, 0, 0);
}
DARWIN_SHIM(mkstemp)

int shim_mkostemp(char *template_path, int flags) {
    return shim_mkostemps(template_path, 0, flags);
}
DARWIN_SHIM(mkostemp)

int shim_mkstemps(char *template_path, int suffix) {
    return shim_mkostemps(template_path, suffix, 0);
}
DARWIN_SHIM(mkstemps)

char *shim_mkdtempat_np(int dirfd, char *template_path) {
    char original[DARWIN_PATH_MAX];
    strlcpy(original, template_path, sizeof(original));
    for (int attempt = 0; attempt < 100; ++attempt) {
        strcpy(template_path, original);
        if (!fill_template(template_path, 0)) {
            return nullptr;
        }
        if (shim_mkdirat(dirfd, template_path, 0700) == 0) {
            return template_path;
        }
        if (errno != EEXIST) {
            return nullptr;
        }
    }
    return nullptr;
}
DARWIN_SHIM(mkdtempat_np)

char *shim_mkdtemp(char *template_path) {
    return shim_mkdtempat_np(AT_FDCWD, template_path);
}
DARWIN_SHIM(mkdtemp)

int shim_mkpathat_np(int dirfd, const char *path, mode_t mode) {
    int saved = errno;
    int result = 0;
    struct stat info;
    char *parent = nullptr;
    if (shim_mkdirat(dirfd, path, mode) == 0) {
        goto done;
    }
    if (errno == EEXIST || errno == EISDIR) {
        result = errno == EISDIR                              ? EEXIST
                 : shim_fstatat(dirfd, path, &info, 0) != 0 ? EIO
                 : S_ISDIR(info.st_mode)                    ? EEXIST
                                                            : ENOTDIR;
        goto done;
    }
    if (errno != ENOENT) {
        result = errno;
        goto done;
    }
    parent = strdup(path);
    if (parent == nullptr) {
        result = ENOMEM;
        goto done;
    }
    size_t length = strlen(parent);
    for (;;) {
        if (length > 2 && parent[length - 1] == '.' && parent[length - 2] == '/') {
            length -= 2;
        } else if (length > 1 && parent[length - 1] == '/') {
            length--;
        } else {
            break;
        }
    }
    parent[length] = '\0';
    char *target = strdup(parent);
    if (target == nullptr) {
        result = ENOMEM;
        goto done;
    }
    if (shim_mkdirat(dirfd, target, mode) == 0) {
        free(target);
        goto done;
    }
    unsigned depth = 0;
    mode_t fixed_mode = 0;
    for (;;) {
        char *slash = strrchr(parent, '/');
        if (slash == nullptr) {
            result = ENOENT;
            break;
        }
        *slash = '\0';
        depth++;
        if (shim_mkdirat(dirfd, parent, S_IRWXU | S_IRWXG | S_IRWXO) == 0) {
            if (shim_fstatat(dirfd, parent, &info, 0) != 0) {
                result = ENOENT;
                break;
            }
            if ((info.st_mode & (S_IWUSR | S_IXUSR)) != (S_IWUSR | S_IXUSR)) {
                fixed_mode = info.st_mode | S_IWUSR | S_IXUSR;
                if (shim_fchmodat(dirfd, parent, fixed_mode, 0) != 0) {
                    result = ENOENT;
                }
            }
            break;
        }
        if (errno == EEXIST) {
            if (shim_fstatat(dirfd, parent, &info, 0) != 0 || !S_ISDIR(info.st_mode)) {
                result = ENOTDIR;
            }
            break;
        }
        if (errno != ENOENT) {
            result = errno;
            break;
        }
    }
    while (result == 0 && depth > 1) {
        parent[strlen(parent)] = '/';
        depth--;
        if (shim_mkdirat(dirfd, parent, S_IRWXU | S_IRWXG | S_IRWXO) != 0) {
            if (errno != EEXIST) {
                result = errno;
            }
            continue;
        }
        if (fixed_mode != 0 && shim_fchmodat(dirfd, parent, fixed_mode, 0) != 0) {
            result = ENOENT;
        }
    }
    if (result == 0 && shim_mkdirat(dirfd, target, mode) != 0) {
        result = errno;
        if (errno == EEXIST && shim_fstatat(dirfd, target, &info, 0) == 0 && !S_ISDIR(info.st_mode)) {
            result = ENOTDIR;
        }
    }
    free(target);
done:
    free(parent);
    errno = saved;
    return result;
}
DARWIN_SHIM(mkpathat_np)

int shim_mkpath_np(const char *path, mode_t mode) {
    return shim_mkpathat_np(AT_FDCWD, path, mode);
}
DARWIN_SHIM(mkpath_np)

// MARK: - Sandbox paths

extern int sandbox_query_approval_policy_for_path(const char *, const char *, char **);
extern char *sandbox_extension_issue_file(const char *, const char *, uint32_t);
extern char *sandbox_extension_issue_file_to_process(const char *, const char *, uint32_t, const audit_token_t *);

static int shim_sandbox_query_approval_policy_for_path(const char *operation, const char *path, char **category) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    int saved = errno;
    bool resolved = node_host(AT_FDCWD, path, true, DARWIN_ACCESS_READ, &node, host);
    errno = saved;
    if (!resolved) {
        // An unresolved path has no approval category. This query leaves errno alone.
        if (category) {
            *category = nullptr;
        }
        return 1;
    }
    return sandbox_query_approval_policy_for_path(operation, host, category);
}
DARWIN_SHIM(sandbox_query_approval_policy_for_path)

static char *shim_sandbox_extension_issue_file(const char *extension, const char *path, uint32_t flags) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!node_host(AT_FDCWD, path, true, DARWIN_ACCESS_READ, &node, host)) {
        return nullptr;
    }
    return sandbox_extension_issue_file(extension, host, flags);
}
DARWIN_SHIM(sandbox_extension_issue_file)

static char *shim_sandbox_extension_issue_file_to_process(const char *extension, const char *path, uint32_t flags,
                                                          const audit_token_t *process) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!node_host(AT_FDCWD, path, true, DARWIN_ACCESS_READ, &node, host)) {
        return nullptr;
    }
    return sandbox_extension_issue_file_to_process(extension, host, flags, process);
}
DARWIN_SHIM(sandbox_extension_issue_file_to_process)

// MARK: - Less common path operations

typedef void (^macho_slice_callback)(const struct mach_header *, uint64_t, size_t, bool *);

static int shim_macho_for_each_slice_in_fd(int fd, macho_slice_callback callback) {
    if (!darwin_fd_visible(fd)) {
        return EBADF;
    }
    struct stat info;
    if (fstat(fd, &info) != 0) {
        return errno;
    }
    size_t file_size = (size_t)info.st_size;
    uint8_t *data = mmap(nullptr, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (data == MAP_FAILED) {
        return errno;
    }
    int error = EFTYPE;
    if (file_size >= sizeof(uint32_t)) {
        uint32_t magic;
        memcpy(&magic, data, sizeof(magic));
        if (magic == MH_MAGIC || magic == MH_CIGAM || magic == MH_MAGIC_64 || magic == MH_CIGAM_64) {
            size_t header_size = magic == MH_MAGIC_64 || magic == MH_CIGAM_64 ? sizeof(struct mach_header_64)
                                                                              : sizeof(struct mach_header);
            error = file_size < header_size ? EBADMACHO : 0;
            if (error == 0 && callback != nullptr) {
                bool stop = false;
                callback((const struct mach_header *)data, 0, file_size, &stop);
            }
        } else if (magic == FAT_CIGAM || magic == FAT_CIGAM_64) {
            bool fat64 = magic == FAT_CIGAM_64;
            size_t entry_size = fat64 ? sizeof(struct fat_arch_64) : sizeof(struct fat_arch);
            const struct fat_header *fat = (const void *)data;
            uint32_t count = file_size >= sizeof(*fat) ? OSSwapBigToHostInt32(fat->nfat_arch) : 0;
            if (count == 0 || count > (file_size - sizeof(*fat)) / entry_size) {
                error = EBADMACHO;
            } else {
                size_t headers_end = sizeof(*fat) + (size_t)count * entry_size;
                error = 0;
                for (uint32_t i = 0; i < count; ++i) {
                    uint64_t offset, size;
                    if (fat64) {
                        const struct fat_arch_64 *arch = &((const struct fat_arch_64 *)(fat + 1))[i];
                        offset = OSSwapBigToHostInt64(arch->offset);
                        size = OSSwapBigToHostInt64(arch->size);
                    } else {
                        const struct fat_arch *arch = &((const struct fat_arch *)(fat + 1))[i];
                        offset = OSSwapBigToHostInt32(arch->offset);
                        size = OSSwapBigToHostInt32(arch->size);
                    }
                    if (offset < headers_end || size < sizeof(struct mach_header) || offset > file_size ||
                        size > file_size - offset) {
                        error = EBADMACHO;
                        break;
                    }
                }
                bool stop = false;
                for (uint32_t i = 0; error == 0 && callback != nullptr && !stop && i < count; ++i) {
                    uint64_t offset, size;
                    if (fat64) {
                        const struct fat_arch_64 *arch = &((const struct fat_arch_64 *)(fat + 1))[i];
                        offset = OSSwapBigToHostInt64(arch->offset);
                        size = OSSwapBigToHostInt64(arch->size);
                    } else {
                        const struct fat_arch *arch = &((const struct fat_arch *)(fat + 1))[i];
                        offset = OSSwapBigToHostInt32(arch->offset);
                        size = OSSwapBigToHostInt32(arch->size);
                    }
                    callback((const struct mach_header *)(data + offset), offset, (size_t)size, &stop);
                }
            }
        }
    }
    munmap(data, file_size);
    return error;
}
DARWIN_SHIM(macho_for_each_slice_in_fd)

static int shim_macho_for_each_slice(const char *path, macho_slice_callback callback) {
    int fd = shim_open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return errno;
    }
    int error = shim_macho_for_each_slice_in_fd(fd, callback);
    close(fd);
    return error;
}
DARWIN_SHIM(macho_for_each_slice)

int shim_chroot(const char *path) {
    (void)path;
    errno = EPERM;
    return -1;
}
DARWIN_SHIM(chroot)

int shim_fclonefileat(int fd, int dirfd, const char *path, uint32_t flags) {
    DARWIN_NODE(node);
    darwin_at at;
    if (!node_at(dirfd, path, false, DARWIN_ACCESS_CREATE, &node, &at)) {
        return -1;
    }
    struct stat source;
    if (shim_fstat(fd, &source) != 0) {
        return -1;
    }
    if (fclonefileat(fd, at.fd, at.name, flags) != 0) {
        return -1;
    }
    copy_claim(node.mount, -1, node.rel, &(darwin_attr){.uid = source.st_uid, .gid = source.st_gid}, 0);
    return 0;
}
DARWIN_SHIM(fclonefileat)

int shim_clonefileat(int fromfd, const char *from, int tofd, const char *to, uint32_t flags) {
    DARWIN_NODE(source);
    DARWIN_NODE(target);
    darwin_at source_at;
    darwin_at target_at;
    if (!darwin_node_resolve_at(fromfd, from, (flags & CLONE_NOFOLLOW) == 0, &source) ||
        !darwin_node_resolve_at(tofd, to, false, &target) ||
        !darwin_node_at(&source, DARWIN_ACCESS_READ, &source_at) ||
        !darwin_node_at(&target, DARWIN_ACCESS_CREATE, &target_at)) {
        return -1;
    }
    darwin_attr attr;
    if (!source.exists) {
        errno = ENOENT;
        return -1;
    }
    darwin_node_attr(&source, &attr);
    if (!darwin_cred_permits(darwin_cred_current(), &attr, R_OK, true)) {
        errno = EACCES;
        return -1;
    }
    if (clonefileat(source_at.fd, source_at.name, target_at.fd, target_at.name, flags | CLONE_NOFOLLOW) != 0) {
        return -1;
    }
    copy_claim(target.mount, -1, target.rel, &attr, 0);
    return 0;
}
DARWIN_SHIM(clonefileat)

int shim_clonefile(const char *from, const char *to, uint32_t flags) {
    return shim_clonefileat(AT_FDCWD, from, AT_FDCWD, to, flags);
}
DARWIN_SHIM(clonefile)

static bool copy_source(int fd, darwin_attr *source) {
    struct stat info;
    if (shim_fstat(fd, &info) != 0) {
        return false;
    }
    *source = (darwin_attr){.uid = info.st_uid, .gid = info.st_gid, .mode = info.st_mode};
    return true;
}

static int copy_check(int fd, copyfile_flags_t flags) {
    char host[PATH_MAX];
    if (!darwin_fd_visible(fd) || fcntl(fd, F_GETPATH, host) != 0) {
        return -1;
    }
    return copyfile(host, nullptr, nullptr, flags & (COPYFILE_CHECK | COPYFILE_METADATA | COPYFILE_NOFOLLOW_SRC));
}

int shim_copyfile(const char *from, const char *to, copyfile_state_t state, copyfile_flags_t flags) {
    DARWIN_NODE(source);
    DARWIN_NODE(target);
    darwin_attr attr = {};
    char host_from[PATH_MAX];
    char host_to[PATH_MAX];
    if (from != nullptr) {
        if (!node_host(AT_FDCWD, from, (flags & COPYFILE_NOFOLLOW_SRC) == 0, DARWIN_ACCESS_READ, &source, host_from)) {
            return -1;
        }
        if (source.exists) {
            darwin_node_attr(&source, &attr);
            if (!darwin_cred_permits(darwin_cred_current(), &attr, R_OK, true)) {
                if ((flags & COPYFILE_CHECK) != 0) {
                    return 0;
                }
                errno = EACCES;
                return -1;
            }
        }
    }
    if (from != nullptr && (flags & COPYFILE_CHECK) != 0) {
        return copyfile(host_from, nullptr, state, flags);
    }
    if (to != nullptr && (flags & COPYFILE_CHECK) == 0) {
        if (!darwin_node_resolve_at(AT_FDCWD, to, (flags & COPYFILE_NOFOLLOW_DST) == 0, &target)) {
            return -1;
        }
        darwin_at at;
        if (!darwin_node_at(&target, target.exists ? DARWIN_ACCESS_WRITE : DARWIN_ACCESS_CREATE, &at) ||
            darwin_node_host_path(&target, host_to) != 0) {
            return -1;
        }
    }
    int input = -1, output = -1;
    if (from == nullptr && state != nullptr) {
        if (copyfile_state_get(state, COPYFILE_STATE_SRC_FD, &input) != 0) {
            return -1;
        }
        if (input >= 0) {
            if ((flags & COPYFILE_CHECK) != 0) {
                return copy_check(input, flags);
            }
            if (!copy_source(input, &attr)) {
                return -1;
            }
        }
    }
    if (to == nullptr && state != nullptr) {
        if (copyfile_state_get(state, COPYFILE_STATE_DST_FD, &output) != 0 ||
            (output >= 0 && !fd_writable(output, "file-write-data", &target))) {
            return -1;
        }
    }
    int result = copyfile(from == nullptr ? nullptr : host_from, to == nullptr ? nullptr : host_to, state, flags);
    if (result != 0 || (flags & COPYFILE_CHECK) != 0) {
        return result;
    }
    const darwin_attr *copied = from != nullptr || input >= 0 ? &attr : nullptr;
    return target.mount != nullptr ? copy_claim(target.mount, output, target.rel, copied, flags) : 0;
}
DARWIN_SHIM(copyfile)

int shim_fcopyfile(int from, int to, copyfile_state_t state, copyfile_flags_t flags) {
    if ((flags & COPYFILE_CHECK) != 0) {
        return copy_check(from, flags);
    }
    darwin_attr attr;
    DARWIN_NODE(target);
    if (!copy_source(from, &attr) || !fd_writable(to, "file-write-data", &target) ||
        fcopyfile(from, to, state, flags) != 0) {
        return -1;
    }
    return target.mount != nullptr ? copy_claim(target.mount, to, target.rel, &attr, flags) : 0;
}
DARWIN_SHIM(fcopyfile)

int shim_removefile(const char *path, removefile_state_t state, removefile_flags_t flags) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!darwin_node_resolve_at(AT_FDCWD, path, false, &node)) {
        return -1;
    }
    darwin_at at;
    if (!darwin_node_at(&node, DARWIN_ACCESS_REMOVE, &at) ||
        darwin_node_host_path(&node, host) != 0) {
        return -1;
    }
    return removefile(host, state, flags);
}
DARWIN_SHIM(removefile)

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

DB *shim_dbopen(const char *path, int flags, int mode, DBTYPE type, const void *information) {
    if (path == nullptr) {
        return dbopen(nullptr, flags, mode, type, information);
    }
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at(AT_FDCWD, path, true, &node)) {
        return nullptr;
    }
    bool creating = (flags & O_CREAT) != 0 && !node.exists;
    bool writing = (flags & O_ACCMODE) != O_RDONLY;
    darwin_at at;
    char host[PATH_MAX];
    if (!darwin_node_at(&node, creating ? DARWIN_ACCESS_CREATE : writing ? DARWIN_ACCESS_WRITE
                                                                                  : DARWIN_ACCESS_READ,
                        &at) ||
        (!creating && darwin_node_access(&node, writing ? R_OK | W_OK : R_OK, true) != 0) ||
        darwin_node_host_path(&node, host) != 0) {
        return nullptr;
    }
    mode_t guest_mode = S_IFREG | ((mode_t)mode & ACCESSPERMS);
    DB *db = dbopen(host, flags, darwin_meta_host_mode(guest_mode), type, information);
    if (db != nullptr && creating) {
        node_created(&node, guest_mode);
    }
    return db;
}
DARWIN_SHIM(dbopen)

static DBM *shim_dbm_open(const char *name, int flags, mode_t mode) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s" DBM_SUFFIX, name) >= (int)sizeof(path)) {
        errno = ENAMETOOLONG;
        return nullptr;
    }
    HASHINFO info = {.bsize = 4096, .ffactor = 40, .nelem = 1};
    return (DBM *)shim_dbopen(path, flags, mode, DB_HASH, &info);
}
DARWIN_SHIM(dbm_open)

static int shim_dirstatat_np(int dirfd, const char *path, int flags, void *stats, size_t size) {
    int fd = darwin_open_at(dirfd, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    int (*measure)(int, const char *, int, void *, size_t) = dlsym(RTLD_DEFAULT, "dirstatat_np");
    int result = measure ? measure(fd, ".", flags, stats, size) : -1;
    int saved = measure ? errno : ENOSYS;
    close(fd);
    errno = saved;
    return result;
}
DARWIN_SHIM(dirstatat_np)

static int shim_dirstat_np(const char *path, int flags, void *stats, size_t size) {
    return shim_dirstatat_np(AT_FDCWD, path, flags, stats, size);
}
DARWIN_SHIM(dirstat_np)

// MARK: - Extended attributes and ACLs

// Fails for the extended attribute that holds guest metadata, which guests neither see nor change.
static bool xattr_visible(const char *name, bool changing) {
    if (name != nullptr && darwin_meta_hidden(name)) {
        errno = changing ? EPERM : ENOATTR;
        return false;
    }
    return true;
}

// Drops the hidden attributes from a name list that listxattr(2) returned with `length` bytes.
static ssize_t xattr_filter(char *names, ssize_t length) {
    if (length <= 0 || names == nullptr) {
        return length;
    }
    ssize_t kept = 0;
    for (ssize_t offset = 0; offset < length;) {
        size_t size = strlen(names + offset) + 1;
        if (!darwin_meta_hidden(names + offset)) {
            memmove(names + kept, names + offset, size);
            kept += (ssize_t)size;
        }
        offset += (ssize_t)size;
    }
    return kept;
}

// Resolves `path` for an extended attribute call: reading needs read permission, changing needs ownership or write
// permission as the host checks for its own files.
static bool xattr_node(const char *path, int options, bool changing, darwin_node *node, char host[PATH_MAX]) {
    if (!node_host(AT_FDCWD, path, (options & XATTR_NOFOLLOW) == 0, changing ? DARWIN_ACCESS_WRITE : DARWIN_ACCESS_READ,
                   node, host)) {
        return false;
    }
    if (!changing && node->exists && darwin_node_access(node, R_OK, true) != 0) {
        return false;
    }
    return true;
}

ssize_t shim_getxattr(const char *path, const char *name, void *value, size_t size, uint32_t position, int options) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!xattr_visible(name, false) || !xattr_node(path, options, false, &node, host)) {
        return -1;
    }
    return getxattr(host, name, value, size, position, options | XATTR_NOFOLLOW);
}
DARWIN_SHIM(getxattr)

ssize_t shim_fgetxattr(int fd, const char *name, void *value, size_t size, uint32_t position, int options) {
    if (!xattr_visible(name, false)) {
        return -1;
    }
    return darwin_fd_visible(fd) ? fgetxattr(fd, name, value, size, position, options) : -1;
}
DARWIN_SHIM(fgetxattr)

int shim_setxattr(const char *path, const char *name, const void *value, size_t size, uint32_t position,
                  int options) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!xattr_visible(name, true) || !xattr_node(path, options, true, &node, host)) {
        return -1;
    }
    return setxattr(host, name, value, size, position, options | XATTR_NOFOLLOW);
}
DARWIN_SHIM(setxattr)

int shim_fsetxattr(int fd, const char *name, const void *value, size_t size, uint32_t position, int options) {
    if (!xattr_visible(name, true)) {
        return -1;
    }
    DARWIN_NODE(node);
    return fd_writable(fd, "file-write-xattr", &node) ? fsetxattr(fd, name, value, size, position, options) : -1;
}
DARWIN_SHIM(fsetxattr)

ssize_t shim_listxattr(const char *path, char *names, size_t size, int options) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!xattr_node(path, options, false, &node, host)) {
        return -1;
    }
    return xattr_filter(names, listxattr(host, names, size, options | XATTR_NOFOLLOW));
}
DARWIN_SHIM(listxattr)

ssize_t shim_flistxattr(int fd, char *names, size_t size, int options) {
    return xattr_filter(names, darwin_fd_visible(fd) ? flistxattr(fd, names, size, options) : -1);
}
DARWIN_SHIM(flistxattr)

int shim_removexattr(const char *path, const char *name, int options) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!xattr_visible(name, true) || !xattr_node(path, options, true, &node, host)) {
        return -1;
    }
    return removexattr(host, name, options | XATTR_NOFOLLOW);
}
DARWIN_SHIM(removexattr)

int shim_fremovexattr(int fd, const char *name, int options) {
    if (!xattr_visible(name, true)) {
        return -1;
    }
    DARWIN_NODE(node);
    return fd_writable(fd, "file-write-xattr", &node) ? fremovexattr(fd, name, options) : -1;
}
DARWIN_SHIM(fremovexattr)

int shim_acl_set_fd_np(int fd, acl_t acl, acl_type_t type) {
    DARWIN_NODE(node);
    return fd_writable(fd, "file-write-xattr", &node) ? acl_set_fd_np(fd, acl, type) : -1;
}
DARWIN_SHIM(acl_set_fd_np)

int shim_acl_set_fd(int fd, acl_t acl) {
    return shim_acl_set_fd_np(fd, acl, ACL_TYPE_EXTENDED);
}
DARWIN_SHIM(acl_set_fd)

int shim_acl_set_file(const char *path, acl_type_t type, acl_t acl) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    return node_host(AT_FDCWD, path, true, DARWIN_ACCESS_OWNER, &node, host) ? acl_set_link_np(host, type, acl) : -1;
}
DARWIN_SHIM(acl_set_file)

int shim_acl_set_link_np(const char *path, acl_type_t type, acl_t acl) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    return node_host(AT_FDCWD, path, false, DARWIN_ACCESS_OWNER, &node, host) ? acl_set_link_np(host, type, acl) : -1;
}
DARWIN_SHIM(acl_set_link_np)

int shim_acl_delete_def_file(const char *path) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    return node_host(AT_FDCWD, path, true, DARWIN_ACCESS_OWNER, &node, host) ? acl_delete_def_file(host) : -1;
}
DARWIN_SHIM(acl_delete_def_file)

// MARK: - Directory scanning

static void glob_closedir(void *dir) {
    closedir(dir);
}

static void *glob_opendir(const char *path) {
    return shim_opendir(path);
}

static struct dirent *glob_readdir(void *dir) {
    return shim_readdir(dir);
}

static glob_t *glob_guest(glob_t *result) {
    result->gl_opendir = glob_opendir;
    result->gl_readdir = glob_readdir;
    result->gl_closedir = glob_closedir;
    result->gl_lstat = shim_lstat;
    result->gl_stat = shim_stat;
    return result;
}

int shim_glob(const char *pattern, int flags, int (*error_function)(const char *, int), glob_t *result) {
    return glob(pattern, flags | GLOB_ALTDIRFUNC, error_function, glob_guest(result));
}
DARWIN_SHIM(glob)

int shim_glob_b(const char *pattern, int flags, int (^error_block)(const char *, int), glob_t *result) {
    return glob_b(pattern, flags | GLOB_ALTDIRFUNC, error_block, glob_guest(result));
}
DARWIN_SHIM(glob_b)

typedef int (*scan_select)(const struct dirent *);
typedef int (*scan_compare)(const struct dirent **, const struct dirent **);
typedef int (^scan_select_block)(const struct dirent *);
typedef int (^scan_compare_block)(const struct dirent **, const struct dirent **);

// The guest's selection and ordering, as functions or as blocks.
typedef struct {
    scan_select select;
    scan_compare compare;
    scan_select_block select_block;
    scan_compare_block compare_block;
} scan_filter;

static int scan_fd(int fd, struct dirent ***out, scan_filter filter) {
    int duplicate = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (duplicate < 0) {
        return -1;
    }
    DIR *dir = fdopendir(duplicate);
    if (dir == nullptr) {
        close(duplicate);
        return -1;
    }
    size_t count = 0;
    size_t capacity = 32;
    struct dirent **entries = malloc(capacity * sizeof(*entries));
    if (entries == nullptr) {
        goto fail;
    }
    struct dirent *entry;
    while ((entry = shim_readdir(dir)) != nullptr) {
        if ((filter.select != nullptr && filter.select(entry) == 0) ||
            (filter.select_block != nullptr && filter.select_block(entry) == 0)) {
            continue;
        }
        if (count == capacity) {
            struct dirent **grown = realloc(entries, capacity * 2 * sizeof(*entries));
            if (grown == nullptr) {
                goto fail;
            }
            entries = grown;
            capacity *= 2;
        }
        struct dirent *copy = malloc(entry->d_reclen);
        if (copy == nullptr) {
            goto fail;
        }
        memcpy(copy, entry, entry->d_reclen);
        entries[count++] = copy;
    }
    closedir(dir);
    if (filter.compare != nullptr) {
        qsort(entries, count, sizeof(*entries), (int (*)(const void *, const void *))filter.compare);
    } else if (filter.compare_block != nullptr) {
        qsort_b(entries, count, sizeof(*entries), (int (^)(const void *, const void *))filter.compare_block);
    }
    *out = entries;
    return (int)count;

fail:;
    int saved = errno;
    while (count > 0) {
        free(entries[--count]);
    }
    free(entries);
    closedir(dir);
    errno = saved;
    return -1;
}

static int scan_at(int dirfd, const char *path, struct dirent ***out, scan_filter filter) {
    int fd = darwin_open_at(dirfd, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    int result = scan_fd(fd, out, filter);
    int saved = errno;
    close(fd);
    errno = saved;
    return result;
}

int shim_scandir(const char *path, struct dirent ***out, scan_select select, scan_compare compare) {
    return scan_at(AT_FDCWD, path, out, (scan_filter){.select = select, .compare = compare});
}
DARWIN_SHIM(scandir)

int shim_scandir_b(const char *path, struct dirent ***out, scan_select_block select, scan_compare_block compare) {
    return scan_at(AT_FDCWD, path, out, (scan_filter){.select_block = select, .compare_block = compare});
}
DARWIN_SHIM(scandir_b)

int shim_scandirat(int dirfd, const char *path, struct dirent ***out, scan_select select, scan_compare compare) {
    return scan_at(dirfd, path, out, (scan_filter){.select = select, .compare = compare});
}
DARWIN_SHIM(scandirat)

int shim_scandirat_b(int dirfd, const char *path, struct dirent ***out, scan_select_block select,
                     scan_compare_block compare) {
    return scan_at(dirfd, path, out, (scan_filter){.select_block = select, .compare_block = compare});
}
DARWIN_SHIM(scandirat_b)

int shim_fdscandir(int fd, struct dirent ***out, scan_select select, scan_compare compare) {
    return scan_fd(fd, out, (scan_filter){.select = select, .compare = compare});
}
DARWIN_SHIM(fdscandir)

int shim_fdscandir_b(int fd, struct dirent ***out, scan_select_block select, scan_compare_block compare) {
    return scan_fd(fd, out, (scan_filter){.select_block = select, .compare_block = compare});
}
DARWIN_SHIM(fdscandir_b)

static char *mktemp_fill(char *template_path) {
    static const char characters[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    size_t length = strlen(template_path);
    size_t start = length;
    while (start > 0 && template_path[start - 1] == 'X') {
        start--;
    }
    for (int attempt = 0; attempt < 100; ++attempt) {
        for (size_t index = start; index < length; ++index) {
            template_path[index] = characters[arc4random_uniform(sizeof(characters) - 1)];
        }
        struct stat info;
        if (shim_lstat(template_path, &info) != 0 && errno == ENOENT) {
            return template_path;
        }
    }
    errno = EEXIST;
    return nullptr;
}

char *shim_mktemp(char *template_path) {
    return mktemp_fill(template_path);
}
DARWIN_SHIM(mktemp)
DARWIN_SHIM_AS(_mktemp, shim_mktemp)

char *shim_tmpnam(char *buffer) {
    static char tmpnam_buffer[L_tmpnam];
    static _Atomic unsigned long counter;
    if (buffer == nullptr) {
        buffer = tmpnam_buffer;
    }
    snprintf(buffer, L_tmpnam, "%stmp.%lu.XXXXXX", P_tmpdir, atomic_fetch_add(&counter, 1));
    return mktemp_fill(buffer);
}
DARWIN_SHIM(tmpnam)

// Tries the directory argument, P_tmpdir, TMPDIR and /tmp in the order of the UNIX03 tempnam.
char *shim_tempnam(const char *directory, const char *prefix) {
    char *name = malloc(MAXPATHLEN);
    if (name == nullptr) {
        return nullptr;
    }
    prefix = prefix == nullptr ? "tmp." : prefix;
    const char *candidates[] = {directory, P_tmpdir, getenv("TMPDIR"), _PATH_TMP};
    for (size_t index = 0; index < sizeof(candidates) / sizeof(candidates[0]); ++index) {
        const char *candidate = candidates[index];
        if (candidate == nullptr || *candidate == '\0' ||
            (index < 3 && shim_faccessat(AT_FDCWD, candidate, W_OK, 0) != 0)) {
            continue;
        }
        snprintf(name, MAXPATHLEN, "%s%s%sXXXXXX", candidate, candidate[strlen(candidate) - 1] == '/' ? "" : "/",
                 prefix);
        if (mktemp_fill(name) != nullptr) {
            return name;
        }
    }
    int saved = errno;
    free(name);
    errno = saved;
    return nullptr;
}
DARWIN_SHIM(tempnam)

static int stream_open(const char *path, const char *mode) {
    int flags;
    switch (*mode) {
    case 'r':
        flags = O_RDONLY;
        break;
    case 'w':
        flags = O_WRONLY | O_CREAT | O_TRUNC;
        break;
    case 'a':
        flags = O_WRONLY | O_CREAT | O_APPEND;
        break;
    default:
        errno = EINVAL;
        return -1;
    }
    if (strchr(mode, '+') != nullptr) {
        flags = (flags & ~O_ACCMODE) | O_RDWR;
    }
    if (strchr(mode, 'x') != nullptr) {
        flags |= O_EXCL;
    }
    if (strchr(mode, 'e') != nullptr) {
        flags |= O_CLOEXEC;
    }
    return darwin_open_at(AT_FDCWD, path, flags, 0666);
}

static FILE *stream_from_fd(int fd, const char *mode) {
    if (fd < 0) {
        return nullptr;
    }
    FILE *stream = fdopen(fd, mode);
    if (stream == nullptr) {
        int saved = errno;
        close(fd);
        errno = saved;
    }
    return stream;
}

FILE *shim_fopen(const char *path, const char *mode) {
    return stream_from_fd(stream_open(path, mode), mode);
}
DARWIN_SHIM(fopen)

FILE *shim_freopen(const char *path, const char *mode, FILE *stream) {
    if (path == nullptr) {
        return freopen(nullptr, mode, stream);
    }
    fflush(stream);
    int target = fileno(stream);
    int fd = stream_open(path, mode);
    if (fd < 0 || dup2(fd, target) < 0 ||
        (strchr(mode, 'e') && fcntl(target, F_SETFD, FD_CLOEXEC) < 0)) {
        int saved = errno;
        if (fd >= 0) {
            close(fd);
        }
        fclose(stream);
        errno = saved;
        return nullptr;
    }
    if (fd != target) {
        close(fd);
    }
    char access[3] = {*mode, strchr(mode, '+') ? '+' : '\0'};
    return freopen(nullptr, access, stream);
}
DARWIN_SHIM(freopen)

FILE *shim_tmpfile(void) {
    char path[] = "/tmp/tmp.XXXXXX";
    int fd = shim_mkstemp(path);
    if (fd < 0) {
        return nullptr;
    }
    shim_unlink(path);
    return stream_from_fd(fd, "w+");
}
DARWIN_SHIM(tmpfile)

nl_catd shim_catopen(const char *name, int flags) {
    if (strchr(name, '/') == nullptr) {
        return catopen(name, flags);
    }
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!node_host(AT_FDCWD, name, true, DARWIN_ACCESS_READ, &node, host) ||
        darwin_node_access(&node, R_OK, true) != 0) {
        return (nl_catd)-1;
    }
    return catopen(host, flags);
}
DARWIN_SHIM(catopen)

static void shm_name(const char *name, char path[32]) {
    struct timespec boot = darwin_runtime.registry->boot_time;
    uint64_t hash = (uint64_t)boot.tv_sec << 32 | boot.tv_nsec;
    for (const char *p = name; *p; ++p) {
        hash = (hash ^ (uint8_t)*p) * UINT64_C(0x100000001b3);
    }
    snprintf(path, 32, "/swipterm.%016llx", (unsigned long long)hash);
}

int shim_shm_open(const char *name, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = (mode_t)va_arg(args, int);
        va_end(args);
    }
    char path[32];
    shm_name(name, path);
    return darwin_fd_created(shm_open(path, flags, mode));
}
DARWIN_SHIM(shm_open)

int shim_shm_unlink(const char *name) {
    char path[32];
    shm_name(name, path);
    return shm_unlink(path);
}
DARWIN_SHIM(shm_unlink)

extern ssize_t __getdirentries64(int, char *, size_t, off_t *);

ssize_t shim___getdirentries64(int fd, char *buffer, size_t size, off_t *base) {
    if (!darwin_fd_visible(fd)) {
        return -1;
    }
    if (process_fd_directory(fd)) {
        off_t start = lseek(fd, 0, SEEK_CUR);
        if (start < 0) {
            return -1;
        }
        size_t length;
        char *entries = descriptor_entries(fd, &length);
        if (!entries) {
            return -1;
        }
        size_t remaining = (size_t)start < length ? length - (size_t)start : 0;
        size_t bytes = size < remaining ? size - size % FD_ENTRY_SIZE : remaining;
        if (bytes) {
            memcpy(buffer, entries + start, bytes);
        }
        free(entries);
        if (remaining && !bytes) {
            errno = EINVAL;
            return -1;
        }
        if (base) {
            *base = start;
        }
        return lseek(fd, (off_t)bytes, SEEK_CUR) < 0 ? -1 : (ssize_t)bytes;
    }
    ssize_t length = __getdirentries64(fd, buffer, size, base);
    for (ssize_t offset = 0; offset < length;) {
        struct dirent *entry = (struct dirent *)(buffer + offset);
        directory_mount_entry(fd, entry);
        offset += entry->d_reclen;
    }
    return length;
}
DARWIN_SHIM(__getdirentries64)
