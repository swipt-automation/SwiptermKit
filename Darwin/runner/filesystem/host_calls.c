// The kernel has no path for a file of an image, and nothing but /dev/null for its descriptor. Host libraries get a
// path below `files` in the run directory, which darwin_path_to_host makes, and descriptors as they are. Their paths
// are those of the container, with or without this directory in front, and the calls go to the functions of the
// program. The kernel gets those about descriptors that it knows and about the files that darwin_host_path_is_private
// names.
#include "runner/filesystem/host_calls.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/host_files.h"
#include "runner/filesystem/resolve.h"
#include "runner/filesystem/vfd.h"
#include "runner/shim.h"
#include "runner/system/environment.h"
#include "shared/files.h"
#include "shared/gate.h"
#include "shared/host_calls.h"
#include "shared/volume.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/acl.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/kauth.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <unistd.h>

int shim_fgetattrlist(int fd, void *list, void *buffer, size_t size, unsigned int options);
int shim_getattrlistat(int dirfd, const char *path, void *list, void *buffer, size_t size, unsigned long options);
int shim_fclonefileat(int fd, int dirfd, const char *path, uint32_t flags);
int shim_fchmod(int fd, mode_t mode);
int shim_fchown(int fd, uid_t owner, gid_t group);
int shim_fchownat(int dirfd, const char *path, uid_t owner, gid_t group, int flags);
int shim_linkat(int fromfd, const char *from, int tofd, const char *to, int flags);
int shim_renameatx_np(int fromfd, const char *from, int tofd, const char *to, unsigned int flags);
ssize_t shim_fsgetpath(char *buffer, size_t size, fsid_t *fsid, uint64_t object);

extern ssize_t fsgetpath(char *, size_t, fsid_t *, uint64_t);
extern char *sandbox_extension_issue_file(const char *, const char *, uint32_t);
extern char *sandbox_extension_issue_file_to_process(const char *, const char *, uint32_t, const audit_token_t *);
extern char *sandbox_extension_issue_file_to_process_by_pid(const char *, const char *, uint32_t, pid_t);

typedef enum : uint8_t {
    // Not in this kind of process.
    UNUSED,
    // A descriptor.
    ON_FILE,
    // Two of them.
    ON_FILES,
    // One of a directory to enter.
    ON_DIRECTORY,
    ON_PATH,
    // A directory and a path that can start there.
    ON_PATH_AT,
    // Two paths.
    ON_PATHS,
    // Two times a directory and a path.
    ON_PATHS_AT,
    // The function decides by itself.
    ALWAYS,
} call_kind;

typedef struct {
    call_kind kind;
    // The one that `kind` is about, or the first of them.
    uint8_t argument;
    // What a program calls if this is null.
    const void *function;
} host_call;

// MARK: - Paths

// Whether the working directory may be one of the host.
static _Atomic bool host_cwd_used;

// The caller has DARWIN_HOST_BYPASS.
static bool is_host_directory(int fd) {
    char path[PATH_MAX], guest[DARWIN_PATH_MAX];
    return !darwin_vfd_is_virtual(fd) && !darwin_resource_directory(fd) && HOST_CALL(fcntl(fd, F_GETPATH, path)) == 0 &&
           !darwin_host_path_to_guest(path, guest);
}

static bool is_host_cwd(void) {
    char path[PATH_MAX], guest[DARWIN_PATH_MAX];
    return atomic_load_explicit(&host_cwd_used, memory_order_relaxed) && !darwin_vfd_get_cwd(&(darwin_vfd_file){}) &&
           HOST_CALL(darwin_host_directory(path)) == 0 && !darwin_host_path_to_guest(path, guest);
}

// With null, the function of the host fails as that of the program does.
static bool is_host_at(int dirfd, const char *path) {
    if (path == nullptr) {
        return true;
    }
    if (*path == '/') {
        return darwin_host_path_is_private(path);
    }
    return dirfd == AT_FDCWD ? is_host_cwd() : is_host_directory(dirfd);
}

// The path in the container of any path that host code has, which is `path` itself unless it has another form.
static const char *convert(const char *path, char guest[DARWIN_PATH_MAX]) {
    if (path == nullptr || *path != '/') {
        return path;
    }
    const char *alias = darwin_host_path_alias(path);
    if (alias != nullptr) {
        return alias;
    }
    return darwin_path_to_guest(path, guest) ? guest : path;
}

static void to_host(char *path, size_t size) {
    char host[PATH_MAX];
    if (darwin_guest_path_alias(path, host)) {
        strlcpy(path, host, size);
    }
}

static const char *system_resource(int dirfd, const char *path, char full[DARWIN_PATH_MAX], size_t *base) {
    if (*path != '/') {
        if (!*path || !darwin_resource_path(dirfd, full)) {
            return nullptr;
        }
        if (base) {
            *base = strlen(full);
        }
        if (strlcat(full, "/", DARWIN_PATH_MAX) >= DARWIN_PATH_MAX ||
            strlcat(full, path, DARWIN_PATH_MAX) >= DARWIN_PATH_MAX) {
            return nullptr;
        }
        path = full;
    }
    return darwin_host_path_is_system_resource(path) ? path : nullptr;
}

// Returns the error that access(2) has for the path, with the same rules as dispatch.
static int access_error(const char *path, int mode) {
    bool host;
    {
        DARWIN_HOST_BYPASS;
        host = is_host_at(AT_FDCWD, path);
    }
    char guest[DARWIN_PATH_MAX];
    if (!host) {
        const char *target = convert(path, guest);
        int error = -HOST_CALL(shim_faccessat(AT_FDCWD, target, mode, AT_EACCESS));
        if ((error != ENOENT && error != ENOTDIR) || target != path ||
            !(path = system_resource(AT_FDCWD, path, guest, nullptr))) {
            return error;
        }
    }
    DARWIN_HOST_BYPASS;
    return -HOST_CALL(faccessat(AT_FDCWD, path, mode, AT_EACCESS));
}

// The paths are after the descriptors. One without a path has that of the one before.
static int host_accessx_np(const struct accessx_descriptor *list, size_t size, int *results, uid_t) {
    if (size > ACCESSX_MAX_TABLESIZE) {
        return shim_fail(ENOMEM);
    }
    if (size < sizeof(*list)) {
        return shim_fail(EINVAL);
    }
    size_t count = MIN(size, list[0].ad_name_offset) / sizeof(*list);
    if (count > ACCESSX_MAX_DESCRIPTORS) {
        return shim_fail(ENOMEM);
    }
    int errors[ACCESSX_MAX_DESCRIPTORS];
    const char *path = nullptr;
    for (size_t i = 0; i < count; ++i) {
        size_t offset = list[i].ad_name_offset;
        if (offset != 0) {
            if (offset >= size || offset < sizeof(*list)) {
                return shim_fail(EINVAL);
            }
            count = MIN(count, offset / sizeof(*list));
            path = (const char *)list + offset;
        }
        errors[i] = access_error(path, list[i].ad_flags);
    }
    memcpy(results, errors, count * sizeof(*errors));
    return 0;
}

// MARK: - Calls about two files

static int host_renameatx_np(int fromfd, const char *from, int tofd, const char *to, unsigned int flags) {
    char source[DARWIN_PATH_MAX], target[DARWIN_PATH_MAX];
    return shim_renameatx_np(fromfd, convert(from, source), tofd, convert(to, target), flags);
}

static int host_renameat(int fromfd, const char *from, int tofd, const char *to) {
    return host_renameatx_np(fromfd, from, tofd, to, 0);
}

static int host_renamex_np(const char *from, const char *to, unsigned int flags) {
    return host_renameatx_np(AT_FDCWD, from, AT_FDCWD, to, flags);
}

static int host_rename(const char *from, const char *to) {
    return host_renameatx_np(AT_FDCWD, from, AT_FDCWD, to, 0);
}

static int host_linkat(int fromfd, const char *from, int tofd, const char *to, int flags) {
    char source[DARWIN_PATH_MAX], target[DARWIN_PATH_MAX];
    return shim_linkat(fromfd, convert(from, source), tofd, convert(to, target), flags);
}

static int host_link(const char *from, const char *to) {
    return host_linkat(AT_FDCWD, from, AT_FDCWD, to, 0);
}

static int host_clonefileat(int fromfd, const char *from, int tofd, const char *to, uint32_t flags) {
    char source[DARWIN_PATH_MAX], target[DARWIN_PATH_MAX];
    return shim_clonefileat(fromfd, convert(from, source), tofd, convert(to, target), flags);
}

static int host_clonefile(const char *from, const char *to, uint32_t flags) {
    return host_clonefileat(AT_FDCWD, from, AT_FDCWD, to, flags);
}

static int host_fclonefileat(int fd, int dirfd, const char *path, uint32_t flags) {
    DARWIN_HOST_BYPASS;
    bool host = !darwin_vfd_is_virtual(fd) && HOST_CALL((int)is_host_at(dirfd, path));
    if (host) {
        return fclonefileat(fd, dirfd, path, flags);
    }
    char target[DARWIN_PATH_MAX];
    return shim_fclonefileat(fd, dirfd, convert(path, target), flags);
}

// MARK: - Calls that tell a path

static bool fcntl_has_argument(int command) {
    switch (command) {
    case F_GETFD:
    case F_GETFL:
    case F_GETOWN:
    case F_FULLFSYNC:
    case F_BARRIERFSYNC:
    case F_CHKCLEAN:
    case F_GETPROTECTIONCLASS:
    case F_GETPROTECTIONLEVEL:
        return false;
    default:
        return true;
    }
}

static int host_fcntl(int fd, int command, ...) {
    intptr_t argument = 0;
    if (fcntl_has_argument(command)) {
        va_list arguments;
        va_start(arguments, command);
        argument = va_arg(arguments, intptr_t);
        va_end(arguments);
    }
    int result = shim_fcntl(fd, command, argument);
    if (result == 0 && (command == F_GETPATH || command == F_GETPATH_NOFIRMLINK || command == F_GETPATH_MTMINFO)) {
        to_host((char *)argument, MAXPATHLEN);
    }
    return result;
}

static int host_getattrlistat(int dirfd, const char *path, void *list, void *buffer, size_t size,
                              unsigned long options) {
    int result = shim_getattrlistat(dirfd, path, list, buffer, size, options);
    if (result == 0) {
        darwin_attributes_to_host(list, (uint32_t)options, buffer, size);
    }
    return result;
}

static int host_getattrlist(const char *path, void *list, void *buffer, size_t size, unsigned int options) {
    return host_getattrlistat(AT_FDCWD, path, list, buffer, size, options);
}

static int host_fgetattrlist(int fd, void *list, void *buffer, size_t size, unsigned int options) {
    int result = shim_fgetattrlist(fd, list, buffer, size, options);
    if (result == 0) {
        darwin_attributes_to_host(list, options, buffer, size);
    }
    return result;
}

static int host_statfs(const char *path, struct statfs *info) {
    int result = shim_statfs(path, info);
    if (result == 0) {
        to_host(info->f_mntonname, sizeof(info->f_mntonname));
    }
    return result;
}

static int host_fstatfs(int fd, struct statfs *info) {
    int result = darwin_fd_statfs(fd, info);
    if (result == 0) {
        to_host(info->f_mntonname, sizeof(info->f_mntonname));
    }
    return result;
}

static int host_statfs_ext(const char *path, struct statfs *info, int flags) {
    (void)flags;
    return host_statfs(path, info);
}

static int host_fstatfs_ext(int fd, struct statfs *info, int flags) {
    (void)flags;
    return host_fstatfs(fd, info);
}

static int host_getfsstat(struct statfs *buffer, int size, int mode) {
    DARWIN_HOST_BYPASS;
    int count = getfsstat(buffer, size, mode);
    if (count < 0) {
        return count;
    }
    size_t capacity = buffer == nullptr ? 0 : (size_t)size / sizeof(*buffer) - (size_t)count;
    int images = darwin_images_statfs(&buffer[count], capacity);
    if (buffer == nullptr) {
        return count + images;
    }
    int added = (size_t)images < capacity ? images : (int)capacity;
    for (int i = count; i < count + added; ++i) {
        to_host(buffer[i].f_mntonname, sizeof(buffer[i].f_mntonname));
    }
    return count + added;
}

static ssize_t host_fsgetpath(char *buffer, size_t size, fsid_t *fsid, uint64_t object) {
    DARWIN_HOST_BYPASS;
    ssize_t length = HOST_CALL(fsgetpath(buffer, size, fsid, object));
    if (length >= 0) {
        return length;
    }
    char path[PATH_MAX];
    if (HOST_CALL(shim_fsgetpath(path, sizeof(path), fsid, object)) < 0) {
        return shim_result(length);
    }
    HOST_CALL((to_host(path, sizeof(path)), 0));
    length = (ssize_t)strlen(path) + 1;
    if ((size_t)length > size) {
        errno = ENOSPC;
        return -1;
    }
    memcpy(buffer, path, (size_t)length);
    return length;
}

// MARK: - Calls with an access control list

static uid_t owner_of(uid_t id) {
    return id == KAUTH_UID_NONE ? (uid_t)-1 : id;
}

static int apply_extended_security(const darwin_node *node, int fd, void *list) {
    if (list == nullptr) {
        return 0;
    }
    if (!darwin_node_ops(node)->host_files) {
        if (list == _FILESEC_REMOVE_ACL) {
            return darwin_image_set_filesec(node, _FILESEC_REMOVE_ACL, 0);
        }
        const struct kauth_filesec *fsec = list;
        if (fsec->fsec_magic != KAUTH_FILESEC_MAGIC ||
            (fsec->fsec_entrycount != KAUTH_FILESEC_NOACL && fsec->fsec_entrycount > KAUTH_ACL_MAX_ENTRIES)) {
            return shim_fail(EINVAL);
        }
        return darwin_image_set_filesec(node, fsec, KAUTH_FILESEC_COPYSIZE(fsec));
    }
    DARWIN_HOST_BYPASS;
    filesec_t host_sec = filesec_init();
    if (host_sec == nullptr) {
        return -1;
    }
    int result = 0;
    if (list == _FILESEC_REMOVE_ACL) {
        result = filesec_set_property(host_sec, FILESEC_ACL, _FILESEC_REMOVE_ACL);
    } else {
        const struct kauth_filesec *fsec = list;
        if (fsec->fsec_magic != KAUTH_FILESEC_MAGIC ||
            (fsec->fsec_entrycount != KAUTH_FILESEC_NOACL && fsec->fsec_entrycount > KAUTH_ACL_MAX_ENTRIES)) {
            result = shim_fail(EINVAL);
        } else {
            static const guid_t none = {};
            if (memcmp(&fsec->fsec_owner, &none, sizeof(none)) != 0) {
                result = filesec_set_property(host_sec, FILESEC_UUID, &fsec->fsec_owner);
            }
            if (result == 0 && memcmp(&fsec->fsec_group, &none, sizeof(none)) != 0) {
                result = filesec_set_property(host_sec, FILESEC_GRPUUID, &fsec->fsec_group);
            }
            if (result == 0) {
                if (fsec->fsec_entrycount == 0 || fsec->fsec_entrycount == KAUTH_FILESEC_NOACL) {
                    result = filesec_set_property(host_sec, FILESEC_ACL, _FILESEC_REMOVE_ACL);
                } else {
                    acl_t acl = acl_copy_int_native(fsec);
                    if (acl == nullptr) {
                        result = -1;
                    } else {
                        result = filesec_set_property(host_sec, FILESEC_ACL, &acl);
                        HOST_CALL(acl_free(acl));
                    }
                }
            }
        }
    }
    if (result == 0) {
        char host[PATH_MAX];
        result = fd >= 0                                  ? fchmodx_np(fd, host_sec)
                 : darwin_node_host_path(node, host) == 0 ? chmodx_np(host, host_sec)
                                                          : -1;
    }
    HOST_CALL((filesec_free(host_sec), 0));
    return result;
}

static int host_open_extended(const char *path, int flags, uid_t owner, gid_t group, int mode, void *list) {
    bool creates = (flags & O_CREAT) != 0 && shim_access(path, F_OK) != 0;
    int fd = shim_open(path, flags, mode == -1 ? 0666 : mode);
    if (fd >= 0 && creates) {
        int err = 0;
        if (owner_of(owner) != (uid_t)-1 || owner_of(group) != (gid_t)-1) {
            err = shim_fchown(fd, owner_of(owner), owner_of(group));
        }
        if (err == 0 && list != nullptr) {
            DARWIN_NODE(node);
            err = darwin_fd_find(fd, &node, !darwin_vfd_is_virtual(fd)) ? apply_extended_security(&node, fd, list) : -1;
        }
        if (err != 0) {
            HOST_CALL(shim_close(fd));
            HOST_CALL(shim_unlink(path));
            return -1;
        }
    }
    return fd;
}

static int host_mkdir_extended(const char *path, uid_t owner, gid_t group, int mode, void *list) {
    int result = shim_mkdirat(AT_FDCWD, path, mode == -1 ? 0777 : (mode_t)mode);
    if (result == 0) {
        int err = 0;
        if (owner_of(owner) != (uid_t)-1 || owner_of(group) != (gid_t)-1) {
            err = shim_fchownat(AT_FDCWD, path, owner_of(owner), owner_of(group), AT_SYMLINK_NOFOLLOW);
        }
        if (err == 0 && list != nullptr) {
            DARWIN_NODE(node);
            err = darwin_node_resolve_at(AT_FDCWD, path, false, &node) && node.exists
                      ? apply_extended_security(&node, -1, list)
                      : -1;
        }
        if (err != 0) {
            HOST_CALL(shim_rmdir(path));
            return -1;
        }
    }
    return result;
}

static int fill_extended_security(const darwin_node *node, int fd, void *list, size_t *size) {
    if (list == nullptr || size == nullptr) {
        return 0;
    }
    uint8_t raw[KAUTH_FILESEC_SIZE(KAUTH_ACL_MAX_ENTRIES)];
    ssize_t length = 0;
    if (!darwin_node_ops(node)->host_files) {
        length = darwin_image_get_filesec(node, 0, raw, sizeof(raw));
        if (length < 0) {
            return -1;
        }
    } else {
        DARWIN_HOST_BYPASS;
        char host[PATH_MAX];
        acl_t acl;
        int status =
            HOST_CALL((acl = fd >= 0                                  ? acl_get_fd_np(fd, ACL_TYPE_EXTENDED)
                             : darwin_node_host_path(node, host) == 0 ? acl_get_link_np(host, ACL_TYPE_EXTENDED)
                                                                      : nullptr)
                          ? 0
                          : -1);
        if (acl != nullptr) {
            ssize_t acl_len = acl_size(acl);
            length = acl_len > 0 && acl_len <= (ssize_t)sizeof(raw) ? acl_copy_ext_native(raw, acl, acl_len) : -1;
            HOST_CALL(acl_free(acl));
            if (length < (ssize_t)KAUTH_FILESEC_SIZE(0)) {
                return shim_fail(EINVAL);
            }
        } else if (status != -ENOENT && status != -ENOTSUP) {
            return shim_result(status);
        }
    }
    if (length == 0) {
        struct kauth_filesec *fsec = (struct kauth_filesec *)raw;
        memset(fsec, 0, KAUTH_FILESEC_SIZE(0));
        fsec->fsec_magic = KAUTH_FILESEC_MAGIC;
        fsec->fsec_entrycount = KAUTH_FILESEC_NOACL;
        length = (ssize_t)KAUTH_FILESEC_SIZE(0);
    }
    if (*size >= (size_t)length) {
        memcpy(list, raw, (size_t)length);
    }
    *size = (size_t)length;
    return 0;
}

static int host_stat_extended_path(const char *path, bool follow, struct stat *info, void *list, size_t *size) {
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at(AT_FDCWD, path, follow, &node) || darwin_node_stat(&node, info) != 0) {
        return -1;
    }
    return fill_extended_security(&node, -1, list, size);
}

static int host_stat_extended(const char *path, struct stat *info, void *list, size_t *size) {
    return host_stat_extended_path(path, true, info, list, size);
}

static int host_lstat_extended(const char *path, struct stat *info, void *list, size_t *size) {
    return host_stat_extended_path(path, false, info, list, size);
}

static int host_fstat_extended(int fd, struct stat *info, void *list, size_t *size) {
    if (shim_fstat(fd, info) != 0) {
        return -1;
    }
    if (list == nullptr || size == nullptr) {
        return 0;
    }
    DARWIN_NODE(node);
    return darwin_fd_find(fd, &node, false) ? fill_extended_security(&node, fd, list, size) : -1;
}

static int host_chmod_extended(const char *path, uid_t owner, gid_t group, int mode, void *list) {
    if ((owner_of(owner) != (uid_t)-1 || owner_of(group) != (gid_t)-1) &&
        shim_fchownat(AT_FDCWD, path, owner_of(owner), owner_of(group), 0) != 0) {
        return -1;
    }
    if (mode != -1 && shim_fchmodat(AT_FDCWD, path, (mode_t)mode, 0) != 0) {
        return -1;
    }
    if (list == nullptr) {
        return 0;
    }
    DARWIN_NODE(node);
    if (!darwin_node_lookup(AT_FDCWD, path, true, DARWIN_ACCESS_OWNER, &node)) {
        return -1;
    }
    return apply_extended_security(&node, -1, list);
}

static int host_fchmod_extended(int fd, uid_t owner, gid_t group, int mode, void *list) {
    if ((owner_of(owner) != (uid_t)-1 || owner_of(group) != (gid_t)-1) &&
        shim_fchown(fd, owner_of(owner), owner_of(group)) != 0) {
        return -1;
    }
    if (mode != -1 && shim_fchmod(fd, (mode_t)mode) != 0) {
        return -1;
    }
    if (list == nullptr) {
        return 0;
    }
    DARWIN_NODE(node);
    if (!darwin_fd_writable(fd, "file-write-xattr", &node)) {
        return -1;
    }
    const darwin_cred *cred = darwin_cred_current();
    if (cred->uid != 0 && node.mount != nullptr && cred->uid != node.host.st_uid) {
        return shim_fail(EPERM);
    }
    return apply_extended_security(&node, fd, list);
}

#ifdef DARWIN_WORKER
// A host library can keep the mapping when the program ends.
static void *host_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset) {
    DARWIN_HOST_BYPASS;
    if ((flags & MAP_ANON) != 0) {
        return mmap(address, size, protection, flags, fd, offset);
    }
    if ((flags & MAP_SHARED) != 0 && (protection & PROT_WRITE) != 0) {
        shim_fail(ENOTSUP);
        return MAP_FAILED;
    }
    int copy = darwin_vfd_open_copy(fd);
    if (copy < 0) {
        shim_fail(copy == -EBADF ? EACCES : -copy);
        return MAP_FAILED;
    }
    void *mapped = mmap(address, size, protection, flags, copy, offset);
    HOST_CALL(close(copy));
    return mapped;
}
#endif

// MARK: - Extensions

// A process that gets an extension opens the file by itself.
static char *host_sandbox_extension_issue_file(const char *extension, const char *path, uint32_t flags) {
    DARWIN_HOST_BYPASS;
    char published[PATH_MAX];
    int status = darwin_host_path_publish(extension, path, published);
    if (status < 0) {
        return nullptr;
    }
    return sandbox_extension_issue_file(extension, status > 0 ? published : path, flags);
}

static char *host_sandbox_extension_issue_file_to_process(const char *extension, const char *path, uint32_t flags,
                                                          const audit_token_t *process) {
    DARWIN_HOST_BYPASS;
    char published[PATH_MAX];
    int status = darwin_host_path_publish(extension, path, published);
    if (status < 0) {
        return nullptr;
    }
    return sandbox_extension_issue_file_to_process(extension, status > 0 ? published : path, flags, process);
}

static char *host_sandbox_extension_issue_file_to_process_by_pid(const char *extension, const char *path,
                                                                 uint32_t flags, pid_t pid) {
    DARWIN_HOST_BYPASS;
    char published[PATH_MAX];
    int status = darwin_host_path_publish(extension, path, published);
    if (status < 0) {
        return nullptr;
    }
    return sandbox_extension_issue_file_to_process_by_pid(extension, status > 0 ? published : path, flags, pid);
}

// MARK: - Table

#define CALL(name) DARWIN_HOST_CALL_##name

static const host_call calls[DARWIN_HOST_CALL_COUNT] = {
    [CALL(open)] = {ON_PATH, 0, nullptr},
    [CALL(openat)] = {ON_PATH_AT, 0, nullptr},
    [CALL(open_dprotected_np)] = {ON_PATH, 0, nullptr},
    [CALL(openat_dprotected_np)] = {ON_PATH_AT, 0, nullptr},
    [CALL(__open_extended)] = {ON_PATH, 0, host_open_extended},
    [CALL(guarded_open_np)] = {ON_PATH, 0, nullptr},
    [CALL(guarded_open_dprotected_np)] = {ON_PATH, 0, nullptr},
    [CALL(close)] = {ON_FILE, 0, nullptr},
    [CALL(guarded_close_np)] = {ON_FILE, 0, nullptr},
    [CALL(change_fdguard_np)] = {ON_FILE, 0, nullptr},
    [CALL(dup)] = {ON_FILE, 0, nullptr},
    [CALL(dup2)] = {ON_FILES, 0, nullptr},
    [CALL(dup3)] = {ON_FILES, 0, nullptr},
    [CALL(fcntl)] = {ON_FILE, 0, host_fcntl},
    [CALL(ioctl)] = {ON_FILE, 0, nullptr},
    [CALL(flock)] = {ON_FILE, 0, nullptr},
    [CALL(read)] = {ON_FILE, 0, nullptr},
    [CALL(readv)] = {ON_FILE, 0, nullptr},
    [CALL(pread)] = {ON_FILE, 0, nullptr},
    [CALL(preadv)] = {ON_FILE, 0, nullptr},
    [CALL(write)] = {ON_FILE, 0, nullptr},
    [CALL(writev)] = {ON_FILE, 0, nullptr},
    [CALL(pwrite)] = {ON_FILE, 0, nullptr},
    [CALL(pwritev)] = {ON_FILE, 0, nullptr},
    [CALL(guarded_write_np)] = {ON_FILE, 0, nullptr},
    [CALL(guarded_pwrite_np)] = {ON_FILE, 0, nullptr},
    [CALL(guarded_writev_np)] = {ON_FILE, 0, nullptr},
    [CALL(lseek)] = {ON_FILE, 0, nullptr},
    [CALL(ftruncate)] = {ON_FILE, 0, nullptr},
    [CALL(truncate)] = {ON_PATH, 0, nullptr},
    [CALL(fsync)] = {ON_FILE, 0, nullptr},
    [CALL(fdatasync)] = {ON_FILE, 0, nullptr},
#ifdef DARWIN_WORKER
    [CALL(mmap)] = {ON_FILE, 4, host_mmap},
#else
    [CALL(mmap)] = {ON_FILE, 4, nullptr},
    [CALL(munmap)] = {ALWAYS, 0, nullptr},
    [CALL(msync)] = {ALWAYS, 0, nullptr},
#endif
    [CALL(sendfile)] = {ON_FILE, 0, nullptr},
    [CALL(fileport_makeport)] = {ALWAYS, 0, nullptr},
    [CALL(fileport_makefd)] = {ALWAYS, 0, host_fileport_makefd},
    [CALL(stat)] = {ON_PATH, 0, nullptr},
    [CALL(lstat)] = {ON_PATH, 0, nullptr},
    [CALL(fstat)] = {ON_FILE, 0, nullptr},
    [CALL(fstatat)] = {ON_PATH_AT, 0, nullptr},
    [CALL(__stat64_extended)] = {ON_PATH, 0, host_stat_extended},
    [CALL(__lstat64_extended)] = {ON_PATH, 0, host_lstat_extended},
    [CALL(__fstat64_extended)] = {ON_FILE, 0, host_fstat_extended},
    [CALL(statfs)] = {ON_PATH, 0, host_statfs},
    [CALL(fstatfs)] = {ON_FILE, 0, host_fstatfs},
    [CALL(statfs_ext)] = {ON_PATH, 0, host_statfs_ext},
    [CALL(fstatfs_ext)] = {ON_FILE, 0, host_fstatfs_ext},
    [CALL(getfsstat)] = {ALWAYS, 0, host_getfsstat},
    [CALL(pathconf)] = {ON_PATH, 0, nullptr},
    [CALL(fpathconf)] = {ON_FILE, 0, nullptr},
    [CALL(getattrlist)] = {ON_PATH, 0, host_getattrlist},
    [CALL(getattrlistat)] = {ON_PATH_AT, 0, host_getattrlistat},
    [CALL(fgetattrlist)] = {ON_FILE, 0, host_fgetattrlist},
    [CALL(getattrlistbulk)] = {ON_FILE, 0, nullptr},
    [CALL(setattrlist)] = {ON_PATH, 0, nullptr},
    [CALL(setattrlistat)] = {ON_PATH_AT, 0, nullptr},
    [CALL(fsetattrlist)] = {ON_FILE, 0, nullptr},
    [CALL(fsgetpath)] = {ALWAYS, 0, host_fsgetpath},
    [CALL(access)] = {ON_PATH, 0, nullptr},
    [CALL(faccessat)] = {ON_PATH_AT, 0, nullptr},
    [CALL(accessx_np)] = {ALWAYS, 0, host_accessx_np},
    [CALL(__access_extended)] = {ALWAYS, 0, host_accessx_np},
    [CALL(chmod)] = {ON_PATH, 0, nullptr},
    [CALL(fchmod)] = {ON_FILE, 0, nullptr},
    [CALL(fchmodat)] = {ON_PATH_AT, 0, nullptr},
    [CALL(__chmod_extended)] = {ON_PATH, 0, host_chmod_extended},
    [CALL(__fchmod_extended)] = {ON_FILE, 0, host_fchmod_extended},
    [CALL(chown)] = {ON_PATH, 0, nullptr},
    [CALL(lchown)] = {ON_PATH, 0, nullptr},
    [CALL(fchown)] = {ON_FILE, 0, nullptr},
    [CALL(fchownat)] = {ON_PATH_AT, 0, nullptr},
    [CALL(chflags)] = {ON_PATH, 0, nullptr},
    [CALL(fchflags)] = {ON_FILE, 0, nullptr},
    [CALL(fchflagsat)] = {ON_PATH_AT, 0, nullptr},
    [CALL(utimes)] = {ON_PATH, 0, nullptr},
    [CALL(futimes)] = {ON_FILE, 0, nullptr},
    [CALL(futimens)] = {ON_FILE, 0, nullptr},
    [CALL(utimensat)] = {ON_PATH_AT, 0, nullptr},
    [CALL(getxattr)] = {ON_PATH, 0, nullptr},
    [CALL(fgetxattr)] = {ON_FILE, 0, nullptr},
    [CALL(setxattr)] = {ON_PATH, 0, nullptr},
    [CALL(fsetxattr)] = {ON_FILE, 0, nullptr},
    [CALL(listxattr)] = {ON_PATH, 0, nullptr},
    [CALL(flistxattr)] = {ON_FILE, 0, nullptr},
    [CALL(removexattr)] = {ON_PATH, 0, nullptr},
    [CALL(fremovexattr)] = {ON_FILE, 0, nullptr},
    [CALL(fsctl)] = {ON_PATH, 0, nullptr},
    [CALL(ffsctl)] = {ON_FILE, 0, nullptr},
    [CALL(mkdir)] = {ON_PATH, 0, nullptr},
    [CALL(mkdirat)] = {ON_PATH_AT, 0, nullptr},
    [CALL(__mkdir_extended)] = {ON_PATH, 0, host_mkdir_extended},
    [CALL(mkfifo)] = {ON_PATH, 0, nullptr},
    [CALL(mkfifoat)] = {ON_PATH_AT, 0, nullptr},
    [CALL(mknod)] = {ON_PATH, 0, nullptr},
    [CALL(mknodat)] = {ON_PATH_AT, 0, nullptr},
    [CALL(symlink)] = {ON_PATH, 1, nullptr},
    [CALL(symlinkat)] = {ON_PATH_AT, 1, nullptr},
    [CALL(readlink)] = {ON_PATH, 0, nullptr},
    [CALL(readlinkat)] = {ON_PATH_AT, 0, nullptr},
    [CALL(freadlink)] = {ON_FILE, 0, nullptr},
    [CALL(unlink)] = {ON_PATH, 0, nullptr},
    [CALL(unlinkat)] = {ON_PATH_AT, 0, nullptr},
    [CALL(rmdir)] = {ON_PATH, 0, nullptr},
    [CALL(rename)] = {ON_PATHS, 0, host_rename},
    [CALL(renamex_np)] = {ON_PATHS, 0, host_renamex_np},
    [CALL(renameat)] = {ON_PATHS_AT, 0, host_renameat},
    [CALL(renameatx_np)] = {ON_PATHS_AT, 0, host_renameatx_np},
    [CALL(link)] = {ON_PATHS, 0, host_link},
    [CALL(linkat)] = {ON_PATHS_AT, 0, host_linkat},
    [CALL(clonefile)] = {ON_PATHS, 0, host_clonefile},
    [CALL(clonefileat)] = {ON_PATHS_AT, 0, host_clonefileat},
    [CALL(fclonefileat)] = {ALWAYS, 0, host_fclonefileat},
    [CALL(chdir)] = {ON_PATH, 0, nullptr},
    [CALL(fchdir)] = {ON_DIRECTORY, 0, nullptr},
    [CALL(__pthread_chdir)] = {ON_PATH, 0, nullptr},
    [CALL(__pthread_fchdir)] = {ON_DIRECTORY, 0, nullptr},
    [CALL(__getdirentries64)] = {ON_FILE, 0, nullptr},
    [CALL(sandbox_extension_issue_file)] = {ALWAYS, 0, host_sandbox_extension_issue_file},
    [CALL(sandbox_extension_issue_file_to_process)] = {ALWAYS, 0, host_sandbox_extension_issue_file_to_process},
    [CALL(sandbox_extension_issue_file_to_process_by_pid)] = {ALWAYS, 0,
                                                              host_sandbox_extension_issue_file_to_process_by_pid},
};

// The forms that libsystem_kernel has of a call. The second of each two is no cancellation point.
typedef enum : uint8_t {
    LIBRARY,
    LIBRARY_PLAIN,
    SYSTEM_CALL,
    SYSTEM_CALL_PLAIN,
    FORM_COUNT,
} call_form;

// In the order of darwin_host_call_variants.
static const call_form forms[DARWIN_HOST_CALL_VARIANTS] = {
    LIBRARY, LIBRARY_PLAIN, SYSTEM_CALL, SYSTEM_CALL_PLAIN, LIBRARY, LIBRARY,
};

// The last argument is the first one on the stack.
enum { ARGUMENTS = 9 };

typedef uintptr_t (*host_function)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                                   uintptr_t, uintptr_t);

static host_function originals[DARWIN_HOST_CALL_COUNT][FORM_COUNT];
static host_function replacements[DARWIN_HOST_CALL_COUNT][2];

static bool concerns(uint16_t index, const uintptr_t *arguments) {
    const host_call *call = &calls[index];
    const uintptr_t *argument = &arguments[call->argument];
    switch (call->kind) {
    case UNUSED:
        return false;
    case ON_FILE: {
        int fd = (int)argument[0];
        if (darwin_vfd_is_virtual(fd)) {
            return true;
        }
        switch (index) {
        case CALL(close):
        case CALL(guarded_close_np):
        case CALL(dup):
        case CALL(__getdirentries64):
        case CALL(getattrlistbulk):
            return darwin_resource_directory(fd);
        case CALL(fcntl): {
            int command = (int)argument[1];
            return (command == F_DUPFD || command == F_DUPFD_CLOEXEC || command == F_DUPFD_CLOFORK) &&
                   darwin_resource_directory(fd);
        }
        default:
            return false;
        }
    }
    case ON_FILES:
        return darwin_vfd_is_virtual((int)argument[0]) || darwin_vfd_is_virtual((int)argument[1]) ||
               darwin_resource_directory((int)argument[0]) || darwin_resource_directory((int)argument[1]);
    case ON_DIRECTORY:
        return !is_host_directory((int)argument[0]);
    case ON_PATH:
        return !is_host_at(AT_FDCWD, (const char *)argument[0]);
    case ON_PATH_AT:
        return !is_host_at((int)argument[0], (const char *)argument[1]);
    case ON_PATHS:
        return !is_host_at(AT_FDCWD, (const char *)argument[0]) || !is_host_at(AT_FDCWD, (const char *)argument[1]);
    case ON_PATHS_AT:
        return !is_host_at((int)argument[0], (const char *)argument[1]) ||
               !is_host_at((int)argument[2], (const char *)argument[3]);
    case ALWAYS:
        return true;
    }
}

// The register that has the last argument of a system call whose function takes it from the stack, or 0.
static uint8_t stacked_argument(uint16_t index) {
    switch (index) {
    case CALL(open):
    case CALL(fcntl):
    case CALL(ioctl):
        return 2;
    case CALL(openat):
        return 3;
    case CALL(open_dprotected_np):
    case CALL(guarded_open_np):
        return 4;
    case CALL(openat_dprotected_np):
        return 5;
    case CALL(guarded_open_dprotected_np):
        return 6;
    default:
        return 0;
    }
}

static bool only_reads(uint16_t index, const uintptr_t *arguments, int *open_flags) {
    size_t flags;
    switch (index) {
    case CALL(open):
    case CALL(open_dprotected_np):
    case CALL(__open_extended):
        flags = 1;
        break;
    case CALL(openat):
    case CALL(openat_dprotected_np):
        flags = 2;
        break;
    case CALL(guarded_open_np):
    case CALL(guarded_open_dprotected_np):
        flags = 3;
        break;
    case CALL(stat):
    case CALL(lstat):
    case CALL(fstatat):
    case CALL(__stat64_extended):
    case CALL(__lstat64_extended):
    case CALL(access):
    case CALL(faccessat):
    case CALL(readlink):
    case CALL(readlinkat):
    case CALL(getattrlist):
    case CALL(getattrlistat):
    case CALL(statfs):
    case CALL(statfs_ext):
    case CALL(pathconf):
    case CALL(getxattr):
    case CALL(listxattr):
        return true;
    default:
        return false;
    }
    *open_flags = (int)arguments[flags];
    return (*open_flags & (O_ACCMODE | O_CREAT | O_TRUNC | O_APPEND | O_EXCL)) == 0;
}

// After the host entered a directory of its own.
static void leave_container_directory(uint16_t index) {
    switch (index) {
    case CALL(chdir):
    case CALL(fchdir):
        darwin_vfd_clear_cwd(false);
        break;
    case CALL(__pthread_chdir):
    case CALL(__pthread_fchdir):
        darwin_vfd_clear_cwd(true);
        break;
    default:
        return;
    }
    atomic_store_explicit(&host_cwd_used, true, memory_order_relaxed);
}

static uintptr_t invoke(host_function function, const uintptr_t arguments[ARGUMENTS]) {
    return function(arguments[0], arguments[1], arguments[2], arguments[3], arguments[4], arguments[5], arguments[6],
                    arguments[7], arguments[8]);
}

static uintptr_t dispatch(uint16_t index, call_form form, uintptr_t arguments[ARGUMENTS]) {
    const host_call *call = &calls[index];
    {
        DARWIN_HOST_BYPASS;
        bool concerned = HOST_CALL((int)concerns(index, arguments));
        if (!concerned) {
            uintptr_t result = invoke(originals[index][form], arguments);
            if ((int)result == 0) {
                leave_container_directory(index);
            }
            return result;
        }
    }
    char guest[DARWIN_PATH_MAX];
    const char *resource = nullptr;
    size_t base = 0;
    int open_flags = -1;
    if (call->kind == ON_PATH || call->kind == ON_PATH_AT) {
        uintptr_t *argument = &arguments[call->argument + (call->kind == ON_PATH_AT)];
        const char *given = (const char *)*argument, *path = convert(given, guest);
        if (path && path == given && only_reads(index, arguments, &open_flags)) {
            int dirfd = call->kind == ON_PATH_AT ? (int)arguments[call->argument] : AT_FDCWD;
            resource = system_resource(dirfd, path, guest, &base);
        }
        *argument = (uintptr_t)path;
    }
    uint8_t stacked = form == SYSTEM_CALL || form == SYSTEM_CALL_PLAIN ? stacked_argument(index) : 0;
    if (stacked != 0) {
        arguments[ARGUMENTS - 1] = arguments[stacked];
    }
    host_function replacement = replacements[index][form == LIBRARY_PLAIN || form == SYSTEM_CALL_PLAIN];
    if (!resource) {
        return invoke(replacement, arguments);
    }
    // pathconf(2) also returns -1 without an error.
    uintptr_t result;
    int status = HOST_CALL((int)(result = invoke(replacement, arguments)) == -1 ? -1 : 0);
    if (status != -ENOENT && status != -ENOTDIR) {
        if (status < 0) {
            errno = -status;
        } else if (open_flags != -1 && (int)result >= 0) {
            return darwin_resource_opened((int)result, resource, open_flags);
        }
        return result;
    }
    DARWIN_HOST_BYPASS;
    if (base && call->kind == ON_PATH_AT) {
        guest[base] = '\0';
        int directory = open(guest, O_SEARCH | O_CLOEXEC);
        if (directory < 0) {
            return -1;
        }
        arguments[call->argument] = (uintptr_t)directory;
        result = invoke(originals[index][form], arguments);
        HOST_CALL(close(directory));
        return result;
    }
    if (call->kind == ON_PATH) {
        arguments[call->argument] = (uintptr_t)resource;
    }
    return invoke(originals[index][form], arguments);
}

#define HANDLER(name, form)                                                                                            \
    static uintptr_t handle_##form##_##name(uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4,      \
                                            uintptr_t a5, uintptr_t a6, uintptr_t a7, uintptr_t a8) {                  \
        return dispatch(DARWIN_HOST_CALL_##name, form, (uintptr_t[ARGUMENTS]){a0, a1, a2, a3, a4, a5, a6, a7, a8});    \
    }
#define HANDLERS(name)                                                                                                 \
    HANDLER(name, LIBRARY)                                                                                             \
    HANDLER(name, LIBRARY_PLAIN)                                                                                       \
    HANDLER(name, SYSTEM_CALL)                                                                                         \
    HANDLER(name, SYSTEM_CALL_PLAIN)
DARWIN_HOST_CALL_LIST(HANDLERS)

static const host_function handlers[DARWIN_HOST_CALL_COUNT][FORM_COUNT] = {
#define ENTRIES(name)                                                                                                  \
    {handle_LIBRARY_##name, handle_LIBRARY_PLAIN_##name, handle_SYSTEM_CALL_##name, handle_SYSTEM_CALL_PLAIN_##name},
    DARWIN_HOST_CALL_LIST(ENTRIES)
#undef ENTRIES
};

static void *prepare_handler(uint16_t index, call_form form, const char *name) {
    darwin_shim shim = {.address = calls[index].function};
    void *original = dlsym(RTLD_DEFAULT, name);
    if (calls[index].kind == UNUSED || original == nullptr ||
        (shim.address == nullptr && !darwin_shim_lookup(darwin_host_call_names[index], &shim))) {
        return nullptr;
    }
    originals[index][form] = (host_function)original;
    replacements[index][0] = (host_function)shim.address;
    replacements[index][1] = (host_function)(shim.plain ?: shim.address);
    return (void *)handlers[index][form];
}

void *darwin_host_call_handler(const char *name) {
    DARWIN_HOST_BYPASS;
    for (uint16_t index = 0; index < DARWIN_HOST_CALL_COUNT; ++index) {
        for (size_t variant = 0; variant < DARWIN_HOST_CALL_VARIANTS; ++variant) {
            char candidate[64];
            snprintf(candidate, sizeof(candidate), darwin_host_call_variants[variant], darwin_host_call_names[index]);
            if (strcmp(candidate, name) == 0) {
                return prepare_handler(index, forms[variant], name);
            }
        }
    }
    return nullptr;
}

void darwin_host_calls_init(void) {
    char path[PATH_MAX];
    uint32_t size = sizeof(path);
    if (_NSGetExecutablePath(path, &size) != 0) {
        return;
    }
    for (char *slash; (slash = strrchr(path, '/')) != nullptr && slash != path;) {
        *slash = '\0';
        const char *extension = strrchr(path, '.');
        if (extension != nullptr && (strcmp(extension, ".app") == 0 || strcmp(extension, ".appex") == 0)) {
            strlcpy(darwin_host_bundle, path, PATH_MAX);
            return;
        }
    }
}
