#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/vfd.h"
#include "runner/shim.h"
#include "shared/gate.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/acl.h>
#include <sys/kauth.h>
#include <sys/stat.h>
#include <unistd.h>

int shim_mkfifoat(int dirfd, const char *path, mode_t mode);

enum : size_t {
    FILESEC_MAX_SIZE = KAUTH_FILESEC_SIZE(KAUTH_ACL_MAX_ENTRIES),
};

static const uid_t keep_id = (uid_t)-1;

// MARK: - Extended security

static int apply_filesec_security(const darwin_node *node, int fd, bool has_owner_uuid, const guid_t *owner_uuid,
                                  bool has_group_uuid, const guid_t *group_uuid, bool has_acl, acl_t acl) {
    const darwin_cred *cred = darwin_cred_current();
    if (cred->uid != 0 && node->mount != nullptr) {
        struct stat info;
        if (darwin_node_fstat(node, fd, &info) != 0) {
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
    DARWIN_HOST_BYPASS;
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
        result = fd >= 0                                  ? fchmodx_np(fd, host_sec)
                 : darwin_node_host_path(node, host) == 0 ? chmodx_np(host, host_sec)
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
    if ((uid != keep_id || gid != (gid_t)keep_id || has_mode) &&
        darwin_node_change_owner(node, fd, has_mode, mode, uid, gid) != 0) {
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
    if (!darwin_node_lookup_writable(AT_FDCWD, path, 0, "file-write-mode", &node)) {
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
    DARWIN_HOST_BYPASS;
    struct stat host_sb;
    char host[PATH_MAX];
    int rc = fd >= 0                                  ? fstatx_np(fd, &host_sb, security)
             : darwin_node_host_path(node, host) == 0 ? lstatx_np(host, &host_sb, security)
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

// MARK: - Access control lists

static acl_t image_acl_get(const darwin_node *node, acl_type_t type) {
    if (type != ACL_TYPE_EXTENDED) {
        errno = EINVAL;
        return nullptr;
    }
    uint8_t raw[FILESEC_MAX_SIZE];
    ssize_t length = darwin_image_get_filesec(node, 0, raw, sizeof(raw));
    if (length < 0) {
        return nullptr;
    }
    const struct kauth_filesec *fsec = (const struct kauth_filesec *)raw;
    if (length == 0 || fsec->fsec_entrycount == 0 || fsec->fsec_entrycount == KAUTH_FILESEC_NOACL) {
        errno = ENOENT;
        return nullptr;
    }
    return acl_copy_int_native(raw);
}

static int image_acl_set(const darwin_node *node, acl_type_t type, acl_t acl) {
    if (type != ACL_TYPE_EXTENDED || acl == nullptr) {
        errno = EINVAL;
        return -1;
    }
    const darwin_cred *cred = darwin_cred_current();
    if (cred->uid != 0 && cred->uid != node->host.st_uid) {
        errno = EPERM;
        return -1;
    }
    ssize_t size = acl_size(acl);
    if (size < (ssize_t)KAUTH_FILESEC_SIZE(0) || size > (ssize_t)FILESEC_MAX_SIZE) {
        errno = EINVAL;
        return -1;
    }
    uint8_t raw[FILESEC_MAX_SIZE];
    ssize_t copied = acl_copy_ext_native(raw, acl, size);
    if (copied < (ssize_t)KAUTH_FILESEC_SIZE(0)) {
        errno = EINVAL;
        return -1;
    }
    return darwin_image_set_filesec(node, raw, (size_t)copied);
}

int darwin_node_copy_filesec(const darwin_node *from, int from_fd, const darwin_node *to, int to_fd) {
    DARWIN_HOST_BYPASS;
    uint8_t raw[FILESEC_MAX_SIZE];
    ssize_t length = 0;
    if (!darwin_node_ops(from)->host_files) {
        length = darwin_image_get_filesec(from, 0, raw, sizeof(raw));
        if (length <= 0) {
            return (int)length;
        }
    } else {
        char host[PATH_MAX];
        acl_t acl = from_fd >= 0                             ? acl_get_fd_np(from_fd, ACL_TYPE_EXTENDED)
                    : darwin_node_host_path(from, host) == 0 ? acl_get_link_np(host, ACL_TYPE_EXTENDED)
                                                             : nullptr;
        if (acl == nullptr) {
            return errno == ENOENT || errno == ENOTSUP ? 0 : -1;
        }
        ssize_t size = acl_size(acl);
        length = size > 0 && size <= (ssize_t)FILESEC_MAX_SIZE ? acl_copy_ext_native(raw, acl, size) : -1;
        acl_free(acl);
        if (length < (ssize_t)KAUTH_FILESEC_SIZE(0)) {
            errno = EINVAL;
            return -1;
        }
    }
    if (!darwin_node_ops(to)->host_files) {
        return darwin_image_set_filesec(to, raw, (size_t)length);
    }
    const struct kauth_filesec *fsec = (const struct kauth_filesec *)raw;
    if (fsec->fsec_entrycount == 0 || fsec->fsec_entrycount == KAUTH_FILESEC_NOACL) {
        return 0;
    }
    acl_t acl = acl_copy_int_native(raw);
    if (acl == nullptr) {
        return -1;
    }
    char host[PATH_MAX];
    int result = to_fd >= 0                             ? acl_set_fd_np(to_fd, acl, ACL_TYPE_EXTENDED)
                 : darwin_node_host_path(to, host) == 0 ? acl_set_link_np(host, ACL_TYPE_EXTENDED, acl)
                                                        : -1;
    int saved = errno;
    acl_free(acl);
    errno = saved;
    return result;
}

static acl_t acl_get(const char *path, bool follow, acl_type_t type) {
    DARWIN_NODE(node);
    if (!darwin_node_lookup(AT_FDCWD, path, follow, DARWIN_ACCESS_READ, &node)) {
        return nullptr;
    }
    if (!node.exists) {
        errno = ENOENT;
        return nullptr;
    }
    if (!darwin_node_ops(&node)->host_files) {
        return image_acl_get(&node, type);
    }
    char host[PATH_MAX];
    if (darwin_node_host_path(&node, host) != 0) {
        errno = errno == ENOTSUP ? ENOENT : errno;
        return nullptr;
    }
    DARWIN_HOST_BYPASS;
    return acl_get_link_np(host, type);
}

static int acl_set(const char *path, bool follow, acl_type_t type, acl_t acl) {
    DARWIN_NODE(node);
    if (!darwin_node_lookup(AT_FDCWD, path, follow, DARWIN_ACCESS_OWNER, &node)) {
        return -1;
    }
    if (!darwin_node_ops(&node)->host_files) {
        return image_acl_set(&node, type, acl);
    }
    DARWIN_HOST_BYPASS;
    char host[PATH_MAX];
    return darwin_node_host_path(&node, host) == 0 ? acl_set_link_np(host, type, acl) : -1;
}

acl_t shim_acl_get_file(const char *path, acl_type_t type) {
    return acl_get(path, true, type);
}
DARWIN_SHIM(acl_get_file)

acl_t shim_acl_get_link_np(const char *path, acl_type_t type) {
    return acl_get(path, false, type);
}
DARWIN_SHIM(acl_get_link_np)

static acl_t shim_acl_get_fd_np(int fd, acl_type_t type) {
    DARWIN_NODE(node);
    if (!darwin_fd_find(fd, &node, !darwin_vfd_is_virtual(fd))) {
        return nullptr;
    }
    if (!darwin_node_ops(&node)->host_files) {
        return image_acl_get(&node, type);
    }
    DARWIN_HOST_BYPASS;
    return acl_get_fd_np(fd, type);
}
DARWIN_SHIM(acl_get_fd_np)

static acl_t shim_acl_get_fd(int fd) {
    return shim_acl_get_fd_np(fd, ACL_TYPE_EXTENDED);
}
DARWIN_SHIM(acl_get_fd)

int shim_acl_set_fd_np(int fd, acl_t acl, acl_type_t type) {
    DARWIN_NODE(node);
    if (!darwin_fd_writable(fd, "file-write-xattr", &node)) {
        return -1;
    }
    if (!darwin_node_ops(&node)->host_files) {
        return image_acl_set(&node, type, acl);
    }
    DARWIN_HOST_BYPASS;
    return acl_set_fd_np(fd, acl, type);
}
DARWIN_SHIM(acl_set_fd_np)

int shim_acl_set_fd(int fd, acl_t acl) {
    return shim_acl_set_fd_np(fd, acl, ACL_TYPE_EXTENDED);
}
DARWIN_SHIM(acl_set_fd)

int shim_acl_set_file(const char *path, acl_type_t type, acl_t acl) {
    return acl_set(path, true, type, acl);
}
DARWIN_SHIM(acl_set_file)

int shim_acl_set_link_np(const char *path, acl_type_t type, acl_t acl) {
    return acl_set(path, false, type, acl);
}
DARWIN_SHIM(acl_set_link_np)

int shim_acl_delete_def_file(const char *path) {
    DARWIN_NODE(node);
    if (!darwin_node_lookup(AT_FDCWD, path, true, DARWIN_ACCESS_OWNER, &node)) {
        return -1;
    }
    if (!darwin_node_ops(&node)->host_files) {
        errno = ENOTSUP;
        return -1;
    }
    DARWIN_HOST_BYPASS;
    char host[PATH_MAX];
    return darwin_node_host_path(&node, host) == 0 ? acl_delete_def_file(host) : -1;
}
DARWIN_SHIM(acl_delete_def_file)
