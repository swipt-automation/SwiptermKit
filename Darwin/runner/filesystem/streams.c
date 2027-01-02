#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/resolve.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/syscall_hooks.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "runner/state.h"
#include "shared/allocation.h"
#include "shared/log.h"

#include <ctype.h>
#include <db.h>
#include <errno.h>
#include <fcntl.h>
#include <ndbm.h>
#include <nl_types.h>
#include <os/lock.h>
#include <paths.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <util.h>

int shim_opendev(char *path, int flags, int device_flags, char **real_path) {
    DARWIN_STATIC_BUFFER(opendev_path, PATH_MAX, path);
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

// MARK: - Streams

int darwin_stream_open(const char *path, const char *mode) {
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

#ifndef DARWIN_WORKER
typedef struct vfd_stream {
    struct vfd_stream *next;
    FILE *stream;
    int fd;
} vfd_stream;

static os_unfair_lock vfd_stream_lock = OS_UNFAIR_LOCK_INIT;
static vfd_stream *vfd_streams;

static vfd_stream *vfd_stream_find(FILE *stream) {
    os_unfair_lock_lock(&vfd_stream_lock);
    vfd_stream *cur = vfd_streams;
    while (cur && cur->stream != stream) {
        cur = cur->next;
    }
    os_unfair_lock_unlock(&vfd_stream_lock);
    return cur;
}

void darwin_streams_fork_prepare(void) {
    os_unfair_lock_lock(&vfd_stream_lock);
}

void darwin_streams_fork_done(bool child) {
    if (child) {
        vfd_stream_lock = OS_UNFAIR_LOCK_INIT;
    } else {
        os_unfair_lock_unlock(&vfd_stream_lock);
    }
}

static int vfd_sread(void *cookie, char *buf, int len) {
    vfd_stream *vs = cookie;
    return darwin_vfd_is_virtual(vs->fd) ? (int)shim_result(darwin_vfd_read(vs->fd, buf, (size_t)len))
                                         : (int)(read)(vs->fd, buf, (size_t)len);
}

static int vfd_swrite(void *cookie, const char *buf, int len) {
    vfd_stream *vs = cookie;
    return darwin_vfd_is_virtual(vs->fd) ? (int)shim_result(darwin_vfd_write(vs->fd, buf, (size_t)len))
                                         : (int)(write)(vs->fd, buf, (size_t)len);
}

static fpos_t vfd_sseek(void *cookie, fpos_t off, int whence) {
    vfd_stream *vs = cookie;
    return darwin_vfd_is_virtual(vs->fd) ? (fpos_t)shim_result(darwin_vfd_lseek(vs->fd, (off_t)off, whence))
                                         : (fpos_t)(lseek)(vs->fd, (off_t)off, whence);
}

static int vfd_sclose(void *cookie) {
    vfd_stream *vs = cookie;
    int fd = vs->fd;
    os_unfair_lock_lock(&vfd_stream_lock);
    vfd_stream **link = &vfd_streams;
    while (*link) {
        if (*link == vs) {
            *link = vs->next;
            break;
        }
        link = &(*link)->next;
    }
    os_unfair_lock_unlock(&vfd_stream_lock);
    runtime_free(vs);
    return shim_close(fd);
}

static FILE *vfd_fdopen_runner(int fd, const char *mode) {
    int status = darwin_vfd_get_status_flags(fd);
    if (status < 0) {
        errno = EBADF;
        return nullptr;
    }
    bool want_r = *mode == 'r' || strchr(mode, '+') != nullptr;
    bool want_w = *mode == 'w' || *mode == 'a' || strchr(mode, '+') != nullptr;
    int acc = status & O_ACCMODE;
    if ((want_r && acc == O_WRONLY) || (want_w && acc == O_RDONLY)) {
        errno = EINVAL;
        return nullptr;
    }
    if (*mode == 'a' && (status & O_APPEND) == 0) {
        darwin_vfd_fcntl(fd, F_SETFL, status | O_APPEND);
    }
    vfd_stream *vs = runtime_calloc(1, sizeof(*vs));
    if (!vs) {
        errno = ENOMEM;
        return nullptr;
    }
    vs->fd = fd;
    FILE *stream = funopen(vs, want_r ? vfd_sread : nullptr, want_w ? vfd_swrite : nullptr, vfd_sseek, vfd_sclose);
    if (!stream) {
        runtime_free(vs);
        return nullptr;
    }
    vs->stream = stream;
    os_unfair_lock_lock(&vfd_stream_lock);
    vs->next = vfd_streams;
    vfd_streams = vs;
    os_unfair_lock_unlock(&vfd_stream_lock);
    return stream;
}

static int (*orig_std_read[3])(void *, char *, int);
static int (*orig_std_write[3])(void *, const char *, int);
static fpos_t (*orig_std_seek[3])(void *, fpos_t, int);
static int (*orig_std_close[3])(void *);

static int std_index(const FILE *f) {
    return f == __stdinp ? 0 : f == __stdoutp ? 1 : f == __stderrp ? 2 : -1;
}

static int runner_std_read(void *cookie, char *buf, int len) {
    FILE *f = cookie;
    if (f->_file >= 0 && darwin_vfd_is_virtual(f->_file)) {
        return (int)shim_result(darwin_vfd_read(f->_file, buf, (size_t)len));
    }
    int idx = std_index(f);
    return idx >= 0 && orig_std_read[idx] ? orig_std_read[idx](cookie, buf, len) : -1;
}

static int runner_std_write(void *cookie, const char *buf, int len) {
    FILE *f = cookie;
    if (f->_file >= 0 && darwin_vfd_is_virtual(f->_file)) {
        return (int)shim_result(darwin_vfd_write(f->_file, buf, (size_t)len));
    }
    int idx = std_index(f);
    return idx >= 0 && orig_std_write[idx] ? orig_std_write[idx](cookie, buf, len) : -1;
}

static fpos_t runner_std_seek(void *cookie, fpos_t off, int whence) {
    FILE *f = cookie;
    if (f->_file >= 0 && darwin_vfd_is_virtual(f->_file)) {
        return (fpos_t)shim_result(darwin_vfd_lseek(f->_file, (off_t)off, whence));
    }
    int idx = std_index(f);
    return idx >= 0 && orig_std_seek[idx] ? orig_std_seek[idx](cookie, off, whence) : -1;
}

static int runner_std_close(void *cookie) {
    FILE *f = cookie;
    if (f->_file >= 0 && darwin_vfd_is_virtual(f->_file)) {
        return shim_close(f->_file);
    }
    int idx = std_index(f);
    return idx >= 0 && orig_std_close[idx] ? orig_std_close[idx](cookie) : 0;
}

void darwin_streams_init(void) {
    FILE *streams[3] = {__stdinp, __stdoutp, __stderrp};
    for (int i = 0; i < 3; ++i) {
        if (!streams[i]) {
            continue;
        }
        orig_std_read[i] = streams[i]->_read;
        orig_std_write[i] = streams[i]->_write;
        orig_std_seek[i] = streams[i]->_seek;
        orig_std_close[i] = streams[i]->_close;
        if (streams[i]->_read) {
            streams[i]->_read = runner_std_read;
        }
        if (streams[i]->_write) {
            streams[i]->_write = runner_std_write;
        }
        if (streams[i]->_seek) {
            streams[i]->_seek = runner_std_seek;
        }
        if (streams[i]->_close) {
            streams[i]->_close = runner_std_close;
        }
    }
}

FILE *darwin_fdopen(int fd, const char *mode) {
    if (darwin_vfd_is_virtual(fd)) {
        return vfd_fdopen_runner(fd, mode);
    }
    return fdopen(fd, mode);
}

static FILE *shim_fdopen(int fd, const char *mode) {
    return darwin_fdopen(fd, mode);
}
DARWIN_SHIM(fdopen)

int darwin_fileno(FILE *stream) {
    const vfd_stream *virtual = vfd_stream_find(stream);
    return virtual != nullptr ? virtual->fd : fileno(stream);
}

static int shim_fileno(FILE *stream) {
    return darwin_fileno(stream);
}
DARWIN_SHIM(fileno)

#else
FILE *darwin_fdopen(int fd, const char *mode) {
    return fdopen(fd, mode);
}

int darwin_fileno(FILE *stream) {
    return fileno(stream);
}
#endif

static FILE *stream_from_fd(int fd, const char *mode) {
    if (fd < 0) {
        return nullptr;
    }
    FILE *stream = darwin_fdopen(fd, mode);
    if (stream == nullptr) {
        HOST_CALL(shim_close(fd));
    }
    return stream;
}

FILE *shim_fopen(const char *path, const char *mode) {
    return stream_from_fd(darwin_stream_open(path, mode), mode);
}
DARWIN_SHIM(fopen)

FILE *shim_freopen(const char *path, const char *mode, FILE *stream) {
    if (path == nullptr) {
        return freopen(nullptr, mode, stream);
    }
    HOST_CALL(fflush(stream));
    int target = darwin_fileno(stream);
    int fd = darwin_stream_open(path, mode);
    if (fd < 0 || shim_dup2(fd, target) < 0 || (strchr(mode, 'e') && shim_fcntl(target, F_SETFD, FD_CLOEXEC) < 0)) {
        if (fd >= 0) {
            HOST_CALL(shim_close(fd));
        }
        HOST_CALL(fclose(stream));
        return nullptr;
    }
    if (fd != target) {
        HOST_CALL(shim_close(fd));
    }
#ifndef DARWIN_WORKER
    if (vfd_stream_find(stream) != nullptr) {
        bool want_r = *mode == 'r' || strchr(mode, '+') != nullptr;
        bool want_w = *mode == 'w' || *mode == 'a' || strchr(mode, '+') != nullptr;
        stream->_flags &= (short)~(__SRD | __SWR | __SRW | __SEOF | __SERR | __SAPP);
        stream->_flags |= (short)((want_r && want_w) ? __SRW : (want_w ? __SWR : __SRD));
        if (*mode == 'a') {
            stream->_flags |= __SAPP;
        }
        stream->_read = want_r ? vfd_sread : nullptr;
        stream->_write = want_w ? vfd_swrite : nullptr;
        stream->_r = 0;
        stream->_w = 0;
        stream->_p = stream->_bf._base;
        return stream;
    }
    if (darwin_vfd_is_virtual(target)) {
        if (stream == __stdinp || stream == __stdoutp || stream == __stderrp) {
            clearerr(stream);
            return stream;
        }
        stream->_file = -1;
        fclose(stream);
        return vfd_fdopen_runner(target, mode);
    }
#endif
    char access[3] = {*mode, strchr(mode, '+') ? '+' : '\0'};
    return freopen(nullptr, access, stream);
}
DARWIN_SHIM(freopen)

// MARK: - Databases and catalogs

// Makes the path that has host code reach what the program means by `path`.
static bool host_file(const char *path, char host[PATH_MAX]) {
    char *message = nullptr;
    int error = darwin_syscall_hooks_ensure(&message);
    if (error != 0) {
        darwin_log("libsystem_kernel: %s\n", message ?: strerror(error));
        process_free(message);
        errno = error;
        return false;
    }
    if (*path == '/') {
        return darwin_guest_path_alias(path, host);
    }
    char directory[DARWIN_PATH_MAX];
    char absolute[PATH_MAX];
    if (darwin_getcwd(directory) != 0) {
        return false;
    }
    if (snprintf(absolute, sizeof(absolute), "%s/%s", directory, path) >= (int)sizeof(absolute)) {
        errno = ENAMETOOLONG;
        return false;
    }
    return darwin_guest_path_alias(absolute, host);
}

DB *shim_dbopen(const char *path, int flags, int mode, DBTYPE type, const void *information) {
    char host[PATH_MAX];
    if (path != nullptr && !host_file(path, host)) {
        return nullptr;
    }
    return dbopen(path == nullptr ? nullptr : host, flags, mode, type, information);
}
DARWIN_SHIM(dbopen)

static DBM *shim_dbm_open(const char *name, int flags, mode_t mode) {
    char host[PATH_MAX];
    return host_file(name, host) ? dbm_open(host, flags, mode) : nullptr;
}
DARWIN_SHIM(dbm_open)

nl_catd shim_catopen(const char *name, int flags) {
    if (strchr(name, '/') == nullptr) {
        return catopen(name, flags);
    }
    char host[PATH_MAX];
    return host_file(name, host) ? catopen(host, flags) : (nl_catd)-1;
}
DARWIN_SHIM(catopen)
