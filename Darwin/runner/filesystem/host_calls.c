// The kernel has no path for a file of an image, and nothing but /dev/null for its descriptor. Host libraries get a
// path below `files` in the run directory, which darwin_path_to_host makes, and descriptors as they are. Their calls to
// the kernel go to the functions of the program when they are about such a file, and to the kernel otherwise.
#include "runner/filesystem/host_calls.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/resolve.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/slots.h"
#include "runner/loader/symbols.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/hold.h"
#include "shared/volume.h"

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/acl.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/kauth.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <unistd.h>

int shim_fgetattrlist(int fd, void *list, void *buffer, size_t size, unsigned int options);
int shim_getattrlistat(int dirfd, const char *path, void *list, void *buffer, size_t size, unsigned long options);
int shim_clonefileat(int fromfd, const char *from, int tofd, const char *to, uint32_t flags);
int shim_fclonefileat(int fd, int dirfd, const char *path, uint32_t flags);
int shim_fchmod(int fd, mode_t mode);
int shim_fchown(int fd, uid_t owner, gid_t group);
int shim_fchownat(int dirfd, const char *path, uid_t owner, gid_t group, int flags);
int shim_linkat(int fromfd, const char *from, int tofd, const char *to, int flags);
int shim_renameatx_np(int fromfd, const char *from, int tofd, const char *to, unsigned int flags);
ssize_t shim_fsgetpath(char *buffer, size_t size, fsid_t *fsid, uint64_t object);
ssize_t shim___getdirentries64(int fd, char *buffer, size_t size, off_t *base);

extern ssize_t fsgetpath(char *, size_t, fsid_t *, uint64_t);
extern char *sandbox_extension_issue_file(const char *, const char *, uint32_t);
extern char *sandbox_extension_issue_file_to_process(const char *, const char *, uint32_t, const audit_token_t *);
extern char *sandbox_extension_issue_file_to_process_by_pid(const char *, const char *, uint32_t, pid_t);

typedef enum : uint8_t {
    // A descriptor.
    ON_FILE,
    // Two of them.
    ON_FILES,
    // One that the kernel has to know.
    ON_HOST_FILE,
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
    const char *name;
    call_kind kind;
    // The one that `kind` is about, or the first of them.
    uint8_t argument;
    // What a program calls for `name` if this is null.
    const void *function;
} host_call;

// MARK: - Paths

// Where the path of a file for host code continues with that in the container.
static const char *path_in_container(const char *path) {
    const char *guest = path == nullptr ? nullptr : darwin_host_path_alias(path);
    return guest == nullptr ? path : guest;
}

static bool is_ours(const char *path) {
    return path != nullptr && darwin_host_path_alias(path) != nullptr;
}

static bool is_ours_at(int dirfd, const char *path) {
    if (path == nullptr || *path == '/') {
        return is_ours(path);
    }
    darwin_vfd_file directory;
    return dirfd == AT_FDCWD ? darwin_vfd_get_cwd(&directory) : darwin_vfd_is_virtual(dirfd);
}

// The path in the container of any path that host code has.
static const char *convert(const char *path, char guest[DARWIN_PATH_MAX]) {
    if (path == nullptr || *path != '/') {
        return path;
    }
    darwin_path_to_guest(path, guest);
    return guest;
}

static void to_host(char *path, size_t size) {
    char host[PATH_MAX];
    if (darwin_guest_path_alias(path, host)) {
        strlcpy(path, host, size);
    }
}

// The paths are after the descriptors.
static int host_accessx_np(const struct accessx_descriptor *list, size_t size, int *results, uid_t uid) {
    if (size < sizeof(*list) || size > ACCESSX_MAX_TABLESIZE || !is_ours((const char *)list + list[0].ad_name_offset)) {
        return accessx_np(list, size, results, uid);
    }
    return darwin_accessx(list, size, results, true);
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
    if (!darwin_vfd_is_virtual(fd) && !is_ours_at(dirfd, path)) {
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
    ssize_t length = fsgetpath(buffer, size, fsid, object);
    if (length >= 0) {
        return length;
    }
    int saved = errno;
    char path[PATH_MAX];
    if (shim_fsgetpath(path, sizeof(path), fsid, object) < 0) {
        errno = saved;
        return -1;
    }
    to_host(path, sizeof(path));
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
                        int saved = errno;
                        acl_free(acl);
                        errno = saved;
                    }
                }
            }
        }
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
            int saved = errno;
            shim_close(fd);
            shim_unlink(path);
            errno = saved;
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
            int saved = errno;
            shim_rmdir(path);
            errno = saved;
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
        char host[PATH_MAX];
        acl_t acl = fd >= 0                                             ? acl_get_fd_np(fd, ACL_TYPE_EXTENDED)
                    : darwin_node_ops(node)->host_path(node, host) == 0 ? acl_get_link_np(host, ACL_TYPE_EXTENDED)
                                                                        : nullptr;
        if (acl != nullptr) {
            ssize_t acl_len = acl_size(acl);
            length = acl_len > 0 && acl_len <= (ssize_t)sizeof(raw) ? acl_copy_ext_native(raw, acl, acl_len) : -1;
            int saved = errno;
            acl_free(acl);
            errno = saved;
            if (length < (ssize_t)KAUTH_FILESEC_SIZE(0)) {
                return shim_fail(EINVAL);
            }
        } else if (errno != ENOENT && errno != ENOTSUP) {
            return -1;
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

// MARK: - Guarded descriptors, whose guard is only a check

static int host_guarded_open_np(const char *path, const void *guard, unsigned int guard_flags, int flags, ...) {
    (void)guard;
    (void)guard_flags;
    int mode = 0;
    if ((flags & O_CREAT) != 0) {
        va_list arguments;
        va_start(arguments, flags);
        mode = va_arg(arguments, int);
        va_end(arguments);
    }
    return shim_open(path, flags, mode);
}

static int host_guarded_open_dprotected_np(const char *path, const void *guard, unsigned int guard_flags, int flags,
                                           int protection, int protection_flags, ...) {
    (void)guard;
    (void)guard_flags;
    (void)protection;
    (void)protection_flags;
    int mode = 0;
    if ((flags & O_CREAT) != 0) {
        va_list arguments;
        va_start(arguments, protection_flags);
        mode = va_arg(arguments, int);
        va_end(arguments);
    }
    return shim_open(path, flags, mode);
}

static int host_guarded_close_np(int fd, const void *guard) {
    (void)guard;
    return shim_close(fd);
}

static ssize_t host_guarded_write_np(int fd, const void *guard, const void *buffer, size_t size) {
    (void)guard;
    return darwin_fd_write(fd, buffer, size);
}

static ssize_t host_guarded_pwrite_np(int fd, const void *guard, const void *buffer, size_t size, off_t offset) {
    (void)guard;
    return darwin_vfd_pwrite(fd, buffer, size, offset);
}

static ssize_t host_guarded_writev_np(int fd, const void *guard, const struct iovec *vectors, int count) {
    (void)guard;
    return darwin_vfd_writev(fd, vectors, count);
}

static int host_change_fdguard_np(int fd, const void *guard, unsigned int flags, const void *new_guard,
                                  unsigned int new_flags, int *fd_flags) {
    (void)fd;
    (void)guard;
    (void)flags;
    (void)new_guard;
    (void)new_flags;
    (void)fd_flags;
    return 0;
}

#if TARGET_OS_IOS
// MARK: - Calls that the C library completes

// The shared cache of a device has slots for only some functions. The C library and many others reach the rest of them
// directly, so they need descriptors that the kernel knows.

static int host_open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if ((flags & O_CREAT) != 0) {
        va_list arguments;
        va_start(arguments, flags);
        mode = (mode_t)va_arg(arguments, int);
        va_end(arguments);
    }
    int fd = shim_open(path, flags, mode);
    struct stat info;
    if (darwin_vfd_is_virtual(fd) && darwin_vfd_fstat(fd, &info) == 0 && S_ISREG(info.st_mode)) {
        darwin_vfd_use_host(fd);
    }
    return fd;
}

static int host_openat(int dirfd, const char *path, int flags, ...) {
    mode_t mode = 0;
    if ((flags & O_CREAT) != 0) {
        va_list arguments;
        va_start(arguments, flags);
        mode = (mode_t)va_arg(arguments, int);
        va_end(arguments);
    }
    int fd = darwin_open_at(dirfd, path, flags, mode);
    struct stat info;
    if (darwin_vfd_is_virtual(fd) && darwin_vfd_fstat(fd, &info) == 0 && S_ISREG(info.st_mode)) {
        darwin_vfd_use_host(fd);
    }
    return fd;
}

static FILE *host_fopen(const char *path, const char *mode) {
    int fd = darwin_stream_open(path, mode);
    if (fd < 0) {
        return nullptr;
    }
    darwin_vfd_use_host(fd);
    FILE *stream = fdopen(fd, mode);
    if (stream == nullptr) {
        darwin_close_keep_errno(fd);
    }
    return stream;
}

static char *directory_entries(const char *path, size_t *size) {
    enum : size_t { BLOCK = 32 << 10 };

    int fd = darwin_open_at(AT_FDCWD, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (fd < 0) {
        return nullptr;
    }
    char *entries = nullptr;
    ssize_t count = 1;
    for (*size = 0; count > 0; *size += (size_t)MAX(count, 0)) {
        entries = reallocf(entries, *size + BLOCK);
        off_t base;
        count = entries == nullptr ? -1 : shim___getdirentries64(fd, entries + *size, BLOCK, &base);
    }
    darwin_close_keep_errno(fd);
    if (count < 0) {
        free(entries);
        return nullptr;
    }
    return entries;
}

static DIR *host_opendir(const char *path) {
    size_t size;
    char *entries = directory_entries(path, &size);
    if (entries == nullptr) {
        return nullptr;
    }
    // The C library closes the descriptor without a slot. Other direct calls have to fail instead of using the
    // directory that this one stands in for.
    DIR *directory = opendir(darwin_runtime.run_path);
    if (directory == nullptr) {
        free(entries);
        return nullptr;
    }
    (close)(directory->__dd_fd);
    directory->__dd_fd = (open)("/dev/null", O_RDONLY | O_CLOEXEC);
    free(directory->__dd_buf);
    directory->__dd_buf = entries;
    directory->__dd_loc = 0;
    directory->__dd_len = (int)size;
    directory->__dd_size = size;
    directory->__dd_flags |= __DTF_READALL;
    return directory;
}

static char *host_getcwd(char *buffer, size_t size) {
    darwin_vfd_file directory;
    if (!darwin_vfd_get_cwd(&directory)) {
        return getcwd(buffer, size);
    }
    char guest[DARWIN_PATH_MAX], host[PATH_MAX];
    if (shim_getcwd(guest, sizeof(guest)) == nullptr || !darwin_guest_path_alias(guest, host)) {
        return nullptr;
    }
    size_t length = strlen(host) + 1;
    if (buffer != nullptr && size < length) {
        errno = size == 0 ? EINVAL : ERANGE;
        return nullptr;
    }
    return buffer == nullptr ? strdup(host) : memcpy(buffer, host, length);
}
#endif

// MARK: - Extensions

// A process that gets an extension opens the file by itself.
static char *host_sandbox_extension_issue_file(const char *extension, const char *path, uint32_t flags) {
    char published[PATH_MAX];
    const char *target = darwin_host_path_publish(path, published) ? published : path;
    return sandbox_extension_issue_file(extension, target, flags);
}

static char *host_sandbox_extension_issue_file_to_process(const char *extension, const char *path, uint32_t flags,
                                                          const audit_token_t *process) {
    char published[PATH_MAX];
    const char *target = darwin_host_path_publish(path, published) ? published : path;
    return sandbox_extension_issue_file_to_process(extension, target, flags, process);
}

static char *host_sandbox_extension_issue_file_to_process_by_pid(const char *extension, const char *path,
                                                                 uint32_t flags, pid_t pid) {
    char published[PATH_MAX];
    const char *target = darwin_host_path_publish(path, published) ? published : path;
    return sandbox_extension_issue_file_to_process_by_pid(extension, target, flags, pid);
}

// MARK: - Table

static const host_call calls[] = {
#if TARGET_OS_IOS
    {"open", ON_PATH, 0, host_open},
    {"openat", ON_PATH_AT, 0, host_openat},
    {"fopen", ON_PATH, 0, host_fopen},
    {"fdopen", ON_HOST_FILE, 0, nullptr},
    {"opendir", ON_PATH, 0, host_opendir},
    {"getcwd", ALWAYS, 0, host_getcwd},
#else
    {"open", ON_PATH, 0, nullptr},
    {"openat", ON_PATH_AT, 0, nullptr},
#endif
    {"open_dprotected_np", ON_PATH, 0, nullptr},
    {"__open_extended", ON_PATH, 0, host_open_extended},
    {"guarded_open_np", ON_PATH, 0, host_guarded_open_np},
    {"guarded_open_dprotected_np", ON_PATH, 0, host_guarded_open_dprotected_np},
    {"close", ON_FILE, 0, nullptr},
    {"guarded_close_np", ON_FILE, 0, host_guarded_close_np},
    {"change_fdguard_np", ON_FILE, 0, host_change_fdguard_np},
    {"dup", ON_FILE, 0, nullptr},
    {"dup2", ON_FILES, 0, nullptr},
    {"dup3", ON_FILES, 0, nullptr},
    {"fcntl", ON_FILE, 0, host_fcntl},
    {"ioctl", ON_FILE, 0, nullptr},
    {"flock", ON_FILE, 0, nullptr},
    {"read", ON_FILE, 0, nullptr},
    {"readv", ON_FILE, 0, nullptr},
    {"pread", ON_FILE, 0, nullptr},
    {"preadv", ON_FILE, 0, nullptr},
    {"write", ON_FILE, 0, nullptr},
    {"writev", ON_FILE, 0, nullptr},
    {"pwrite", ON_FILE, 0, nullptr},
    {"pwritev", ON_FILE, 0, nullptr},
    {"guarded_write_np", ON_FILE, 0, host_guarded_write_np},
    {"guarded_pwrite_np", ON_FILE, 0, host_guarded_pwrite_np},
    {"guarded_writev_np", ON_FILE, 0, host_guarded_writev_np},
    {"lseek", ON_FILE, 0, nullptr},
    {"ftruncate", ON_FILE, 0, nullptr},
    {"truncate", ON_PATH, 0, nullptr},
    {"fsync", ON_FILE, 0, nullptr},
    {"fdatasync", ON_FILE, 0, nullptr},
#ifdef DARWIN_WORKER
    // The library can keep the memory when the program ends.
    {"mmap", ON_HOST_FILE, 4, nullptr},
#else
    {"mmap", ON_FILE, 4, nullptr},
    {"munmap", ALWAYS, 0, nullptr},
    {"msync", ALWAYS, 0, nullptr},
#endif
    {"sendfile", ON_HOST_FILE, 0, nullptr},
    {"fileport_makeport", ON_HOST_FILE, 0, nullptr},
    {"stat", ON_PATH, 0, nullptr},
    {"lstat", ON_PATH, 0, nullptr},
    {"fstat", ON_FILE, 0, nullptr},
    {"fstatat", ON_PATH_AT, 0, nullptr},
    {"__stat64_extended", ON_PATH, 0, host_stat_extended},
    {"__lstat64_extended", ON_PATH, 0, host_lstat_extended},
    {"__fstat64_extended", ON_FILE, 0, host_fstat_extended},
    {"statfs", ON_PATH, 0, host_statfs},
    {"fstatfs", ON_FILE, 0, host_fstatfs},
    {"statfs_ext", ON_PATH, 0, host_statfs_ext},
    {"fstatfs_ext", ON_FILE, 0, host_fstatfs_ext},
    {"getfsstat", ALWAYS, 0, host_getfsstat},
    {"pathconf", ON_PATH, 0, nullptr},
    {"fpathconf", ON_FILE, 0, nullptr},
    {"getattrlist", ON_PATH, 0, host_getattrlist},
    {"getattrlistat", ON_PATH_AT, 0, host_getattrlistat},
    {"fgetattrlist", ON_FILE, 0, host_fgetattrlist},
    {"getattrlistbulk", ON_FILE, 0, nullptr},
    {"setattrlist", ON_PATH, 0, nullptr},
    {"setattrlistat", ON_PATH_AT, 0, nullptr},
    {"fsetattrlist", ON_FILE, 0, nullptr},
    {"fsgetpath", ALWAYS, 0, host_fsgetpath},
    {"access", ON_PATH, 0, nullptr},
    {"faccessat", ON_PATH_AT, 0, nullptr},
    {"accessx_np", ALWAYS, 0, host_accessx_np},
    {"__access_extended", ALWAYS, 0, host_accessx_np},
    {"chmod", ON_PATH, 0, nullptr},
    {"fchmod", ON_FILE, 0, nullptr},
    {"fchmodat", ON_PATH_AT, 0, nullptr},
    {"__chmod_extended", ON_PATH, 0, host_chmod_extended},
    {"__fchmod_extended", ON_FILE, 0, host_fchmod_extended},
    {"chown", ON_PATH, 0, nullptr},
    {"lchown", ON_PATH, 0, nullptr},
    {"fchown", ON_FILE, 0, nullptr},
    {"fchownat", ON_PATH_AT, 0, nullptr},
    {"chflags", ON_PATH, 0, nullptr},
    {"fchflags", ON_FILE, 0, nullptr},
    {"fchflagsat", ON_PATH_AT, 0, nullptr},
    {"utimes", ON_PATH, 0, nullptr},
    {"futimes", ON_FILE, 0, nullptr},
    {"futimens", ON_FILE, 0, nullptr},
    {"utimensat", ON_PATH_AT, 0, nullptr},
    {"getxattr", ON_PATH, 0, nullptr},
    {"fgetxattr", ON_FILE, 0, nullptr},
    {"setxattr", ON_PATH, 0, nullptr},
    {"fsetxattr", ON_FILE, 0, nullptr},
    {"listxattr", ON_PATH, 0, nullptr},
    {"flistxattr", ON_FILE, 0, nullptr},
    {"removexattr", ON_PATH, 0, nullptr},
    {"fremovexattr", ON_FILE, 0, nullptr},
    {"fsctl", ON_PATH, 0, nullptr},
    {"ffsctl", ON_FILE, 0, nullptr},
    {"mkdir", ON_PATH, 0, nullptr},
    {"mkdirat", ON_PATH_AT, 0, nullptr},
    {"__mkdir_extended", ON_PATH, 0, host_mkdir_extended},
    {"mkfifo", ON_PATH, 0, nullptr},
    {"mkfifoat", ON_PATH_AT, 0, nullptr},
    {"mknod", ON_PATH, 0, nullptr},
    {"mknodat", ON_PATH_AT, 0, nullptr},
    {"symlink", ON_PATH, 1, nullptr},
    {"symlinkat", ON_PATH_AT, 1, nullptr},
    {"readlink", ON_PATH, 0, nullptr},
    {"readlinkat", ON_PATH_AT, 0, nullptr},
    {"freadlink", ON_FILE, 0, nullptr},
    {"unlink", ON_PATH, 0, nullptr},
    {"unlinkat", ON_PATH_AT, 0, nullptr},
    {"rmdir", ON_PATH, 0, nullptr},
    {"rename", ON_PATHS, 0, host_rename},
    {"renamex_np", ON_PATHS, 0, host_renamex_np},
    {"renameat", ON_PATHS_AT, 0, host_renameat},
    {"renameatx_np", ON_PATHS_AT, 0, host_renameatx_np},
    {"link", ON_PATHS, 0, host_link},
    {"linkat", ON_PATHS_AT, 0, host_linkat},
    {"clonefile", ON_PATHS, 0, host_clonefile},
    {"clonefileat", ON_PATHS_AT, 0, host_clonefileat},
    {"fclonefileat", ALWAYS, 0, host_fclonefileat},
    {"chdir", ON_PATH, 0, nullptr},
    {"fchdir", ON_FILE, 0, nullptr},
    {"__pthread_chdir", ON_PATH, 0, nullptr},
    {"__pthread_fchdir", ON_FILE, 0, nullptr},
    {"__getdirentries64", ON_FILE, 0, nullptr},
    {"sandbox_extension_issue_file", ALWAYS, 0, host_sandbox_extension_issue_file},
    {"sandbox_extension_issue_file_to_process", ALWAYS, 0, host_sandbox_extension_issue_file_to_process},
    {"sandbox_extension_issue_file_to_process_by_pid", ALWAYS, 0, host_sandbox_extension_issue_file_to_process_by_pid},
};

enum : size_t { CALL_COUNT = sizeof(calls) / sizeof(*calls) };

// libsystem_kernel has several functions for some calls. A program does not see the difference.
static const char *const variants[] = {"%s", "%s$NOCANCEL", "__%s", "__%s_nocancel", "%s$INODE64", "%s64"};

enum : size_t { VARIANT_COUNT = sizeof(variants) / sizeof(*variants) };

static_assert(CALL_COUNT * VARIANT_COUNT <= DARWIN_HOST_CALLS);

static uintptr_t originals[CALL_COUNT][VARIANT_COUNT];
static uintptr_t replacements[CALL_COUNT];
extern const uint32_t darwin_host_call_stubs[DARWIN_HOST_CALLS][2];

static bool concerns(const host_call *call, const uint64_t *arguments) {
    const uint64_t *argument = &arguments[call->argument];
    switch (call->kind) {
    case ON_FILE:
        return darwin_vfd_is_virtual((int)argument[0]);
    case ON_FILES:
        return darwin_vfd_is_virtual((int)argument[0]) || darwin_vfd_is_virtual((int)argument[1]);
    case ON_HOST_FILE:
        return false;
    case ON_PATH:
        return is_ours_at(AT_FDCWD, (const char *)argument[0]);
    case ON_PATH_AT:
        return is_ours_at((int)argument[0], (const char *)argument[1]);
    case ON_PATHS:
        return is_ours_at(AT_FDCWD, (const char *)argument[0]) || is_ours_at(AT_FDCWD, (const char *)argument[1]);
    case ON_PATHS_AT:
        return is_ours_at((int)argument[0], (const char *)argument[1]) ||
               is_ours_at((int)argument[2], (const char *)argument[3]);
    case ALWAYS:
        return true;
    }
}

uintptr_t darwin_host_call_target(uint32_t index, uintptr_t caller, uint64_t *arguments);

uintptr_t darwin_host_call_target(uint32_t index, uintptr_t caller, uint64_t *arguments) {
    (void)caller;
    const host_call *call = &calls[index / VARIANT_COUNT];
    int saved = errno;
    bool concerned = concerns(call, arguments);
    if (concerned && call->kind == ON_PATH) {
        uint64_t *path = &arguments[call->argument];
        *path = (uint64_t)path_in_container((const char *)*path);
    } else if (concerned && call->kind == ON_PATH_AT) {
        uint64_t *path = &arguments[call->argument + 1];
        *path = (uint64_t)path_in_container((const char *)*path);
    } else if (call->kind == ON_HOST_FILE) {
        darwin_vfd_use_host((int)arguments[call->argument]);
    }
    errno = saved;
    return concerned ? replacements[index / VARIANT_COUNT] : originals[index / VARIANT_COUNT][index % VARIANT_COUNT];
}

static void install(void) {
    void *kernel = dlopen("/usr/lib/libSystem.B.dylib", RTLD_LAZY);
    darwin_slot_change *changes = malloc(DARWIN_HOST_CALLS * sizeof(*changes));
    size_t count = 0;
    for (size_t i = 0; i < CALL_COUNT; ++i) {
        replacements[i] = (uintptr_t)calls[i].function;
        if (replacements[i] == 0 && !darwin_shim_lookup(calls[i].name, &replacements[i])) {
            continue;
        }
        for (size_t j = 0; j < VARIANT_COUNT; ++j) {
            char name[64];
            snprintf(name, sizeof(name), variants[j], calls[i].name);
            originals[i][j] = (uintptr_t)dlsym(kernel, name);
            size_t known = 0;
            while (known < count && changes[known].function != originals[i][j]) {
                ++known;
            }
            if (originals[i][j] != 0 && known == count) {
                changes[count++] = (darwin_slot_change){
                    .function = originals[i][j],
                    .replacement = (uintptr_t)darwin_host_call_stubs[i * VARIANT_COUNT + j],
                };
            }
        }
    }
    darwin_slots_change(changes, count);
    free(changes);
    dlclose(kernel);
}

void darwin_host_calls_install(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    darwin_once(&once, install);
}
