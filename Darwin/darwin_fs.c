#include "darwin_internal.h"
#include "darwin_libc.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <paths.h>
#include <util.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <copyfile.h>
#include <db.h>
#include <removefile.h>
#include <glob.h>
#include <sys/acl.h>
#include <sys/clonefile.h>
#include <sys/xattr.h>
#include <utime.h>
#include <sys/attr.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <termios.h>
#include <unistd.h>

enum : int {
    MAX_SYMLINKS = 32,
    // Private in <sys/fcntl.h>; rm(1) removes directories with it.
    AT_REMOVEDIR_DATALESS = 0x0100,
};

// MARK: - Descriptors

static darwin_file *fd_borrow(int fd) {
    return darwin_fd_borrow(darwin_process_current(), fd);
}

// Runs `expression` with `host` bound to the host descriptor of guest descriptor `guest_fd`.
#define HOST_CALL(type, guest_fd, expression)                                                                          \
    ({                                                                                                                 \
        type result_ = (type)-1;                                                                                       \
        darwin_file *file_ = fd_borrow(guest_fd);                                                                      \
        if (file_ != nullptr) {                                                                                        \
            int host = file_->fd;                                                                                      \
            if (host < 0) {                                                                                            \
                errno = ENOTSUP;                                                                                       \
            } else {                                                                                                   \
                result_ = (expression);                                                                                \
            }                                                                                                          \
            darwin_file_put(file_);                                                                                      \
        }                                                                                                              \
        result_;                                                                                                       \
    })

// MARK: - Paths

static bool resolve(int dirfd, const char *path, bool follow, darwin_node *node) {
    return darwin_node_resolve_at(darwin_process_current(), dirfd, path, follow, node);
}

static const char *guest_display(const char *guest) {
    return guest[0] == '\0' ? "/" : guest;
}

// MARK: - Open and close

static bool resolved_beneath(darwin_process *process, int dirfd, const char *path, const darwin_node *node) {
    darwin_node base;
    if (path[0] == '/' || !darwin_node_resolve_at(process, dirfd, ".", true, &base)) {
        return false;
    }
    size_t length = strlen(base.guest);
    return strncmp(node->guest, base.guest, length) == 0 && (node->guest[length] == '/' || node->guest[length] == '\0');
}

static int open_in(darwin_process *process, int dirfd, const char *path, int flags, mode_t mode) {
    darwin_node node;
    bool follow = (flags & (O_NOFOLLOW | O_SYMLINK)) == 0 && (flags & (O_CREAT | O_EXCL)) != (O_CREAT | O_EXCL);
    if (!darwin_node_resolve_at(process, dirfd, path, follow, &node)) {
        return -1;
    }
    if ((flags & O_RESOLVE_BENEATH) != 0 && !resolved_beneath(process, dirfd, path, &node)) {
        errno = ENOTCAPABLE;
        return -1;
    }
    darwin_file *file = darwin_node_open(process, &node, flags, mode);
    if (file == nullptr) {
        return -1;
    }
    return darwin_fd_install(process, file, 0, (flags & O_CLOEXEC) != 0);
}

int darwin_fs_open_into(darwin_process *process, int fd, const char *path, int flags, mode_t mode) {
    int opened = open_in(process, AT_FDCWD, path, flags, mode);
    if (opened < 0) {
        return errno;
    }
    if (opened != fd) {
        darwin_fd_dup2_in(process, opened, fd);
        darwin_fd_close_in(process, opened);
    }
    return 0;
}

int shim_openat(int dirfd, const char *path, int flags, ...) {
    mode_t mode = 0;
    if ((flags & O_CREAT) != 0) {
        va_list arguments;
        va_start(arguments, flags);
        mode = (mode_t)va_arg(arguments, int);
        va_end(arguments);
    }
    return open_in(darwin_process_current(), dirfd, path, flags, mode);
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
    return open_in(darwin_process_current(), AT_FDCWD, path, flags, mode);
}
DARWIN_SHIM(open)

int shim_creat(const char *path, mode_t mode) {
    return open_in(darwin_process_current(), AT_FDCWD, path, O_WRONLY | O_CREAT | O_TRUNC, mode);
}
DARWIN_SHIM(creat)

int shim_opendev(char *path, int flags, int device_flags, char **real_path) {
    darwin_process *process = darwin_process_current();
    darwin_libc *libc = darwin_libc_current();
    if (real_path != nullptr) {
        *real_path = path;
    }
    if (libc->opendev_path == nullptr && (libc->opendev_path = darwin_malloc(PATH_MAX)) == nullptr) {
        return -1;
    }
    if (strchr(path, '/') != nullptr) {
        return open_in(process, AT_FDCWD, path, flags, 0);
    }
    const char *prefix = (device_flags & OPENDEV_BLCK) != 0 ? "" : "r";
    int fd = -1;
    errno = ENOENT;
    if ((device_flags & OPENDEV_PART) != 0) {
        if (snprintf(libc->opendev_path, PATH_MAX, "%s%s%s", _PATH_DEV, prefix, path) >= PATH_MAX) {
            errno = ENAMETOOLONG;
        } else {
            char *slice;
            while ((slice = strrchr(libc->opendev_path, 's')) != nullptr && slice > libc->opendev_path &&
                   isdigit((unsigned char)slice[-1])) {
                *slice = '\0';
            }
            fd = open_in(process, AT_FDCWD, libc->opendev_path, flags, 0);
            if (real_path != nullptr) {
                *real_path = libc->opendev_path;
            }
        }
    }
    if (fd == -1 && errno == ENOENT) {
        if (snprintf(libc->opendev_path, PATH_MAX, "%s%s%s", _PATH_DEV, prefix, path) >= PATH_MAX) {
            errno = ENAMETOOLONG;
        } else {
            fd = open_in(process, AT_FDCWD, libc->opendev_path, flags, 0);
            if (real_path != nullptr) {
                *real_path = libc->opendev_path;
            }
        }
    }
    return fd;
}
DARWIN_SHIM(opendev)

int shim_close(int fd) {
    return darwin_fd_close(fd);
}
DARWIN_SHIM(close)

int shim_dup(int fd) {
    darwin_file *file = darwin_fd_get(darwin_process_current(), fd);
    if (file == nullptr) {
        return -1;
    }
    return darwin_fd_install(darwin_process_current(), file, 0, false);
}
DARWIN_SHIM(dup)

int shim_dup2(int fd, int other) {
    int error = darwin_fd_dup2_in(darwin_process_current(), fd, other);
    if (error != 0) {
        errno = error;
        return -1;
    }
    return other;
}
DARWIN_SHIM(dup2)

int shim_dup3(int fd, int other, int flags) {
    if (fd == other || (flags & ~O_CLOEXEC) != 0) {
        errno = EINVAL;
        return -1;
    }
    darwin_process *process = darwin_process_current();
    int error = darwin_fd_dup2_in(process, fd, other);
    if (error != 0) {
        errno = error;
        return -1;
    }
    process->fd_flags[other] = (flags & O_CLOEXEC) != 0 ? FD_CLOEXEC : 0;
    return other;
}
DARWIN_SHIM(dup3)

int shim_pipe2(int fds[2], int flags) {
    int host[2];
    if (pipe(host) != 0) {
        return -1;
    }
    for (int index = 0; index < 2; ++index) {
        fcntl(host[index], F_SETFD, FD_CLOEXEC);
        fcntl(host[index], F_SETFL, O_NONBLOCK);
    }
    darwin_process *process = darwin_process_current();
    int guest_flags = flags & O_NONBLOCK;
    darwin_file *reader = darwin_file_create(host[0], O_RDONLY | guest_flags, nullptr);
    darwin_file *writer = darwin_file_create(host[1], O_WRONLY | guest_flags, nullptr);
    fds[0] = darwin_fd_install(process, reader, 0, (flags & O_CLOEXEC) != 0);
    if (fds[0] < 0) {
        darwin_file_release(writer);
        return -1;
    }
    fds[1] = darwin_fd_install(process, writer, 0, (flags & O_CLOEXEC) != 0);
    if (fds[1] < 0) {
        darwin_fd_close_in(process, fds[0]);
        return -1;
    }
    return 0;
}
DARWIN_SHIM(pipe2)

int shim_pipe(int fds[2]) {
    return shim_pipe2(fds, 0);
}
DARWIN_SHIM(pipe)

int shim_getdtablesize(void) {
    return DARWIN_MAX_FDS;
}
DARWIN_SHIM(getdtablesize)

// MARK: - Reads and writes

ssize_t shim_read(int fd, void *buffer, size_t size) {
    return darwin_fd_read(fd, buffer, size);
}
DARWIN_SHIM(read)

ssize_t shim_write(int fd, const void *buffer, size_t size) {
    return darwin_fd_write(fd, buffer, size);
}
DARWIN_SHIM(write)

static ssize_t file_vector_io(darwin_file *file, const struct iovec *vectors, int count, bool writing) {
    ssize_t total = 0;
    for (int index = 0; index < count; ++index) {
        ssize_t result = writing ? darwin_file_write(file, vectors[index].iov_base, vectors[index].iov_len)
                                 : darwin_file_read(file, vectors[index].iov_base, vectors[index].iov_len);
        if (result < 0) {
            total = total > 0 ? total : -1;
            break;
        }
        total += result;
        if ((size_t)result < vectors[index].iov_len) {
            break;
        }
    }
    return total;
}

static ssize_t vector_io(int fd, const struct iovec *vectors, int count, bool writing) {
    ssize_t total;
    do {
        darwin_file *file = fd_borrow(fd);
        if (file == nullptr) {
            return -1;
        }
        total = file_vector_io(file, vectors, count, writing);
        darwin_file_put(file);
    } while (darwin_call_restarts(total < 0 ? errno : 0));
    return total;
}

ssize_t shim_readv(int fd, const struct iovec *vectors, int count) {
    return vector_io(fd, vectors, count, false);
}
DARWIN_SHIM(readv)

ssize_t shim_writev(int fd, const struct iovec *vectors, int count) {
    return vector_io(fd, vectors, count, true);
}
DARWIN_SHIM(writev)

static ssize_t file_positioned_read(darwin_file *file, const struct iovec *vectors, int count, off_t offset) {
    ssize_t total = 0;
    for (int index = 0; index < count; ++index) {
        ssize_t result = file->ops->pread(file, vectors[index].iov_base, vectors[index].iov_len, offset + total);
        if (result < 0) {
            total = total > 0 ? total : -1;
            break;
        }
        total += result;
        if ((size_t)result < vectors[index].iov_len) {
            break;
        }
    }
    return total;
}

static ssize_t positioned_io(int fd, const struct iovec *vectors, int count, off_t offset, bool writing) {
    ssize_t result;
    do {
        darwin_file *file = fd_borrow(fd);
        if (file == nullptr) {
            return -1;
        }
        if (file->fd >= 0) {
            result = writing ? pwritev(file->fd, vectors, count, offset) : preadv(file->fd, vectors, count, offset);
        } else if (file->stream) {
            errno = ESPIPE;
            result = -1;
        } else if (!writing && file->ops->pread != nullptr) {
            result = file_positioned_read(file, vectors, count, offset);
        } else {
            result = file_vector_io(file, vectors, count, writing);
        }
        darwin_file_put(file);
    } while (darwin_call_restarts(result < 0 ? errno : 0));
    return result;
}

ssize_t shim_pread(int fd, void *buffer, size_t size, off_t offset) {
    struct iovec vector = {.iov_base = buffer, .iov_len = size};
    return positioned_io(fd, &vector, 1, offset, false);
}
DARWIN_SHIM(pread)

ssize_t shim_pwrite(int fd, const void *buffer, size_t size, off_t offset) {
    struct iovec vector = {.iov_base = (void *)buffer, .iov_len = size};
    return positioned_io(fd, &vector, 1, offset, true);
}
DARWIN_SHIM(pwrite)

ssize_t shim_preadv(int fd, const struct iovec *vectors, int count, off_t offset) {
    return positioned_io(fd, vectors, count, offset, false);
}
DARWIN_SHIM(preadv)

ssize_t shim_pwritev(int fd, const struct iovec *vectors, int count, off_t offset) {
    return positioned_io(fd, vectors, count, offset, true);
}
DARWIN_SHIM(pwritev)

off_t shim_lseek(int fd, off_t offset, int whence) {
    darwin_file *file = fd_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    off_t result;
    if (file->fd >= 0) {
        result = file->fifo ? (errno = ESPIPE, -1) : lseek(file->fd, offset, whence);
    } else if (file->stream) {
        errno = ESPIPE;
        result = -1;
    } else {
        result = file->ops->seek != nullptr ? file->ops->seek(file, offset, whence) : 0;
    }
    darwin_file_put(file);
    return result;
}
DARWIN_SHIM(lseek)

int shim_poll(struct pollfd *descriptors, nfds_t count, int timeout) {
    darwin_process *process = darwin_process_current();
    darwin_poll_entry *entries = darwin_call_alloc((count == 0 ? 1 : count) * sizeof(*entries));
    int invalid = 0;
    for (nfds_t index = 0; index < count; ++index) {
        descriptors[index].revents = 0;
        if (descriptors[index].fd < 0) {
            continue;
        }
        entries[index].file = darwin_fd_borrow(process, descriptors[index].fd);
        entries[index].events = descriptors[index].events;
        if (entries[index].file == nullptr) {
            invalid++;
        }
    }
    int ready = darwin_files_poll(entries, count, invalid > 0 ? 0 : timeout);
    for (nfds_t index = 0; index < count; ++index) {
        if (descriptors[index].fd >= 0 && entries[index].file == nullptr) {
            descriptors[index].revents = POLLNVAL;
        } else {
            descriptors[index].revents = entries[index].revents;
        }
        if (entries[index].file != nullptr) {
            darwin_file_put(entries[index].file);
        }
    }
    darwin_call_free(entries);
    if (ready < 0) {
        darwin_signals_deliver();
        errno = EINTR;
        return -1;
    }
    return ready + invalid;
}
DARWIN_SHIM(poll)

// MARK: - Descriptor control

static int file_fcntl(darwin_process *process, int fd, darwin_file *file, int command, intptr_t argument) {
    switch (command) {
    case F_DUPFD:
    case F_DUPFD_CLOEXEC:
        return darwin_fd_install(process, darwin_file_retain(file), (int)argument, command == F_DUPFD_CLOEXEC);
    case F_GETFD:
        return process->fd_flags[fd];
    case F_SETFD:
        process->fd_flags[fd] = (uint8_t)((int)argument & FD_CLOEXEC);
        return 0;
    case F_GETFL:
        return file->flags;
    case F_SETFL: {
        int requested = (int)argument;
        if (file->fd >= 0) {
            int host_flags = fcntl(file->fd, F_GETFL);
            host_flags = (host_flags & ~O_APPEND) | (requested & O_APPEND);
            if (fcntl(file->fd, F_SETFL, host_flags) != 0) {
                return -1;
            }
        }
        file->flags = (file->flags & ~(O_NONBLOCK | O_APPEND)) | (requested & (O_NONBLOCK | O_APPEND));
        return 0;
    }
    case F_GETPATH:
        if (file->path == nullptr) {
            errno = EBADF;
            return -1;
        }
        strlcpy((char *)argument, file->path, MAXPATHLEN);
        return 0;
    case F_GETNOSIGPIPE:
        return file->nosigpipe ? 1 : 0;
    case F_SETNOSIGPIPE:
        file->nosigpipe = argument != 0;
        return 0;
    case F_GETLK:
    case F_SETLK:
    case F_SETLKW:
    case F_SETLKWTIMEOUT:
    case F_OFD_GETLK:
    case F_OFD_SETLK:
    case F_OFD_SETLKW:
    case F_OFD_SETLKWTIMEOUT:
        return darwin_lock_fcntl(process, file, command, (void *)argument);
    default:
        if (file->fd < 0) {
            errno = EINVAL;
            return -1;
        }
        return fcntl(file->fd, command, argument);
    }
}

int shim_fcntl(int fd, int command, ...) {
    va_list arguments;
    va_start(arguments, command);
    intptr_t argument = va_arg(arguments, intptr_t);
    va_end(arguments);
    int result;
    do {
        darwin_file *file = fd_borrow(fd);
        if (file == nullptr) {
            return -1;
        }
        result = file_fcntl(darwin_process_current(), fd, file, command, argument);
        darwin_file_put(file);
    } while (darwin_call_restarts(result < 0 ? errno : 0));
    return result;
}
DARWIN_SHIM(fcntl)

enum : int {
    D_TTY = 3,
};

static int file_ioctl(darwin_process *process, int fd, darwin_file *file, unsigned long request, void *argument) {
    switch (request) {
    case FIOCLEX:
        process->fd_flags[fd] |= FD_CLOEXEC;
        return 0;
    case FIONCLEX:
        process->fd_flags[fd] &= ~FD_CLOEXEC;
        return 0;
    case FIONBIO:
        file->flags = *(int *)argument != 0 ? file->flags | O_NONBLOCK : file->flags & ~O_NONBLOCK;
        return 0;
    case FIODTYPE: {
        if (file->fd >= 0) {
            return ioctl(file->fd, request, argument);
        }
        struct termios attributes;
        *(int *)argument = file->ops->ioctl != nullptr && file->ops->ioctl(file, TIOCGETA, &attributes) == 0 ? D_TTY : 0;
        return 0;
    }
    default:
        if (file->ops->ioctl != nullptr) {
            return file->ops->ioctl(file, request, argument);
        }
        if (file->fd < 0) {
            errno = ENOTTY;
            return -1;
        }
        return ioctl(file->fd, request, argument);
    }
}

int shim_ioctl(int fd, unsigned long request, ...) {
    va_list arguments;
    va_start(arguments, request);
    void *argument = va_arg(arguments, void *);
    va_end(arguments);
    int result;
    do {
        darwin_file *file = fd_borrow(fd);
        if (file == nullptr) {
            return -1;
        }
        result = file_ioctl(darwin_process_current(), fd, file, request, argument);
        darwin_file_put(file);
    } while (darwin_call_restarts(result < 0 ? errno : 0));
    return result;
}
DARWIN_SHIM(ioctl)

int shim_fsync(int fd) {
    return HOST_CALL(int, fd, fsync(host));
}
DARWIN_SHIM(fsync)

int shim_fdatasync(int fd) {
    return HOST_CALL(int, fd, fsync(host));
}
DARWIN_SHIM(fdatasync)

long shim_fpathconf(int fd, int name) {
    return HOST_CALL(long, fd, fpathconf(host, name));
}
DARWIN_SHIM(fpathconf)

// ATTR_CMN_FULLPATH reports the guest path, and only as the sole attribute requested.
static int fullpath_attributes(const struct attrlist *request, const char *guest, void *buffer, size_t size) {
    if ((request->commonattr & ATTR_CMN_FULLPATH) == 0) {
        return 0;
    }
    if (request->commonattr != ATTR_CMN_FULLPATH || request->volattr != 0 || request->dirattr != 0 ||
        request->fileattr != 0 || request->forkattr != 0) {
        errno = ENOTSUP;
        return -1;
    }
    if (guest == nullptr) {
        errno = EBADF;
        return -1;
    }
    size_t length = strlen(guest) + 1;
    struct {
        uint32_t length;
        attrreference_t path;
    } header = {
        .length = (uint32_t)(sizeof(header) + length),
        .path = {.attr_dataoffset = sizeof(attrreference_t), .attr_length = (uint32_t)length},
    };
    char *out = buffer;
    memcpy(out, &header, size < sizeof(header) ? size : sizeof(header));
    if (size > sizeof(header)) {
        strlcpy(out + sizeof(header), guest, size - sizeof(header));
    }
    return 0;
}

int shim_fgetattrlist(int fd, void *list, void *buffer, size_t size, unsigned int options) {
    darwin_file *file = fd_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    int result = -1;
    if (file->fd < 0) {
        errno = ENOTSUP;
    } else if (fgetattrlist(file->fd, list, buffer, size, options) == 0) {
        result = fullpath_attributes(list, file->path, buffer, size);
    }
    darwin_file_put(file);
    return result;
}
DARWIN_SHIM(fgetattrlist)

int shim_ftruncate(int fd, off_t length) {
    return HOST_CALL(int, fd, ftruncate(host, length));
}
DARWIN_SHIM(ftruncate)

int shim_fstat(int fd, struct stat *info) {
    darwin_file *file = fd_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    int result = darwin_file_stat(file, info);
    darwin_file_put(file);
    return result;
}
DARWIN_SHIM(fstat)

int shim_fstatfs(int fd, struct statfs *info) {
    darwin_process *process = darwin_process_current();
    darwin_file *file = darwin_fd_borrow(process, fd);
    if (file == nullptr) {
        return -1;
    }
    int result = darwin_file_statfs(process->container, file, info);
    darwin_file_put(file);
    return result;
}
DARWIN_SHIM(fstatfs)

// Runs `expression` with `host` bound to the host descriptor of `guest_fd`, failing with EROFS for files of
// read-only mounts.
#define HOST_CHANGE(guest_fd, expression)                                                                              \
    ({                                                                                                                 \
        int result_ = -1;                                                                                              \
        darwin_file *file_ = fd_borrow(guest_fd);                                                                      \
        if (file_ != nullptr) {                                                                                        \
            int host = file_->fd;                                                                                      \
            if (file_->mount != nullptr && (file_->mount->options.flags & MNT_RDONLY) != 0) {                          \
                errno = EROFS;                                                                                         \
            } else if (host < 0) {                                                                                     \
                errno = ENOTSUP;                                                                                       \
            } else {                                                                                                   \
                result_ = (expression);                                                                                \
            }                                                                                                          \
            darwin_file_put(file_);                                                                                    \
        }                                                                                                              \
        result_;                                                                                                       \
    })

// MARK: - Attributes

static const uid_t keep_id = (uid_t)-1;

// Applies chmod(2) (`set_mode`) or chown(2) to the host file of `mount` open as `fd` or at `rel`, whose host lstat is
// `info`.
static int attr_change(const darwin_mount *mount, int fd, const char *rel, const struct stat *info, bool set_mode,
                       mode_t mode, uid_t uid, gid_t gid) {
    if ((mount->options.flags & MNT_RDONLY) != 0) {
        errno = EROFS;
        return -1;
    }
    const darwin_cred *cred = darwin_cred_current();
    bool root = cred->uid == 0;
    darwin_attr attr;
    darwin_meta_get(mount, fd, rel, info, &attr);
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
    return darwin_meta_set(mount, fd, rel, info, &attr);
}

// Whether the current process may set the times of a file with `attr` on `mount`: its owner may set any times, and a
// writer may set them to now. Fails with errno set.
static bool times_permitted(const darwin_mount *mount, const darwin_attr *attr, const struct timespec times[2]) {
    if ((mount->options.flags & MNT_RDONLY) != 0) {
        errno = EROFS;
        return false;
    }
    const darwin_cred *cred = darwin_cred_current();
    if (cred->uid == 0 || cred->uid == attr->uid) {
        return true;
    }
    bool now = times == nullptr || (times[0].tv_nsec == UTIME_NOW && times[1].tv_nsec == UTIME_NOW);
    if (now && darwin_cred_permits(cred, attr, W_OK, true)) {
        return true;
    }
    errno = now ? EACCES : EPERM;
    return false;
}

// Gives a file that a copy or clone just wrote the owner that the copy would get on macOS: the source's for root,
// which `source` (nullable) holds, and otherwise the current process, which does not take over set-ID bits.
static void copy_claim(const darwin_mount *mount, int fd, const char *rel, const darwin_attr *source) {
    const darwin_cred *cred = darwin_cred_current();
    struct stat info;
    if ((fd >= 0 ? fstat(fd, &info) : fstatat(mount->fd, rel, &info, AT_SYMLINK_NOFOLLOW)) != 0) {
        return;
    }
    darwin_attr attr;
    darwin_meta_get(mount, fd, rel, &info, &attr);
    if (cred->uid == 0) {
        if (source == nullptr) {
            return;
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
    darwin_meta_set(mount, fd, rel, &info, &attr);
}

// Runs a change of the attributes of the open file `fd` with its host lstat.
static int file_attr_change(int fd, bool set_mode, mode_t mode, uid_t uid, gid_t gid) {
    darwin_file *file = fd_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    int result = 0;
    struct stat info;
    if (file->fd < 0) {
        errno = EINVAL;
        result = -1;
    } else if (!darwin_sandbox_permits_file(darwin_process_current(), set_mode ? "file-write-mode" : "file-write-owner",
                                            file)) {
        result = -1;
    } else if (file->mount == nullptr) {
        result = set_mode ? fchmod(file->fd, mode & ACCESSPERMS) : 0;
    } else if ((result = fstat(file->fd, &info)) == 0) {
        result = attr_change(file->mount, file->fd, nullptr, &info, set_mode, mode, uid, gid);
    }
    darwin_file_put(file);
    return result;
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
    darwin_file *file = fd_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    if (!darwin_sandbox_permits_file(darwin_process_current(), "file-write-times", file)) {
        darwin_file_put(file);
        return -1;
    }
    int result = -1;
    struct stat info;
    if (file->fd < 0) {
        errno = EINVAL;
    } else if (file->mount == nullptr) {
        result = futimens(file->fd, times);
    } else if (fstat(file->fd, &info) == 0) {
        darwin_attr attr;
        darwin_meta_get(file->mount, file->fd, nullptr, &info, &attr);
        result = times_permitted(file->mount, &attr, times) ? futimens(file->fd, times) : -1;
    }
    darwin_file_put(file);
    return result;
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
    darwin_file *file = fd_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    if (!darwin_sandbox_permits_file(darwin_process_current(), "file-write-flags", file)) {
        darwin_file_put(file);
        return -1;
    }
    int result = -1;
    struct stat info;
    darwin_attr attr;
    if (file->fd < 0 || file->mount == nullptr) {
        errno = file->fd < 0 ? EINVAL : ENOTSUP;
    } else if ((file->mount->options.flags & MNT_RDONLY) != 0) {
        errno = EROFS;
    } else if (fstat(file->fd, &info) == 0) {
        darwin_meta_get(file->mount, file->fd, nullptr, &info, &attr);
        const darwin_cred *cred = darwin_cred_current();
        if (cred->uid != 0 && cred->uid != attr.uid) {
            errno = EPERM;
        } else {
            uint32_t hidden = darwin_meta_hidden_flags();
            result = fchflags(file->fd, (flags & ~hidden) | (info.st_flags & hidden));
        }
    }
    darwin_file_put(file);
    return result;
}
DARWIN_SHIM(fchflags)

int shim_fsetattrlist(int fd, void *list, void *buffer, size_t size, unsigned int options) {
    return HOST_CHANGE(fd, fsetattrlist(host, list, buffer, size, options));
}
DARWIN_SHIM(fsetattrlist)

int shim_getattrlistbulk(int dirfd, void *list, void *buffer, size_t size, uint64_t options) {
    return HOST_CALL(int, dirfd, getattrlistbulk(host, list, buffer, size, options));
}
DARWIN_SHIM(getattrlistbulk)

acl_t shim_acl_get_fd_np(int fd, acl_type_t type) {
    darwin_file *file = fd_borrow(fd);
    if (file == nullptr) {
        return nullptr;
    }
    acl_t result = file->fd < 0 ? nullptr : acl_get_fd_np(file->fd, type);
    darwin_file_put(file);
    return result;
}
DARWIN_SHIM(acl_get_fd_np)

// MARK: - Path operations

// Resolves `path` and checks that the current process may perform `access` on the node, giving where host *at() calls
// find it.
static bool node_at(int dirfd, const char *path, bool follow, darwin_access access, darwin_node *node, darwin_at *at) {
    darwin_process *process = darwin_process_current();
    return darwin_node_resolve_at(process, dirfd, path, follow, node) && darwin_node_at(process, node, access, at);
}

// node_at, also giving the host path for host calls that take no directory descriptor. Symbolic links before the
// last component are already followed, so those calls must not follow the last one either.
static bool node_host(int dirfd, const char *path, bool follow, darwin_access access, darwin_node *node,
                      char host[PATH_MAX]) {
    darwin_at at;
    return node_at(dirfd, path, follow, access, node, &at) && darwin_node_host_path(node, host) == 0;
}

#define HOST_OR_FAIL(dirfd, path, follow, access)                                                                      \
    darwin_node node;                                                                                                  \
    char host[PATH_MAX];                                                                                               \
    if (!node_host(dirfd, path, follow, access, &node, host)) {                                                        \
        return -1;                                                                                                     \
    }

// Resolves `path` to an existing file of a mount, giving its guest attributes.
static bool node_existing(int dirfd, const char *path, bool follow, darwin_node *node, darwin_attr *attr) {
    if (!resolve(dirfd, path, follow, node)) {
        return false;
    }
    if (node->kind != DARWIN_NODE_HOST || !node->exists) {
        errno = node->kind == DARWIN_NODE_HOST || node->kind == DARWIN_NODE_MISSING ? ENOENT : EPERM;
        return false;
    }
    darwin_node_attr(node, attr);
    return true;
}

// Gives a node that the current process just created its guest owner and permissions.
static void node_created(const darwin_node *node, mode_t mode) {
    darwin_attr attr = {.uid = darwin_cred_current()->uid, .gid = node->parent.gid, .mode = mode};
    struct stat info;
    if (fstatat(node->mount->fd, node->rel, &info, AT_SYMLINK_NOFOLLOW) == 0) {
        darwin_meta_set(node->mount, -1, node->rel, &info, &attr);
    }
}

int shim_fstatat(int dirfd, const char *path, struct stat *info, int flags) {
    darwin_node node;
    if (!resolve(dirfd, path, (flags & AT_SYMLINK_NOFOLLOW) == 0, &node)) {
        return -1;
    }
    return darwin_node_stat(darwin_process_current(), &node, info);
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
    darwin_node node;
    if (!resolve(AT_FDCWD, path, true, &node)) {
        return -1;
    }
    return darwin_node_statfs(darwin_process_current()->container, &node, info);
}
DARWIN_SHIM(statfs)
DARWIN_SHIM_AS(stat64, shim_stat)
DARWIN_SHIM_AS(lstat64, shim_lstat)
DARWIN_SHIM_AS(fstat64, shim_fstat)
DARWIN_SHIM_AS(fstatat64, shim_fstatat)
DARWIN_SHIM_AS(statfs64, shim_statfs)
DARWIN_SHIM_AS(fstatfs64, shim_fstatfs)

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
    return fullpath_attributes(list, guest_display(node.guest), buffer, size);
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
    darwin_node node;
    if (!resolve(dirfd, path, (flags & AT_SYMLINK_NOFOLLOW) == 0, &node)) {
        return -1;
    }
    return darwin_node_access(darwin_process_current(), &node, mode, (flags & AT_EACCESS) != 0);
}
DARWIN_SHIM(faccessat)

int shim_access(const char *path, int mode) {
    return shim_faccessat(AT_FDCWD, path, mode, 0);
}
DARWIN_SHIM(access)

int shim_unlinkat(int dirfd, const char *path, int flags) {
    darwin_node node;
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
    struct stat info;
    if (shim_lstat(path, &info) != 0) {
        return -1;
    }
    return S_ISDIR(info.st_mode) ? shim_rmdir(path) : shim_unlink(path);
}
DARWIN_SHIM(remove)

int shim_mkdirat(int dirfd, const char *path, mode_t mode) {
    darwin_node node;
    darwin_at at;
    if (!node_at(dirfd, path, false, DARWIN_ACCESS_CREATE, &node, &at)) {
        return -1;
    }
    mode_t guest_mode = S_IFDIR | (mode & ~darwin_process_current()->umask & ALLPERMS);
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
    darwin_node node;
    darwin_at at;
    if (!node_at(dirfd, path, false, DARWIN_ACCESS_CREATE, &node, &at)) {
        return -1;
    }
    mode_t guest_mode = S_IFIFO | (mode & ~darwin_process_current()->umask & ALLPERMS);
    mode_t host_mode = darwin_meta_host_mode(guest_mode);
    if (__builtin_available(iOS 16, *)) {
        if (mkfifoat(at.fd, at.name, host_mode) != 0) {
            return -1;
        }
    } else {
        char host[PATH_MAX];
        if (fcntl(at.fd, F_GETPATH, host) != 0) {
            return -1;
        }
        size_t length = strlen(host);
        if ((size_t)snprintf(host + length, sizeof(host) - length, "/%s", at.name) >= sizeof(host) - length) {
            errno = ENAMETOOLONG;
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
    darwin_process *process = darwin_process_current();
    darwin_node source;
    darwin_node target;
    darwin_at source_at;
    darwin_at target_at;
    if (!darwin_node_resolve_at(process, fromfd, from, false, &source) ||
        !darwin_node_resolve_at(process, tofd, to, false, &target)) {
        return -1;
    }
    bool replaces = target.kind == DARWIN_NODE_HOST && target.exists && (flags & RENAME_EXCL) == 0;
    if (!darwin_node_at(process, &source, DARWIN_ACCESS_REMOVE, &source_at) ||
        !darwin_node_at(process, &target, replaces ? DARWIN_ACCESS_REMOVE : DARWIN_ACCESS_CREATE, &target_at)) {
        return -1;
    }
    if (source.mount != target.mount) {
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
    darwin_process *process = darwin_process_current();
    darwin_node source;
    darwin_node target;
    darwin_at source_at;
    darwin_at target_at;
    if (!darwin_node_resolve_at(process, fromfd, from, (flags & AT_SYMLINK_FOLLOW) != 0, &source) ||
        !darwin_node_resolve_at(process, tofd, to, false, &target) ||
        !darwin_node_at(process, &source, DARWIN_ACCESS_READ, &source_at) ||
        !darwin_node_at(process, &target, DARWIN_ACCESS_CREATE, &target_at)) {
        return -1;
    }
    if (source.mount != target.mount) {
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
    darwin_node node;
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
    darwin_node node;
    if (!resolve(dirfd, path, false, &node)) {
        return -1;
    }
    return darwin_node_readlink(&node, buffer, size);
}
DARWIN_SHIM(readlinkat)

ssize_t shim_readlink(const char *path, char *buffer, size_t size) {
    return shim_readlinkat(AT_FDCWD, path, buffer, size);
}
DARWIN_SHIM(readlink)

ssize_t shim_freadlink(int fd, char *buffer, size_t size) {
    darwin_file *file = fd_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    char guest[DARWIN_PATH_MAX];
    darwin_node node;
    bool resolved = darwin_file_guest_path(file, guest) && resolve(AT_FDCWD, guest, false, &node);
    darwin_file_put(file);
    return resolved ? darwin_node_readlink(&node, buffer, size) : -1;
}
DARWIN_SHIM(freadlink)

int shim_fchmodat(int dirfd, const char *path, mode_t mode, int flags) {
    darwin_node node;
    darwin_attr attr;
    if (!node_existing(dirfd, path, (flags & AT_SYMLINK_NOFOLLOW) == 0, &node, &attr) ||
        !darwin_sandbox_permits(darwin_process_current(), "file-write-mode", node.guest)) {
        return -1;
    }
    return attr_change(node.mount, -1, node.rel, &node.host, true, mode, keep_id, (gid_t)keep_id);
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
    darwin_node node;
    if (!resolve(dirfd, path, (flags & AT_SYMLINK_NOFOLLOW) == 0, &node)) {
        return -1;
    }
    if (node.kind == DARWIN_NODE_DEVICE) {
        return darwin_tty_chown(darwin_process_current(), node.guest, owner, group);
    }
    if (node.kind != DARWIN_NODE_HOST || !node.exists) {
        errno = node.kind == DARWIN_NODE_HOST || node.kind == DARWIN_NODE_MISSING ? ENOENT : EPERM;
        return -1;
    }
    if (!darwin_sandbox_permits(darwin_process_current(), "file-write-owner", node.guest)) {
        return -1;
    }
    return attr_change(node.mount, -1, node.rel, &node.host, false, 0, owner, group);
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
    darwin_node node;
    darwin_attr attr;
    if (!node_existing(dirfd, path, (flags & AT_SYMLINK_NOFOLLOW) == 0, &node, &attr) ||
        !times_permitted(node.mount, &attr, times) ||
        !darwin_sandbox_permits(darwin_process_current(), "file-write-times", node.guest)) {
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
    darwin_node node;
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

static int flags_change(const char *path, bool follow, unsigned int flags) {
    darwin_node node;
    char host[PATH_MAX];
    if (!node_host(AT_FDCWD, path, follow, DARWIN_ACCESS_OWNER, &node, host)) {
        return -1;
    }
    uint32_t hidden = darwin_meta_hidden_flags();
    return lchflags(host, (flags & ~hidden) | (node.host.st_flags & hidden));
}

int shim_chflags(const char *path, unsigned int flags) {
    return flags_change(path, true, flags);
}
DARWIN_SHIM(chflags)

int shim_lchflags(const char *path, unsigned int flags) {
    return flags_change(path, false, flags);
}
DARWIN_SHIM(lchflags)

int shim_fchflagsat(int dirfd, const char *path, uint32_t flags, int at_flags) {
    if (dirfd != AT_FDCWD && path[0] != '/') {
        darwin_node node;
        if (!resolve(dirfd, path, (at_flags & AT_SYMLINK_NOFOLLOW) == 0, &node)) {
            return -1;
        }
        return flags_change(guest_display(node.guest), false, flags);
    }
    return flags_change(path, (at_flags & AT_SYMLINK_NOFOLLOW) == 0, flags);
}
DARWIN_SHIM(fchflagsat)

acl_t shim_acl_get_file(const char *path, acl_type_t type) {
    darwin_node node;
    char host[PATH_MAX];
    return node_host(AT_FDCWD, path, true, DARWIN_ACCESS_READ, &node, host) ? acl_get_link_np(host, type) : nullptr;
}
DARWIN_SHIM(acl_get_file)

acl_t shim_acl_get_link_np(const char *path, acl_type_t type) {
    darwin_node node;
    char host[PATH_MAX];
    return node_host(AT_FDCWD, path, false, DARWIN_ACCESS_READ, &node, host) ? acl_get_link_np(host, type) : nullptr;
}
DARWIN_SHIM(acl_get_link_np)

char *shim_realpath(const char *path, char *resolved) {
    darwin_process *process = darwin_process_current();
    darwin_node node;
    struct stat info;
    if (!resolve(AT_FDCWD, path, true, &node) || darwin_node_stat(process, &node, &info) != 0) {
        return nullptr;
    }
    const char *display = guest_display(node.guest);
    if (resolved == nullptr) {
        return darwin_strdup(display);
    }
    strlcpy(resolved, display, PATH_MAX);
    return resolved;
}
DARWIN_SHIM(realpath)

// MARK: - Working directory

// Makes the directory open as `file` the working directory of `process` if its credentials may search it, taking the
// reference.
static int cwd_set(darwin_process *process, darwin_file *file) {
    struct stat info;
    int error = 0;
    if (darwin_file_stat(file, &info) != 0) {
        error = errno;
    } else if (!S_ISDIR(info.st_mode)) {
        error = ENOTDIR;
    } else {
        darwin_attr attr = {.uid = info.st_uid, .gid = info.st_gid, .mode = info.st_mode};
        error = darwin_cred_permits(darwin_process_cred(process), &attr, X_OK, true) ? 0 : EACCES;
    }
    if (error != 0) {
        darwin_file_release(file);
        return error;
    }
    pthread_mutex_lock(&process->fd_lock);
    darwin_file *previous = process->cwd;
    process->cwd = file;
    pthread_mutex_unlock(&process->fd_lock);
    if (previous != nullptr) {
        darwin_file_release(previous);
    }
    return 0;
}

int darwin_fs_chdir_into(darwin_process *process, const char *path) {
    darwin_node node;
    if (!darwin_node_resolve_at(process, AT_FDCWD, path, true, &node)) {
        return errno;
    }
    darwin_file *file = darwin_node_open(process, &node, O_SEARCH, 0);
    return file == nullptr ? errno : cwd_set(process, file);
}

int darwin_fs_fchdir_into(darwin_process *process, darwin_file *file) {
    return cwd_set(process, darwin_file_retain(file));
}

int shim_chdir(const char *path) {
    int error = darwin_fs_chdir_into(darwin_process_current(), path);
    if (error != 0) {
        errno = error;
        return -1;
    }
    return 0;
}
DARWIN_SHIM(chdir)

int shim_fchdir(int fd) {
    darwin_process *process = darwin_process_current();
    darwin_file *file = fd_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    int error = darwin_fs_fchdir_into(process, file);
    darwin_file_put(file);
    if (error != 0) {
        errno = error;
        return -1;
    }
    return 0;
}
DARWIN_SHIM(fchdir)

char *shim_getcwd(char *buffer, size_t size) {
    darwin_process *process = darwin_process_current();
    pthread_mutex_lock(&process->fd_lock);
    darwin_file *cwd = process->cwd == nullptr ? nullptr : darwin_file_retain(process->cwd);
    pthread_mutex_unlock(&process->fd_lock);
    char path[DARWIN_PATH_MAX] = "/";
    bool found = cwd == nullptr || darwin_file_guest_path(cwd, path);
    if (cwd != nullptr) {
        darwin_file_release(cwd);
    }
    if (!found) {
        return nullptr;
    }
    size_t length = strlen(path);
    if (buffer == nullptr) {
        if (size == 0) {
            size = length + 1;
        }
        buffer = darwin_malloc(size);
        if (buffer == nullptr) {
            return nullptr;
        }
    }
    if (length + 1 > size) {
        errno = ERANGE;
        return nullptr;
    }
    memcpy(buffer, path, length + 1);
    return buffer;
}
DARWIN_SHIM(getcwd)

char *shim_getwd(char *buffer) {
    return shim_getcwd(buffer, MAXPATHLEN);
}
DARWIN_SHIM(getwd)

// MARK: - Process state

void darwin_fs_process_init(darwin_process *process, darwin_process *parent, darwin_cred *cred) {
    if (parent == nullptr) {
        process->umask = 022;
        atomic_init(&process->cred, cred);
        return;
    }
    darwin_fd_copy(parent, process);
    pthread_mutex_lock(&parent->fd_lock);
    process->cwd = parent->cwd == nullptr ? nullptr : darwin_file_retain(parent->cwd);
    pthread_mutex_unlock(&parent->fd_lock);
    process->umask = parent->umask;
    atomic_init(&process->cred, darwin_cred_retain((darwin_cred *)darwin_process_cred(parent)));
    atomic_init(&process->sandbox,
                darwin_sandbox_retain(atomic_load_explicit(&parent->sandbox, memory_order_acquire)));
}

void darwin_fs_process_exec(darwin_process *process, darwin_cred *cred) {
    darwin_fd_close_on_exec(process);
    if (cred != nullptr) {
        darwin_process_set_cred(process, cred);
    }
}

void darwin_fs_process_exit(darwin_process *process) {
    darwin_fd_close_all(process);
    pthread_mutex_lock(&process->fd_lock);
    darwin_file *cwd = process->cwd;
    process->cwd = nullptr;
    pthread_mutex_unlock(&process->fd_lock);
    if (cwd != nullptr) {
        darwin_file_release(cwd);
    }
}

void darwin_fs_process_free(darwin_process *process) {
    darwin_sandbox_release(atomic_load_explicit(&process->sandbox, memory_order_relaxed));
    darwin_cred_release(atomic_load_explicit(&process->cred, memory_order_relaxed));
    for (uint32_t index = 0; index < process->cred_history_count; ++index) {
        darwin_cred_release(process->cred_history[index]);
    }
    free(process->cred_history);
}

// MARK: - Directories

typedef struct {
    char *buffer;
    size_t capacity;
    size_t used;
} dir_builder;

static void dir_add(void *context, const char *name, uint8_t type, ino_t inode) {
    dir_builder *builder = context;
    if (builder->buffer == nullptr) {
        return;
    }
    size_t length = strlen(name);
    size_t record = (offsetof(struct dirent, d_name) + length + 1 + 7) & ~(size_t)7;
    if (builder->used + record > builder->capacity) {
        builder->capacity *= 2;
        char *grown = darwin_malloc(builder->capacity);
        if (grown != nullptr) {
            memcpy(grown, builder->buffer, builder->used);
        }
        darwin_free(builder->buffer);
        builder->buffer = grown;
        if (grown == nullptr) {
            return;
        }
    }
    struct dirent *entry = (struct dirent *)(builder->buffer + builder->used);
    entry->d_ino = inode;
    entry->d_seekoff = builder->used;
    entry->d_reclen = (uint16_t)record;
    entry->d_namlen = (uint16_t)length;
    entry->d_type = type;
    memcpy(entry->d_name, name, length + 1);
    builder->used += record;
}

// Lists a directory as packed dirent records in domain memory.
static bool dir_snapshot(darwin_process *process, darwin_file *file, dir_builder *builder) {
    *builder = (dir_builder){.buffer = darwin_malloc(4096), .capacity = 4096};
    bool listed = builder->buffer != nullptr && darwin_directory_list(process, file, dir_add, builder);
    if (!listed || builder->buffer == nullptr) {
        if (listed || builder->buffer == nullptr) {
            errno = ENOMEM;
        }
        darwin_free(builder->buffer);
        return false;
    }
    return true;
}

// The DIR buffer holds a snapshot of packed dirent records in domain memory, so a forked child continues reading
// its own copy.
static bool dir_fill(DIR *dir) {
    darwin_process *process = darwin_process_current();
    darwin_file *file = darwin_fd_borrow(process, dir->__dd_fd);
    if (file == nullptr) {
        return false;
    }
    dir_builder builder;
    bool listed = dir_snapshot(process, file, &builder);
    darwin_file_put(file);
    if (!listed) {
        return false;
    }
    darwin_free(dir->__dd_buf);
    dir->__dd_buf = builder.buffer;
    dir->__dd_len = (int)builder.capacity;
    dir->__dd_size = (long)builder.used;
    dir->__dd_loc = 0;
    return true;
}

DIR *shim_fdopendir(int fd) {
    darwin_file *file = fd_borrow(fd);
    if (file == nullptr) {
        return nullptr;
    }
    darwin_file_put(file);
    DIR *dir = darwin_malloc(sizeof(DIR));
    if (dir == nullptr) {
        return nullptr;
    }
    memset(dir, 0, sizeof(*dir));
    dir->__dd_fd = fd;
    if (!dir_fill(dir)) {
        darwin_free(dir);
        return nullptr;
    }
    darwin_process_current()->fd_flags[fd] |= FD_CLOEXEC;
    return dir;
}
DARWIN_SHIM(fdopendir)

DIR *shim_opendir(const char *path) {
    int fd = open_in(darwin_process_current(), AT_FDCWD, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (fd < 0) {
        return nullptr;
    }
    DIR *dir = shim_fdopendir(fd);
    if (dir == nullptr) {
        int error = errno;
        darwin_fd_close(fd);
        errno = error;
    }
    return dir;
}
DARWIN_SHIM(opendir)

struct dirent *shim_readdir(DIR *dir) {
    if (dir->__dd_loc >= dir->__dd_size) {
        return nullptr;
    }
    struct dirent *entry = (struct dirent *)(dir->__dd_buf + dir->__dd_loc);
    dir->__dd_loc += entry->d_reclen;
    return entry;
}
DARWIN_SHIM(readdir)

int shim_readdir_r(DIR *dir, struct dirent *entry, struct dirent **result) {
    struct dirent *next = shim_readdir(dir);
    if (next != nullptr) {
        memcpy(entry, next, next->d_reclen < sizeof(*entry) ? next->d_reclen : sizeof(*entry));
        *result = entry;
    } else {
        *result = nullptr;
    }
    return 0;
}
DARWIN_SHIM(readdir_r)

int shim_closedir(DIR *dir) {
    int result = darwin_fd_close(dir->__dd_fd);
    darwin_free(dir->__dd_buf);
    darwin_free(dir);
    return result;
}
DARWIN_SHIM(closedir)

int shim_fdclosedir(DIR *dir) {
    int fd = dir->__dd_fd;
    darwin_free(dir->__dd_buf);
    darwin_free(dir);
    return fd;
}
DARWIN_SHIM(fdclosedir)

void shim_rewinddir(DIR *dir) {
    dir_fill(dir);
}
DARWIN_SHIM(rewinddir)

long shim_telldir(DIR *dir) {
    return dir->__dd_loc;
}
DARWIN_SHIM(telldir)

void shim_seekdir(DIR *dir, long location) {
    dir->__dd_loc = location;
}
DARWIN_SHIM(seekdir)

int shim_dirfd(DIR *dir) {
    return dir->__dd_fd;
}
DARWIN_SHIM(dirfd)

// Returns the records after the descriptor's offset, which counts bytes of the directory's packed records, and moves
// the offset past them. Only directories on host files have an offset.
ssize_t shim___getdirentries64(int fd, char *buffer, size_t size, off_t *base) {
    darwin_process *process = darwin_process_current();
    darwin_file *file = fd_borrow(fd);
    if (file == nullptr) {
        return -1;
    }
    off_t position = file->fd < 0 ? -1 : lseek(file->fd, 0, SEEK_CUR);
    dir_builder builder;
    if (position < 0 || !dir_snapshot(process, file, &builder)) {
        darwin_file_put(file);
        if (position < 0) {
            errno = EINVAL;
        }
        return -1;
    }
    size_t start = (size_t)position, end = start;
    while (end < builder.used) {
        size_t record = ((struct dirent *)(builder.buffer + end))->d_reclen;
        if (end + record - start > size) {
            break;
        }
        end += record;
    }
    ssize_t result = (ssize_t)(end - start);
    if (start < builder.used && end == start) {
        errno = EINVAL;
        result = -1;
    } else if (end > start) {
        memcpy(buffer, builder.buffer + start, end - start);
        lseek(file->fd, (off_t)end, SEEK_SET);
    }
    darwin_free(builder.buffer);
    darwin_file_put(file);
    *base = position;
    return result;
}
DARWIN_SHIM(__getdirentries64)

// MARK: - Temporary files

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
        int fd = open_in(darwin_process_current(), dirfd, template_path,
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
    parent = darwin_strdup(path);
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
    char *target = darwin_strdup(parent);
    if (target == nullptr) {
        result = ENOMEM;
        goto done;
    }
    if (shim_mkdirat(dirfd, target, mode) == 0) {
        darwin_free(target);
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
    darwin_free(target);
done:
    darwin_free(parent);
    errno = saved;
    return result;
}
DARWIN_SHIM(mkpathat_np)

int shim_mkpath_np(const char *path, mode_t mode) {
    return shim_mkpathat_np(AT_FDCWD, path, mode);
}
DARWIN_SHIM(mkpath_np)

// MARK: - Less common path operations

int shim_chroot(const char *path) {
    (void)path;
    errno = EPERM;
    return -1;
}
DARWIN_SHIM(chroot)

int shim_fclonefileat(int fd, int dirfd, const char *path, uint32_t flags) {
    darwin_node node;
    darwin_at at;
    if (!node_at(dirfd, path, false, DARWIN_ACCESS_CREATE, &node, &at)) {
        return -1;
    }
    struct stat source;
    if (shim_fstat(fd, &source) != 0) {
        return -1;
    }
    if (HOST_CALL(int, fd, fclonefileat(host, at.fd, at.name, flags)) != 0) {
        return -1;
    }
    copy_claim(node.mount, -1, node.rel, &(darwin_attr){.uid = source.st_uid, .gid = source.st_gid});
    return 0;
}
DARWIN_SHIM(fclonefileat)

int shim_clonefileat(int fromfd, const char *from, int tofd, const char *to, uint32_t flags) {
    darwin_process *process = darwin_process_current();
    darwin_node source;
    darwin_node target;
    darwin_at source_at;
    darwin_at target_at;
    if (!darwin_node_resolve_at(process, fromfd, from, (flags & CLONE_NOFOLLOW) == 0, &source) ||
        !darwin_node_resolve_at(process, tofd, to, false, &target) ||
        !darwin_node_at(process, &source, DARWIN_ACCESS_READ, &source_at) ||
        !darwin_node_at(process, &target, DARWIN_ACCESS_CREATE, &target_at)) {
        return -1;
    }
    darwin_attr attr;
    if (!source.exists) {
        errno = ENOENT;
        return -1;
    }
    darwin_node_attr(&source, &attr);
    if (!S_ISLNK(attr.mode) && !darwin_cred_permits(darwin_process_cred(process), &attr, R_OK, true)) {
        errno = EACCES;
        return -1;
    }
    if (clonefileat(source_at.fd, source_at.name, target_at.fd, target_at.name, flags | CLONE_NOFOLLOW) != 0) {
        return -1;
    }
    copy_claim(target.mount, -1, target.rel, &attr);
    return 0;
}
DARWIN_SHIM(clonefileat)

int shim_clonefile(const char *from, const char *to, uint32_t flags) {
    return shim_clonefileat(AT_FDCWD, from, AT_FDCWD, to, flags);
}
DARWIN_SHIM(clonefile)

int shim_copyfile(const char *from, const char *to, copyfile_state_t state, copyfile_flags_t flags) {
    darwin_process *process = darwin_process_current();
    darwin_node source;
    darwin_node target;
    darwin_attr attr = {};
    char host_from[PATH_MAX];
    char host_to[PATH_MAX];
    if (from != nullptr) {
        if (!node_host(AT_FDCWD, from, (flags & COPYFILE_NOFOLLOW_SRC) == 0, DARWIN_ACCESS_READ, &source, host_from)) {
            return -1;
        }
        if (source.exists) {
            darwin_node_attr(&source, &attr);
            if (!S_ISLNK(attr.mode) && !darwin_cred_permits(darwin_process_cred(process), &attr, R_OK, true)) {
                errno = EACCES;
                return -1;
            }
        }
    }
    if (to != nullptr) {
        if (!resolve(AT_FDCWD, to, (flags & COPYFILE_NOFOLLOW_DST) == 0, &target)) {
            return -1;
        }
        darwin_at at;
        bool exists = target.kind == DARWIN_NODE_HOST && target.exists;
        if (!darwin_node_at(process, &target, exists ? DARWIN_ACCESS_WRITE : DARWIN_ACCESS_CREATE, &at) ||
            darwin_node_host_path(&target, host_to) != 0) {
            return -1;
        }
    }
    // COPYFILE_CHECK returns what would be copied rather than 0.
    int result = copyfile(from == nullptr ? nullptr : host_from, to == nullptr ? nullptr : host_to, state, flags);
    if (result < 0) {
        return -1;
    }
    if (to != nullptr) {
        copy_claim(target.mount, -1, target.rel, from == nullptr ? nullptr : &attr);
    }
    return result;
}
DARWIN_SHIM(copyfile)

int shim_fcopyfile(int from, int to, copyfile_state_t state, copyfile_flags_t flags) {
    darwin_file *source = fd_borrow(from);
    if (source == nullptr) {
        return -1;
    }
    struct stat info;
    int host_from = source->fd;
    bool stated = darwin_file_stat(source, &info) == 0;
    int result = HOST_CHANGE(to, host_from < 0 || !stated ? (errno = ENOTSUP, -1)
                                                          : fcopyfile(host_from, host, state, flags));
    darwin_file_put(source);
    darwin_file *target = result == 0 ? fd_borrow(to) : nullptr;
    if (target != nullptr) {
        if (target->mount != nullptr) {
            copy_claim(target->mount, target->fd, nullptr, &(darwin_attr){.uid = info.st_uid, .gid = info.st_gid});
        }
        darwin_file_put(target);
    }
    return result;
}
DARWIN_SHIM(fcopyfile)

int shim_removefile(const char *path, removefile_state_t state, removefile_flags_t flags) {
    darwin_node node;
    char host[PATH_MAX];
    if (!resolve(AT_FDCWD, path, false, &node)) {
        return -1;
    }
    darwin_at at;
    if (!darwin_node_at(darwin_process_current(), &node, DARWIN_ACCESS_REMOVE, &at) ||
        darwin_node_host_path(&node, host) != 0) {
        return -1;
    }
    return removefile(host, state, flags);
}
DARWIN_SHIM(removefile)

int shim_undelete(const char *path) {
    (void)path;
    errno = ENOTSUP;
    return -1;
}
DARWIN_SHIM(undelete)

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
    darwin_process *process = darwin_process_current();
    darwin_node node;
    if (!resolve(AT_FDCWD, path, true, &node)) {
        return nullptr;
    }
    bool creating = (flags & O_CREAT) != 0 && node.kind == DARWIN_NODE_HOST && !node.exists;
    bool writing = (flags & O_ACCMODE) != O_RDONLY;
    darwin_at at;
    char host[PATH_MAX];
    if (!darwin_node_at(process, &node, creating ? DARWIN_ACCESS_CREATE : writing ? DARWIN_ACCESS_WRITE
                                                                                  : DARWIN_ACCESS_READ,
                        &at) ||
        (!creating && darwin_node_access(process, &node, writing ? R_OK | W_OK : R_OK, true) != 0) ||
        darwin_node_host_path(&node, host) != 0) {
        return nullptr;
    }
    mode_t guest_mode = S_IFREG | ((mode_t)mode & ~process->umask & ACCESSPERMS);
    DB *db = dbopen(host, flags, darwin_meta_host_mode(guest_mode), type, information);
    if (db != nullptr && creating) {
        node_created(&node, guest_mode);
    }
    return db;
}
DARWIN_SHIM(dbopen)

// The iOS sandbox denies POSIX shared memory outside application groups, so objects are files in the host temporary
// directory.
static bool shm_path(const char *name, char *path, size_t size) {
    uint64_t hash = 0xcbf29ce484222325;
    for (const char *c = name; *c != '\0'; ++c) {
        hash = (hash ^ (uint8_t)*c) * 0x100000001b3;
    }
    char directory[PATH_MAX];
    if (confstr(_CS_DARWIN_USER_TEMP_DIR, directory, sizeof(directory)) == 0) {
        return false;
    }
    return snprintf(path, size, "%sswipterm-shm-%d-%lx-%016llx", directory, getpid(),
                    (unsigned long)darwin_process_current()->container, (unsigned long long)hash) < (int)size;
}

int shim_shm_open(const char *name, int flags, ...) {
    mode_t mode = 0;
    if ((flags & O_CREAT) != 0) {
        va_list arguments;
        va_start(arguments, flags);
        mode = (mode_t)va_arg(arguments, int);
        va_end(arguments);
    }
    char path[PATH_MAX];
    if (!shm_path(name, path, sizeof(path))) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = open(path, (flags & (O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC)) | O_CLOEXEC | O_NOFOLLOW, mode);
    if (fd < 0) {
        return -1;
    }
    darwin_process *process = darwin_process_current();
    return darwin_fd_install(process, darwin_file_create(fd, flags & O_ACCMODE, nullptr), 0, true);
}
DARWIN_SHIM(shm_open)

int shim_shm_unlink(const char *name) {
    char path[PATH_MAX];
    if (!shm_path(name, path, sizeof(path))) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return unlink(path);
}
DARWIN_SHIM(shm_unlink)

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
    darwin_process *process = darwin_process_current();
    if (!node_host(AT_FDCWD, path, (options & XATTR_NOFOLLOW) == 0, changing ? DARWIN_ACCESS_WRITE : DARWIN_ACCESS_READ,
                   node, host)) {
        return false;
    }
    if (!changing && node->exists && darwin_node_access(process, node, R_OK, true) != 0) {
        return false;
    }
    return true;
}

ssize_t shim_getxattr(const char *path, const char *name, void *value, size_t size, uint32_t position, int options) {
    darwin_node node;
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
    return HOST_CALL(ssize_t, fd, fgetxattr(host, name, value, size, position, options));
}
DARWIN_SHIM(fgetxattr)

int shim_setxattr(const char *path, const char *name, const void *value, size_t size, uint32_t position,
                  int options) {
    darwin_node node;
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
    return HOST_CHANGE(fd, fsetxattr(host, name, value, size, position, options));
}
DARWIN_SHIM(fsetxattr)

ssize_t shim_listxattr(const char *path, char *names, size_t size, int options) {
    darwin_node node;
    char host[PATH_MAX];
    if (!xattr_node(path, options, false, &node, host)) {
        return -1;
    }
    return xattr_filter(names, listxattr(host, names, size, options | XATTR_NOFOLLOW));
}
DARWIN_SHIM(listxattr)

ssize_t shim_flistxattr(int fd, char *names, size_t size, int options) {
    return xattr_filter(names, HOST_CALL(ssize_t, fd, flistxattr(host, names, size, options)));
}
DARWIN_SHIM(flistxattr)

int shim_removexattr(const char *path, const char *name, int options) {
    darwin_node node;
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
    return HOST_CHANGE(fd, fremovexattr(host, name, options));
}
DARWIN_SHIM(fremovexattr)

acl_t shim_acl_get_fd(int fd) {
    return shim_acl_get_fd_np(fd, ACL_TYPE_EXTENDED);
}
DARWIN_SHIM(acl_get_fd)

int shim_acl_set_fd_np(int fd, acl_t acl, acl_type_t type) {
    return HOST_CHANGE(fd, acl_set_fd_np(host, acl, type));
}
DARWIN_SHIM(acl_set_fd_np)

int shim_acl_set_fd(int fd, acl_t acl) {
    return shim_acl_set_fd_np(fd, acl, ACL_TYPE_EXTENDED);
}
DARWIN_SHIM(acl_set_fd)

int shim_acl_set_file(const char *path, acl_type_t type, acl_t acl) {
    darwin_node node;
    char host[PATH_MAX];
    return node_host(AT_FDCWD, path, true, DARWIN_ACCESS_OWNER, &node, host) ? acl_set_link_np(host, type, acl) : -1;
}
DARWIN_SHIM(acl_set_file)

int shim_acl_set_link_np(const char *path, acl_type_t type, acl_t acl) {
    darwin_node node;
    char host[PATH_MAX];
    return node_host(AT_FDCWD, path, false, DARWIN_ACCESS_OWNER, &node, host) ? acl_set_link_np(host, type, acl) : -1;
}
DARWIN_SHIM(acl_set_link_np)

int shim_acl_delete_def_file(const char *path) {
    darwin_node node;
    char host[PATH_MAX];
    return node_host(AT_FDCWD, path, true, DARWIN_ACCESS_OWNER, &node, host) ? acl_delete_def_file(host) : -1;
}
DARWIN_SHIM(acl_delete_def_file)

// MARK: - Directory scanning

static void glob_closedir(void *dir) {
    shim_closedir(dir);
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
    DIR *dir = shim_fdopendir(fd);
    if (dir == nullptr) {
        return -1;
    }
    size_t count = 0;
    size_t capacity = 32;
    struct dirent **entries = darwin_malloc(capacity * sizeof(*entries));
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
            struct dirent **grown = shim_realloc(entries, capacity * 2 * sizeof(*entries));
            if (grown == nullptr) {
                goto fail;
            }
            entries = grown;
            capacity *= 2;
        }
        struct dirent *copy = darwin_malloc(entry->d_reclen);
        if (copy == nullptr) {
            goto fail;
        }
        memcpy(copy, entry, entry->d_reclen);
        entries[count++] = copy;
    }
    shim_fdclosedir(dir);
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
        darwin_free(entries[--count]);
    }
    darwin_free(entries);
    shim_fdclosedir(dir);
    errno = saved;
    return -1;
}

static int scan_at(int dirfd, const char *path, struct dirent ***out, scan_filter filter) {
    darwin_process *process = darwin_process_current();
    int fd = open_in(process, dirfd, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    int result = scan_fd(fd, out, filter);
    int saved = errno;
    darwin_fd_close(fd);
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
    darwin_libc *libc = darwin_libc_current();
    if (buffer == nullptr) {
        if (libc->tmpnam_buffer == nullptr && (libc->tmpnam_buffer = darwin_malloc(L_tmpnam)) == nullptr) {
            return nullptr;
        }
        buffer = libc->tmpnam_buffer;
    }
    snprintf(buffer, L_tmpnam, "%stmp.%lu.XXXXXX", P_tmpdir, libc->tmpnam_count++);
    return mktemp_fill(buffer);
}
DARWIN_SHIM(tmpnam)

// Tries the directory argument, P_tmpdir, TMPDIR and /tmp in the order of the UNIX03 tempnam.
char *shim_tempnam(const char *directory, const char *prefix) {
    char *name = darwin_malloc(MAXPATHLEN);
    if (name == nullptr) {
        return nullptr;
    }
    prefix = prefix == nullptr ? "tmp." : prefix;
    const char *candidates[] = {directory, P_tmpdir, darwin_getenv("TMPDIR"), _PATH_TMP};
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
    darwin_free(name);
    errno = saved;
    return nullptr;
}
DARWIN_SHIM(tempnam)
