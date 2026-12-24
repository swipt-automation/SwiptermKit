#include "runner/filesystem/filesystem.h"

#include "runner/shim.h"
#include "shared/descriptors.h"
#include "shared/metadata.h"

#include <copyfile.h>
#include <errno.h>
#include <fcntl.h>
#include <removefile.h>
#include <sys/clonefile.h>
#include <sys/xattr.h>
#include <unistd.h>

static int copy_claim(const darwin_mount *mount, int fd, const char *rel, const darwin_attr *source,
                      copyfile_flags_t flags) {
    const darwin_cred *cred = darwin_cred_current();
    bool copy_mode =
        source != nullptr && (flags & COPYFILE_STAT) != 0 && (flags & (COPYFILE_PACK | COPYFILE_UNPACK)) == 0;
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

int shim_fclonefileat(int fd, int dirfd, const char *path, uint32_t flags) {
    struct stat source;
    if (shim_fstat(fd, &source) != 0) {
        return -1;
    }
    DARWIN_NODE(node);
    darwin_at at;
    if (!darwin_node_lookup_create(dirfd, path, source.st_mode, &node, &at)) {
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
    if (!darwin_node_resolve_at(fromfd, from, (flags & CLONE_NOFOLLOW) == 0, &source) ||
        !darwin_node_resolve_at(tofd, to, false, &target) || !darwin_node_at(&source, DARWIN_ACCESS_READ, &source_at)) {
        return -1;
    }
    darwin_attr attr;
    if (!source.exists) {
        errno = ENOENT;
        return -1;
    }
    // XNU compares the volumes before it looks at what they allow.
    if (!target.exists && target.mount != source.mount && (target.mount->options.flags & MNT_RDONLY) != 0) {
        errno = EXDEV;
        return -1;
    }
    if (!darwin_node_permits_create(&target, source.host.st_mode)) {
        return -1;
    }
    darwin_node_attr(&source, &attr);
    if (!darwin_cred_permits(darwin_cred_current(), &attr, R_OK, true)) {
        errno = EACCES;
        return -1;
    }
    darwin_at target_at = darwin_node_location(&target);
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
    *source = darwin_attr_from(&info);
    return true;
}

static int copy_checked(const char *host, copyfile_state_t state, copyfile_flags_t flags) {
    int found = copyfile(host, nullptr, state, flags);
    if (found > 0 && (found & COPYFILE_XATTR) != 0 && darwin_xattr_list(host, -1, nullptr, 0, XATTR_NOFOLLOW) == 0) {
        found &= ~COPYFILE_XATTR;
    }
    return found;
}

static int copy_check(int fd, copyfile_flags_t flags) {
    char host[PATH_MAX];
    if (!darwin_fd_visible(fd) || fcntl(fd, F_GETPATH, host) != 0) {
        return -1;
    }
    return copy_checked(host, nullptr, flags & (COPYFILE_CHECK | COPYFILE_METADATA | COPYFILE_NOFOLLOW_SRC));
}

int shim_copyfile(const char *from, const char *to, copyfile_state_t state, copyfile_flags_t flags) {
    DARWIN_NODE(source);
    DARWIN_NODE(target);
    darwin_attr attr = {};
    char host_from[PATH_MAX];
    char host_to[PATH_MAX];
    if (from != nullptr) {
        if (!darwin_node_lookup_host(AT_FDCWD, from, (flags & COPYFILE_NOFOLLOW_SRC) == 0, DARWIN_ACCESS_READ, &source,
                                     host_from)) {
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
        return copy_checked(host_from, state, flags);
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
    if (to != nullptr && (flags & COPYFILE_CHECK) == 0) {
        if (!darwin_node_resolve_at(AT_FDCWD, to, (flags & COPYFILE_NOFOLLOW_DST) == 0, &target) ||
            !(target.exists
                  ? darwin_node_permits(&target, DARWIN_ACCESS_WRITE)
                  : darwin_node_permits_create(&target, (flags & COPYFILE_PACK) != 0 ? S_IFREG : attr.mode)) ||
            darwin_node_host_path(&target, host_to) != 0) {
            return -1;
        }
    }
    if (to == nullptr && state != nullptr) {
        if (copyfile_state_get(state, COPYFILE_STATE_DST_FD, &output) != 0 ||
            (output >= 0 && !darwin_fd_writable(output, "file-write-data", &target))) {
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
    if (!copy_source(from, &attr) || !darwin_fd_writable(to, "file-write-data", &target) ||
        fcopyfile(from, to, state, flags) != 0) {
        return -1;
    }
    return target.mount != nullptr ? copy_claim(target.mount, to, target.rel, &attr, flags) : 0;
}
DARWIN_SHIM(fcopyfile)

int shim_removefile(const char *path, removefile_state_t state, removefile_flags_t flags) {
    DARWIN_NODE(node);
    char host[PATH_MAX];
    if (!darwin_node_lookup_host(AT_FDCWD, path, false, DARWIN_ACCESS_REMOVE, &node, host)) {
        return -1;
    }
    return removefile(host, state, flags);
}
DARWIN_SHIM(removefile)
