#include "worker/stdio.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "shared/allocation.h"
#include "shared/descriptors.h"
#include "worker/control.h"
#include "worker/shim.h"
#include "worker/terminal.h"

#include <errno.h>
#include <fcntl.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

extern stdio_glue __sglue;

enum : int {
    STREAM_LINE_BUFFERED = 0x0001,
    STREAM_UNBUFFERED = 0x0002,
    STREAM_READ = 0x0004,
    STREAM_WRITE = 0x0008,
    STREAM_READ_WRITE = 0x0010,
    STREAM_MALLOC_BUFFER = 0x0080,
    STREAM_APPEND = 0x0100,
    // Neither free for libc to use nor part of fflush(NULL).
    STREAM_RESERVED = (short)0x8000,
};

static stdio_glue *following;

static stdio_state *state(void) {
    return (stdio_state *)ARENA_STREAMS;
}

static ssize_t stream_index(const FILE *stream) {
    size_t offset = (uintptr_t)stream - (uintptr_t)state()->streams;
    return offset < sizeof(state()->streams) ? (ssize_t)(offset / sizeof(FILE)) : -1;
}

static void mark_used(const FILE *stream) {
    ssize_t index = stream_index(stream);
    if (index >= 0 && index < 3) {
        state()->used[index] = true;
    }
}

static int stream_read(void *cookie, char *buffer, int size) {
    mark_used(cookie);
    return (int)guest_read(((FILE *)cookie)->_file, buffer, (size_t)size);
}

static int stream_write(void *cookie, const char *buffer, int size) {
    mark_used(cookie);
    return (int)guest_write(((FILE *)cookie)->_file, buffer, (size_t)size);
}

static fpos_t stream_seek(void *cookie, fpos_t offset, int whence) {
    int fd = ((FILE *)cookie)->_file;
    if (darwin_vfd_is_virtual(fd)) {
        return (fpos_t)shim_result(darwin_vfd_lseek(fd, (off_t)offset, whence));
    }
    return (fpos_t)lseek(fd, (off_t)offset, whence);
}

static int stream_close(void *cookie) {
    return shim_close(((FILE *)cookie)->_file);
}

int stdio_init(void) {
    // Advances libc's internal lastglue past __sglue via pthread_once so later _moreglue() calls do not unlink
    // stdio->glue.
    if (!__sglue.next) {
        FILE *seed = fopen("/dev/null", "r");
        if (seed) {
            fclose(seed);
        }
    }
    stdio_state *stdio = state();
    following = __sglue.next;
    stdio->glue = (stdio_glue){.next = following, .count = STDIO_STREAMS, .streams = stdio->streams};
    stdio_discard();
    __sglue.next = &stdio->glue;
    return 0;
}

// libc allocates the buffers of fgetln(3), longer ungetc(3), and its own stream buffers on the heap of the host.
static void forget_host_buffers(FILE *stream, bool release) {
    if (stream->_lb._base && !arena_contains(stream->_lb._base)) {
        if (release) {
            free(stream->_lb._base);
        }
        stream->_lb = (struct __sbuf){};
    }
    if (stream->_ub._base && stream->_ub._base != stream->_ubuf && !arena_contains(stream->_ub._base)) {
        if (release) {
            free(stream->_ub._base);
        }
        stream->_ub = (struct __sbuf){};
        stream->_p = ((stdio_extra *)stream->_extra)->pushed_back;
        stream->_r = stream->_ur;
    }
    if ((stream->_flags & STREAM_MALLOC_BUFFER) && stream->_bf._base && !arena_contains(stream->_bf._base)) {
        if (release) {
            free(stream->_bf._base);
        }
        stream->_flags &= ~STREAM_MALLOC_BUFFER;
        stream->_bf = (struct __sbuf){};
        stream->_p = nullptr;
        stream->_r = 0;
        stream->_w = 0;
        stream->_lbfsize = 0;
        if (stream->_ub._base == stream->_ubuf) {
            stream->_ub = (struct __sbuf){};
            ((stdio_extra *)stream->_extra)->pushed_back = nullptr;
            stream->_ur = 0;
        }
    }
}

static void clear_stream(size_t index) {
    stdio_state *stdio = state();
    forget_host_buffers(&stdio->streams[index], true);
    stdio->extras[index] = (stdio_extra){.lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER};
    stdio->streams[index] =
        (FILE){._flags = STREAM_RESERVED, ._file = -1, ._extra = (struct __sFILEX *)&stdio->extras[index]};
    stdio->buffers[index] = nullptr;
}

static void set_standard(void) {
    __stdinp = &state()->streams[0];
    __stdoutp = &state()->streams[1];
    __stderrp = &state()->streams[2];
}

void stdio_discard(void) {
    for (size_t index = 0; index < STDIO_STREAMS; ++index) {
        if (state()->streams[index]._flags != STREAM_RESERVED || state()->streams[index]._cookie) {
            clear_stream(index);
        }
    }
    set_standard();
}

static void set_buffer(size_t index, int mode, size_t size) {
    stdio_state *stdio = state();
    void *buffer;
    HOST_CALL((buffer = runtime_malloc(size)) ? 0 : -1);
    void *previous = stdio->buffers[index];
    if (buffer && HOST_CALL(setvbuf(&stdio->streams[index], buffer, mode, size)) == 0) {
        stdio->buffers[index] = buffer;
        runtime_free(previous);
    } else {
        runtime_free(buffer);
    }
}

static void attach_buffer(size_t index) {
    int fd = state()->streams[index]._file;
    struct stat info;
    bool known = fd >= 0 && HOST_CALL(shim_fstat(fd, &info)) == 0;
    size_t size = known && info.st_blksize > 0 ? (size_t)info.st_blksize : BUFSIZ;
    bool terminal = known && (S_ISCHR(info.st_mode) || S_ISSOCK(info.st_mode)) && HOST_CALL((int)guest_isatty(fd));
    set_buffer(index, terminal ? _IOLBF : _IOFBF, MIN(size, 128 << 10));
}

static void open_stream(size_t index, int fd, int flags) {
    FILE *stream = &state()->streams[index];
    stream->_file = (short)fd;
    stream->_cookie = stream;
    stream->_read = stream_read;
    stream->_write = stream_write;
    stream->_seek = stream_seek;
    stream->_close = stream_close;
    stream->_flags = (short)flags;
}

void stdio_start(void) {
    static const int flags[] = {STREAM_READ, STREAM_WRITE, STREAM_WRITE | STREAM_UNBUFFERED};
    for (int fd = 0; fd < 3; ++fd) {
        clear_stream((size_t)fd);
        open_stream((size_t)fd, fd, flags[fd]);
        state()->used[fd] = fd == STDERR_FILENO;
    }
    attach_buffer(0);
    attach_buffer(1);
    setvbuf(&state()->streams[2], nullptr, _IONBF, 0);
}

void stdio_reopened(void) {
    for (size_t index = 0; index < 3; ++index) {
        const FILE *stream = &state()->streams[index];
        if (!state()->used[index] && stream->_file >= 0 && stream->_p == stream->_bf._base && !stream->_r) {
            attach_buffer(index);
        }
    }
}

void stdio_capture(void) {
    FILE *standard[] = {__stdinp, __stdoutp, __stderrp};
    memcpy(state()->standard, standard, sizeof(standard));
}

void stdio_restored(void) {
    state()->glue.next = following;
    __stdinp = state()->standard[0];
    __stdoutp = state()->standard[1];
    __stderrp = state()->standard[2];
    for (size_t index = 0; index < STDIO_STREAMS; ++index) {
        forget_host_buffers(&state()->streams[index], false);
    }
}

// A stream that libc closed has no flags, and one that this file cleared has no cookie.
static bool stream_free(const FILE *stream) {
    return !stream->_flags || (stream->_flags == STREAM_RESERVED && !stream->_cookie);
}

static ssize_t take_stream(void) {
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    ssize_t found = -1;
    os_unfair_lock_lock(&lock);
    for (size_t index = 3; index < STDIO_STREAMS; ++index) {
        if (stream_free(&state()->streams[index])) {
            void *buffer = state()->buffers[index];
            clear_stream(index);
            runtime_free(buffer);
            state()->streams[index]._cookie = &state()->streams[index];
            found = (ssize_t)index;
            break;
        }
    }
    os_unfair_lock_unlock(&lock);
    if (found < 0) {
        errno = EMFILE;
    }
    return found;
}

static int parse_mode(const char *mode, int *access) {
    int flags;
    switch (*mode) {
    case 'r':
        flags = STREAM_READ;
        *access = O_RDONLY;
        break;
    case 'w':
        flags = STREAM_WRITE;
        *access = O_WRONLY;
        break;
    case 'a':
        flags = STREAM_WRITE | STREAM_APPEND;
        *access = O_WRONLY;
        break;
    default:
        return 0;
    }
    if (strchr(mode, '+')) {
        flags = (flags & STREAM_APPEND) | STREAM_READ_WRITE;
        *access = O_RDWR;
    }
    return flags;
}

FILE *stdio_open(int fd, const char *mode) {
    int access = 0;
    int flags = parse_mode(mode, &access);
    int status =
        flags ? (darwin_vfd_is_virtual(fd) ? darwin_vfd_get_status_flags(fd) : HOST_CALL(fcntl(fd, F_GETFL))) : 0;
    if (status < 0) {
        errno = -status;
        return nullptr;
    }
    if (!flags || fd > SHRT_MAX || ((status & O_ACCMODE) != O_RDWR && (status & O_ACCMODE) != access)) {
        errno = flags && fd > SHRT_MAX ? EMFILE : EINVAL;
        return nullptr;
    }
    ssize_t index = take_stream();
    if (index < 0) {
        return nullptr;
    }
    if (strchr(mode, 'e')) {
        if (darwin_vfd_is_virtual(fd)) {
            darwin_vfd_fcntl(fd, F_SETFD, FD_CLOEXEC);
        } else {
            HOST_CALL(fcntl(fd, F_SETFD, FD_CLOEXEC));
        }
    }
    if (status & O_APPEND) {
        flags &= ~STREAM_APPEND;
    }
    open_stream((size_t)index, fd, flags);
    attach_buffer((size_t)index);
    return &state()->streams[index];
}

static FILE *shim_fdopen(int fd, const char *mode) {
    return darwin_fd_visible(fd) ? stdio_open(fd, mode) : nullptr;
}
WORKER_SHIM(fdopen)

static void retire(size_t index, void *buffer) {
    clear_stream(index);
    HOST_CALL((runtime_free(buffer), 0));
}

int stdio_close(FILE *stream) {
    ssize_t index = stream_index(stream);
    if (index < 0) {
        return fclose(stream);
    }
    void *buffer = state()->buffers[index];
    int result = fclose(stream);
    retire((size_t)index, buffer);
    return result;
}
WORKER_SHIM_AS(fclose, stdio_close)

static FILE *shim_worker_freopen(const char *path, const char *mode, FILE *stream) {
    FILE *result = shim_freopen(path, mode, stream);
    ssize_t index = stream_index(stream);
    if (index >= 0) {
        if (result) {
            state()->streams[index]._read = stream_read;
            state()->streams[index]._write = stream_write;
            state()->streams[index]._seek = stream_seek;
            state()->streams[index]._close = stream_close;
            attach_buffer((size_t)index);
            if (index < 3) {
                state()->used[index] = false;
            }
        } else {
            void *buffer = state()->buffers[index];
            retire((size_t)index, buffer);
        }
    }
    return result;
}
WORKER_SHIM_AS(freopen, shim_worker_freopen)

static int shim_setvbuf(FILE *stream, char *buffer, int mode, size_t size) {
    mark_used(stream);
    ssize_t index = stream_index(stream);
    if (index < 0 || (buffer && size) || mode == _IONBF) {
        return setvbuf(stream, buffer, mode, size);
    }
    if (mode != _IOFBF && mode != _IOLBF) {
        return EOF;
    }
    set_buffer((size_t)index, mode, size ?: BUFSIZ);
    return 0;
}
WORKER_SHIM(setvbuf)

static void shim_setbuffer(FILE *stream, char *buffer, int size) {
    shim_setvbuf(stream, buffer, buffer ? _IOFBF : _IONBF, (size_t)size);
}
WORKER_SHIM(setbuffer)

static void shim_setbuf(FILE *stream, char *buffer) {
    shim_setbuffer(stream, buffer, BUFSIZ);
}
WORKER_SHIM(setbuf)

static int shim_setlinebuf(FILE *stream) {
    return shim_setvbuf(stream, nullptr, _IOLBF, 0);
}
WORKER_SHIM(setlinebuf)

static FILE *shim_funopen(const void *cookie, int (*read)(void *, char *, int), int (*write)(void *, const char *, int),
                          fpos_t (*seek)(void *, fpos_t, int), int (*close)(void *)) {
    if (!read && !write) {
        errno = EINVAL;
        return nullptr;
    }
    ssize_t index = take_stream();
    if (index < 0) {
        return nullptr;
    }
    FILE *stream = &state()->streams[index];
    open_stream((size_t)index, -1, read && write ? STREAM_READ_WRITE : read ? STREAM_READ : STREAM_WRITE);
    stream->_cookie = (void *)cookie;
    stream->_read = read;
    stream->_write = write;
    stream->_seek = seek;
    stream->_close = close;
    set_buffer((size_t)index, _IOFBF, BUFSIZ);
    return stream;
}
WORKER_SHIM(funopen)

ssize_t guest_getdelim(char **line, size_t *capacity, int delimiter, FILE *stream) {
    guest_thread *thread = thread_current();
    if (!line || !capacity) {
        errno = EINVAL;
        return -1;
    }
    ssize_t length = getdelim(&thread->line, &thread->line_size, delimiter, stream);
    size_t needed = length < 0 ? 1 : (size_t)length + 1;
    if (!*line || *capacity < needed) {
        size_t grown = MAX(needed, *line ? *capacity * 2 : 128);
        char *next = guest_realloc(*line, grown);
        if (!next) {
            return -1;
        }
        if (!*line) {
            *next = '\0';
        }
        *line = next;
        *capacity = grown;
    }
    if (length >= 0) {
        memcpy(*line, thread->line, needed);
    }
    return length;
}
WORKER_SHIM_AS(getdelim, guest_getdelim)

static ssize_t shim_getline(char **line, size_t *capacity, FILE *stream) {
    return guest_getdelim(line, capacity, '\n', stream);
}
WORKER_SHIM(getline)
