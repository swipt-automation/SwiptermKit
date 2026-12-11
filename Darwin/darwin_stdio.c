#include "darwin_libc.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wchar.h>
#include <xlocale.h>

enum : int {
    STDIO_BUFFER_SIZE = 16384,
};

int shim_open(const char *path, int flags, ...);
int shim_isatty(int fd);
off_t shim_lseek(int fd, off_t offset, int whence);
int shim_dup2(int fd, int other);
int shim_mkstemp(char *template_path);
int shim_unlink(const char *path);

static darwin_file_extra *extra_of(FILE *file) {
    return (darwin_file_extra *)file->_extra;
}

static void update_write_space(FILE *file) {
    int used = (int)(file->_p - file->_bf._base);
    if ((file->_flags & __SNBF) != 0) {
        file->_w = 0;
    } else if ((file->_flags & __SLBF) != 0) {
        file->_w = -used;
    } else {
        file->_w = file->_bf._size - used;
    }
}

static void make_buffer(FILE *file) {
    if (file->_bf._base != nullptr) {
        return;
    }
    darwin_file_extra *extra = extra_of(file);
    if ((file->_flags & __SNBF) == 0) {
        if (extra->cookie_write == nullptr && extra->cookie_read == nullptr && file->_file >= 0 &&
            shim_isatty(file->_file)) {
            file->_flags |= __SLBF;
        }
        unsigned char *buffer = darwin_malloc(STDIO_BUFFER_SIZE);
        if (buffer != nullptr) {
            file->_bf._base = buffer;
            file->_bf._size = STDIO_BUFFER_SIZE;
            extra->owns_buffer = true;
            file->_lbfsize = (file->_flags & __SLBF) != 0 ? -STDIO_BUFFER_SIZE : 0;
            file->_p = buffer;
            return;
        }
        file->_flags |= __SNBF;
    }
    file->_bf._base = file->_nbuf;
    file->_bf._size = 1;
    file->_lbfsize = 0;
    file->_p = file->_nbuf;
}

static ssize_t raw_write(FILE *file, const void *data, size_t size) {
    darwin_file_extra *extra = extra_of(file);
    size_t done = 0;
    while (done < size) {
        ssize_t written;
        if (extra->cookie_write != nullptr) {
            size_t chunk = size - done > INT_MAX ? INT_MAX : size - done;
            written = extra->cookie_write(extra->cookie, (const char *)data + done, (int)chunk);
        } else {
            written = darwin_fd_write(file->_file, (const char *)data + done, size - done);
        }
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (written == 0) {
            return -1;
        }
        done += (size_t)written;
    }
    return (ssize_t)done;
}

static ssize_t raw_read(FILE *file, void *data, size_t size) {
    darwin_file_extra *extra = extra_of(file);
    if (extra->cookie_read != nullptr) {
        return extra->cookie_read(extra->cookie, data, size > INT_MAX ? INT_MAX : (int)size);
    }
    if (extra->cookie_write != nullptr) {
        errno = EBADF;
        return -1;
    }
    return darwin_fd_read(file->_file, data, size);
}

static int flush_write(FILE *file) {
    if ((file->_flags & __SWR) == 0 || file->_bf._base == nullptr) {
        return 0;
    }
    size_t used = (size_t)(file->_p - file->_bf._base);
    file->_p = file->_bf._base;
    int result = 0;
    if (used > 0 && raw_write(file, file->_bf._base, used) < 0) {
        file->_flags |= __SERR;
        result = EOF;
    }
    update_write_space(file);
    return result;
}

static bool can_write(FILE *file) {
    return (file->_flags & (__SWR | __SRW)) != 0;
}

static bool can_read(FILE *file) {
    return (file->_flags & (__SRD | __SRW)) != 0;
}

static void orient(FILE *file, int orientation) {
    darwin_file_extra *extra = extra_of(file);
    if (extra->orientation == 0) {
        extra->orientation = orientation;
    }
}

static bool enter_write(FILE *file) {
    if (!can_write(file)) {
        file->_flags |= __SERR;
        errno = EBADF;
        return false;
    }
    orient(file, -1);
    if ((file->_flags & __SWR) == 0) {
        if ((file->_flags & __SRD) != 0) {
            if (file->_r > 0 && extra_of(file)->cookie_read == nullptr) {
                (void)shim_lseek(file->_file, -(off_t)file->_r, SEEK_CUR);
            }
            file->_r = 0;
            file->_flags &= ~__SRD;
        }
        file->_flags |= __SWR;
    }
    make_buffer(file);
    if (file->_p == nullptr) {
        file->_p = file->_bf._base;
    }
    update_write_space(file);
    return true;
}

static bool enter_read(FILE *file) {
    if (!can_read(file)) {
        file->_flags |= __SERR;
        errno = EBADF;
        return false;
    }
    orient(file, -1);
    if ((file->_flags & __SWR) != 0) {
        if (flush_write(file) != 0) {
            return false;
        }
        file->_flags &= ~__SWR;
        file->_w = 0;
        file->_p = file->_bf._base;
        file->_r = 0;
    }
    file->_flags |= __SRD;
    make_buffer(file);
    return true;
}

static void flush_line_buffered_output(void) {
    darwin_libc *libc = darwin_libc_current();
    FILE *out = libc->stdout_file;
    if (out != nullptr && (out->_flags & __SWR) != 0 && (out->_flags & (__SLBF | __SNBF)) != 0) {
        flush_write(out);
    }
}

// Returns 0 when `file` has unread bytes after the call.
static int refill(FILE *file) {
    if (!enter_read(file)) {
        return EOF;
    }
    if ((file->_flags & __SEOF) != 0) {
        return EOF;
    }
    if ((file->_flags & (__SLBF | __SNBF)) != 0 || file == darwin_libc_current()->stdin_file) {
        flush_line_buffered_output();
    }
    ssize_t count = raw_read(file, file->_bf._base, (size_t)file->_bf._size);
    file->_p = file->_bf._base;
    if (count <= 0) {
        file->_r = 0;
        file->_flags |= count == 0 ? __SEOF : __SERR;
        return EOF;
    }
    file->_r = (int)count;
    return 0;
}

static int get_char(FILE *file) {
    if (file->_r > 0 && (file->_flags & __SRD) != 0) {
        file->_r--;
        return *file->_p++;
    }
    if (refill(file) != 0) {
        return EOF;
    }
    file->_r--;
    return *file->_p++;
}

int shim___srget(FILE *file) {
    // The inline getc macro already decremented _r below zero.
    if (file->_r < 0) {
        file->_r = 0;
    }
    return get_char(file);
}
DARWIN_SHIM(__srget)

int shim___swbuf(int character, FILE *file) {
    if (!enter_write(file)) {
        return EOF;
    }
    unsigned char byte = (unsigned char)character;
    if (file->_p - file->_bf._base >= file->_bf._size && flush_write(file) != 0) {
        return EOF;
    }
    *file->_p++ = byte;
    int used = (int)(file->_p - file->_bf._base);
    if (used >= file->_bf._size || (file->_flags & __SNBF) != 0 ||
        ((file->_flags & __SLBF) != 0 && byte == '\n')) {
        if (flush_write(file) != 0) {
            return EOF;
        }
    }
    update_write_space(file);
    return byte;
}
DARWIN_SHIM(__swbuf)

static int put_char(int character, FILE *file) {
    if ((file->_flags & __SWR) != 0 && file->_bf._base != nullptr) {
        if (--file->_w >= 0 || (file->_w >= file->_lbfsize && (char)character != '\n')) {
            return *file->_p++ = (unsigned char)character;
        }
    }
    return shim___swbuf(character, file);
}

// MARK: - Allocation

static FILE *file_create(int fd, short flags) {
    darwin_libc *libc = darwin_libc_current();
    FILE *file = darwin_malloc(sizeof(FILE) + sizeof(darwin_file_extra));
    if (file == nullptr) {
        return nullptr;
    }
    memset(file, 0, sizeof(FILE) + sizeof(darwin_file_extra));
    darwin_file_extra *extra = (darwin_file_extra *)(file + 1);
    file->_extra = (struct __sFILEX *)extra;
    file->_file = (short)fd;
    file->_flags = flags;
    extra->next = libc->open_files;
    libc->open_files = file;
    return file;
}

static void std_file_init(darwin_libc *libc, int index, int fd, short flags) {
    FILE *file = &libc->std_files[index];
    memset(file, 0, sizeof(*file));
    darwin_file_extra *extra = &libc->std_extra[index];
    memset(extra, 0, sizeof(*extra));
    extra->is_std = true;
    file->_extra = (struct __sFILEX *)extra;
    file->_file = (short)fd;
    file->_flags = flags;
    extra->next = libc->open_files;
    libc->open_files = file;
}

// Unbuffered, since every process that writes to them through a resident image shares them, and not on any list of open
// files; their descriptors are those of the calling process.
FILE *darwin_stdio_shared_file(int index) {
    static FILE files[3];
    static darwin_file_extra extras[3];
    if (files[index]._extra == nullptr) {
        extras[index].is_std = true;
        files[index]._extra = (struct __sFILEX *)&extras[index];
        files[index]._file = (short)index;
        files[index]._flags = (short)((index == 0 ? __SRD : __SWR) | __SNBF);
    }
    return &files[index];
}

void darwin_stdio_init(darwin_domain *domain) {
    darwin_libc *libc = domain->libc;
    libc->open_files = nullptr;
    std_file_init(libc, 0, 0, __SRD);
    std_file_init(libc, 1, 1, __SWR);
    std_file_init(libc, 2, 2, __SWR | __SNBF);
    libc->stdin_file = &libc->std_files[0];
    libc->stdout_file = &libc->std_files[1];
    libc->stderr_file = &libc->std_files[2];
}

void darwin_stdio_flush_all(void) {
    darwin_libc *libc = darwin_libc_current();
    for (FILE *file = libc->open_files; file != nullptr; file = extra_of(file)->next) {
        if ((file->_flags & __SWR) != 0) {
            flush_write(file);
        }
    }
}

static short parse_mode(const char *mode, int *open_flags) {
    short flags;
    int oflags;
    switch (mode[0]) {
    case 'r':
        flags = __SRD;
        oflags = O_RDONLY;
        break;
    case 'w':
        flags = __SWR;
        oflags = O_WRONLY | O_CREAT | O_TRUNC;
        break;
    case 'a':
        flags = __SWR;
        oflags = O_WRONLY | O_CREAT | O_APPEND;
        break;
    default:
        errno = EINVAL;
        return 0;
    }
    for (const char *cursor = mode + 1; *cursor != '\0'; ++cursor) {
        switch (*cursor) {
        case '+':
            flags = __SRW;
            oflags = (oflags & ~O_ACCMODE) | O_RDWR;
            break;
        case 'x':
            oflags |= O_EXCL;
            break;
        case 'e':
            oflags |= O_CLOEXEC;
            break;
        default:
            break;
        }
    }
    if (open_flags != nullptr) {
        *open_flags = oflags;
    }
    return flags;
}

FILE *shim_fdopen(int fd, const char *mode) {
    short flags = parse_mode(mode, nullptr);
    if (flags == 0) {
        return nullptr;
    }
    darwin_file *descriptor = darwin_fd_borrow(darwin_process_current(), fd);
    if (descriptor == nullptr) {
        return nullptr;
    }
    darwin_file_put(descriptor);
    FILE *file = file_create(fd, flags);
    if (file != nullptr && mode[0] == 'a') {
        extra_of(file)->append = true;
    }
    return file;
}
DARWIN_SHIM(fdopen)

FILE *shim_fopen(const char *path, const char *mode) {
    int open_flags = 0;
    short flags = parse_mode(mode, &open_flags);
    if (flags == 0) {
        return nullptr;
    }
    int fd = shim_open(path, open_flags, 0666);
    if (fd < 0) {
        return nullptr;
    }
    FILE *file = file_create(fd, flags);
    if (file == nullptr) {
        shim_close(fd);
    }
    return file;
}
DARWIN_SHIM(fopen)

static void file_reset(FILE *file) {
    darwin_file_extra *extra = extra_of(file);
    if (extra->owns_buffer) {
        darwin_free(file->_bf._base);
    }
    extra->owns_buffer = false;
    file->_bf._base = nullptr;
    file->_bf._size = 0;
    file->_p = nullptr;
    file->_r = 0;
    file->_w = 0;
    file->_lbfsize = 0;
}

int shim_fclose(FILE *file) {
    darwin_libc *libc = darwin_libc_current();
    darwin_file_extra *extra = extra_of(file);
    int result = flush_write(file);
    if (extra->cookie_close != nullptr) {
        if (extra->cookie_close(extra->cookie) != 0) {
            result = EOF;
        }
    } else if (extra->cookie_read == nullptr && extra->cookie_write == nullptr && shim_close(file->_file) != 0) {
        result = EOF;
    }
    file_reset(file);
    file->_flags = 0;
    darwin_free(extra->line);
    extra->line = nullptr;
    extra->line_capacity = 0;
    extra->orientation = 0;
    for (FILE **link = &libc->open_files; *link != nullptr; link = &extra_of(*link)->next) {
        if (*link == file) {
            *link = extra->next;
            break;
        }
    }
    if (!extra->is_std) {
        darwin_free(file);
    }
    return result;
}
DARWIN_SHIM(fclose)

FILE *shim_freopen(const char *path, const char *mode, FILE *file) {
    int open_flags = 0;
    short flags = parse_mode(mode, &open_flags);
    if (flags == 0) {
        return nullptr;
    }
    flush_write(file);
    extra_of(file)->orientation = 0;
    if (path == nullptr) {
        file_reset(file);
        file->_flags = flags;
        return file;
    }
    int old = file->_file;
    int fd = shim_open(path, open_flags, 0666);
    if (fd < 0) {
        return nullptr;
    }
    if (old >= 0 && fd != old) {
        shim_dup2(fd, old);
        shim_close(fd);
        fd = old;
    }
    file_reset(file);
    file->_flags = flags;
    file->_file = (short)fd;
    return file;
}
DARWIN_SHIM(freopen)

FILE *shim_funopen(const void *cookie, int (*read_function)(void *, char *, int),
                   int (*write_function)(void *, const char *, int), fpos_t (*seek_function)(void *, fpos_t, int),
                   int (*close_function)(void *)) {
    short flags = read_function != nullptr && write_function != nullptr ? __SRW
                  : read_function != nullptr                          ? __SRD
                                                                      : __SWR;
    FILE *file = file_create(-1, flags);
    if (file == nullptr) {
        return nullptr;
    }
    darwin_file_extra *extra = extra_of(file);
    extra->cookie = (void *)cookie;
    extra->cookie_read = read_function;
    extra->cookie_write = write_function;
    extra->cookie_seek = seek_function;
    extra->cookie_close = close_function;
    file->_cookie = (void *)cookie;
    return file;
}
DARWIN_SHIM(funopen)

FILE *shim_tmpfile(void) {
    char path[] = "/tmp/tmp.XXXXXX";
    int fd = shim_mkstemp(path);
    if (fd < 0) {
        return nullptr;
    }
    shim_unlink(path);
    return shim_fdopen(fd, "w+");
}
DARWIN_SHIM(tmpfile)

// MARK: - Buffering

int shim_fflush(FILE *file) {
    if (file == nullptr) {
        darwin_stdio_flush_all();
        return 0;
    }
    if ((file->_flags & __SWR) == 0) {
        return 0;
    }
    return flush_write(file);
}
DARWIN_SHIM(fflush)

int shim_setvbuf(FILE *file, char *buffer, int mode, size_t size) {
    flush_write(file);
    file_reset(file);
    file->_flags &= ~(__SLBF | __SNBF);
    if (mode == _IONBF) {
        file->_flags |= __SNBF;
        return 0;
    }
    if (mode == _IOLBF) {
        file->_flags |= __SLBF;
    }
    if (buffer != nullptr && size > 0) {
        file->_bf._base = (unsigned char *)buffer;
        file->_bf._size = (int)(size > INT_MAX ? INT_MAX : size);
        file->_p = file->_bf._base;
        file->_lbfsize = mode == _IOLBF ? -file->_bf._size : 0;
    } else if (mode == _IOFBF) {
        // make_buffer would turn a tty into line buffering; allocate eagerly to keep full buffering.
        unsigned char *allocated = darwin_malloc(size == 0 ? STDIO_BUFFER_SIZE : size);
        if (allocated == nullptr) {
            return EOF;
        }
        file->_bf._base = allocated;
        file->_bf._size = (int)(size == 0 ? STDIO_BUFFER_SIZE : size);
        file->_p = allocated;
        extra_of(file)->owns_buffer = true;
    }
    return 0;
}
DARWIN_SHIM(setvbuf)

void shim_setbuf(FILE *file, char *buffer) {
    shim_setvbuf(file, buffer, buffer == nullptr ? _IONBF : _IOFBF, BUFSIZ);
}
DARWIN_SHIM(setbuf)

void shim_setbuffer(FILE *file, char *buffer, int size) {
    shim_setvbuf(file, buffer, buffer == nullptr ? _IONBF : _IOFBF, (size_t)size);
}
DARWIN_SHIM(setbuffer)

int shim_setlinebuf(FILE *file) {
    return shim_setvbuf(file, nullptr, _IOLBF, 0);
}
DARWIN_SHIM(setlinebuf)

int shim_fpurge(FILE *file) {
    if ((file->_flags & __SWR) != 0) {
        file->_p = file->_bf._base;
        update_write_space(file);
    } else {
        file->_r = 0;
        file->_p = file->_bf._base;
    }
    return 0;
}
DARWIN_SHIM(fpurge)

// MARK: - Output

int shim_fputc(int character, FILE *file) {
    return put_char(character, file);
}
DARWIN_SHIM(fputc)

int shim_putc(int character, FILE *file) {
    return put_char(character, file);
}
DARWIN_SHIM(putc)

int shim_putc_unlocked(int character, FILE *file) {
    return put_char(character, file);
}
DARWIN_SHIM(putc_unlocked)

int shim_putchar(int character) {
    return put_char(character, darwin_libc_current()->stdout_file);
}
DARWIN_SHIM(putchar)

int shim_putchar_unlocked(int character) {
    return put_char(character, darwin_libc_current()->stdout_file);
}
DARWIN_SHIM(putchar_unlocked)

size_t shim_fwrite(const void *buffer, size_t size, size_t count, FILE *file) {
    size_t total;
    if (__builtin_mul_overflow(size, count, &total) || total == 0) {
        return 0;
    }
    if (!enter_write(file)) {
        return 0;
    }
    const unsigned char *data = buffer;
    size_t done = 0;
    if ((file->_flags & __SNBF) != 0) {
        if (flush_write(file) != 0 || raw_write(file, data, total) < 0) {
            file->_flags |= __SERR;
            return 0;
        }
        return count;
    }
    while (done < total) {
        size_t space = (size_t)file->_bf._size - (size_t)(file->_p - file->_bf._base);
        if (space == 0) {
            if (flush_write(file) != 0) {
                return done / size;
            }
            continue;
        }
        if (file->_p == file->_bf._base && total - done >= (size_t)file->_bf._size) {
            size_t chunk = (total - done) - (total - done) % (size_t)file->_bf._size;
            if (raw_write(file, data + done, chunk) < 0) {
                file->_flags |= __SERR;
                return done / size;
            }
            done += chunk;
            continue;
        }
        size_t chunk = total - done < space ? total - done : space;
        memcpy(file->_p, data + done, chunk);
        file->_p += chunk;
        done += chunk;
    }
    if ((file->_flags & __SLBF) != 0 && memchr(data, '\n', total) != nullptr) {
        if (flush_write(file) != 0) {
            return 0;
        }
    }
    update_write_space(file);
    return count;
}
DARWIN_SHIM(fwrite)

int shim_fputs(const char *string, FILE *file) {
    size_t length = strlen(string);
    return length == 0 || shim_fwrite(string, 1, length, file) == length ? 0 : EOF;
}
DARWIN_SHIM(fputs)

int shim_puts(const char *string) {
    FILE *file = darwin_libc_current()->stdout_file;
    if (shim_fputs(string, file) == EOF) {
        return EOF;
    }
    return put_char('\n', file) == EOF ? EOF : 1;
}
DARWIN_SHIM(puts)

int shim_vfprintf_l(FILE *file, locale_t locale, const char *format, va_list arguments) {
    char stack[1024];
    va_list copy;
    va_copy(copy, arguments);
    int length = vsnprintf_l(stack, sizeof(stack), locale, format, copy);
    va_end(copy);
    if (length < 0) {
        return -1;
    }
    char *output = stack;
    if ((size_t)length >= sizeof(stack)) {
        output = darwin_malloc((size_t)length + 1);
        if (output == nullptr) {
            return -1;
        }
        vsnprintf_l(output, (size_t)length + 1, locale, format, arguments);
    }
    size_t written = length == 0 ? 0 : shim_fwrite(output, 1, (size_t)length, file);
    if (output != stack) {
        darwin_free(output);
    }
    return length == 0 || written == (size_t)length ? length : -1;
}
DARWIN_SHIM(vfprintf_l)

int shim_vfprintf(FILE *file, const char *format, va_list arguments) {
    return shim_vfprintf_l(file, uselocale(nullptr), format, arguments);
}
DARWIN_SHIM(vfprintf)

int shim_fprintf_l(FILE *file, locale_t locale, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vfprintf_l(file, locale, format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(fprintf_l)

int shim_vprintf_l(locale_t locale, const char *format, va_list arguments) {
    return shim_vfprintf_l(darwin_libc_current()->stdout_file, locale, format, arguments);
}
DARWIN_SHIM(vprintf_l)

int shim_printf_l(locale_t locale, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vprintf_l(locale, format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(printf_l)

int shim_fprintf(FILE *file, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vfprintf(file, format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(fprintf)

int shim_vprintf(const char *format, va_list arguments) {
    return shim_vfprintf(darwin_libc_current()->stdout_file, format, arguments);
}
DARWIN_SHIM(vprintf)

int shim_printf(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vprintf(format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(printf)

int shim_vdprintf_l(int fd, locale_t locale, const char *format, va_list arguments) {
    char stack[1024];
    va_list copy;
    va_copy(copy, arguments);
    int length = vsnprintf_l(stack, sizeof(stack), locale, format, copy);
    va_end(copy);
    if (length < 0) {
        return -1;
    }
    char *output = stack;
    if ((size_t)length >= sizeof(stack)) {
        output = darwin_malloc((size_t)length + 1);
        if (output == nullptr) {
            return -1;
        }
        vsnprintf_l(output, (size_t)length + 1, locale, format, arguments);
    }
    ssize_t written = 0;
    while (written < length) {
        ssize_t result = darwin_fd_write(fd, output + written, (size_t)(length - written));
        if (result <= 0) {
            break;
        }
        written += result;
    }
    if (output != stack) {
        darwin_free(output);
    }
    return written == length ? length : -1;
}
DARWIN_SHIM(vdprintf_l)

int shim_vdprintf(int fd, const char *format, va_list arguments) {
    return shim_vdprintf_l(fd, uselocale(nullptr), format, arguments);
}
DARWIN_SHIM(vdprintf)

int shim_dprintf_l(int fd, locale_t locale, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vdprintf_l(fd, locale, format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(dprintf_l)

int shim_dprintf(int fd, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vdprintf(fd, format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(dprintf)

// MARK: - Input

int shim_fgetc(FILE *file) {
    return get_char(file);
}
DARWIN_SHIM(fgetc)

int shim_getc(FILE *file) {
    return get_char(file);
}
DARWIN_SHIM(getc)

int shim_getc_unlocked(FILE *file) {
    return get_char(file);
}
DARWIN_SHIM(getc_unlocked)

int shim_getchar(void) {
    return get_char(darwin_libc_current()->stdin_file);
}
DARWIN_SHIM(getchar)

int shim_getchar_unlocked(void) {
    return get_char(darwin_libc_current()->stdin_file);
}
DARWIN_SHIM(getchar_unlocked)

int shim_ungetc(int character, FILE *file) {
    if (character == EOF || !enter_read(file)) {
        return EOF;
    }
    file->_flags &= ~__SEOF;
    if (file->_p > file->_bf._base) {
        file->_p--;
    } else if (file->_r < file->_bf._size) {
        memmove(file->_p + 1, file->_p, (size_t)file->_r);
    } else {
        return EOF;
    }
    *file->_p = (unsigned char)character;
    file->_r++;
    return character;
}
DARWIN_SHIM(ungetc)

char *shim_fgets(char *buffer, int size, FILE *file) {
    if (size <= 0) {
        return nullptr;
    }
    int index = 0;
    while (index < size - 1) {
        int character = get_char(file);
        if (character == EOF) {
            break;
        }
        buffer[index++] = (char)character;
        if (character == '\n') {
            break;
        }
    }
    if (index == 0) {
        return nullptr;
    }
    buffer[index] = '\0';
    return buffer;
}
DARWIN_SHIM(fgets)

size_t shim_fread(void *buffer, size_t size, size_t count, FILE *file) {
    size_t total;
    if (__builtin_mul_overflow(size, count, &total) || total == 0) {
        return 0;
    }
    unsigned char *data = buffer;
    size_t done = 0;
    if (!enter_read(file)) {
        return 0;
    }
    while (done < total) {
        if (file->_r > 0) {
            size_t chunk = total - done < (size_t)file->_r ? total - done : (size_t)file->_r;
            memcpy(data + done, file->_p, chunk);
            file->_p += chunk;
            file->_r -= (int)chunk;
            done += chunk;
            continue;
        }
        if (total - done >= (size_t)file->_bf._size && (file->_flags & __SEOF) == 0) {
            ssize_t count_read = raw_read(file, data + done, total - done);
            if (count_read <= 0) {
                file->_flags |= count_read == 0 ? __SEOF : __SERR;
                break;
            }
            done += (size_t)count_read;
            continue;
        }
        if (refill(file) != 0) {
            break;
        }
    }
    return done / size;
}
DARWIN_SHIM(fread)

int shim_getw(FILE *file) {
    int value;
    return shim_fread(&value, sizeof(value), 1, file) == 1 ? value : EOF;
}
DARWIN_SHIM(getw)

int shim_putw(int value, FILE *file) {
    return shim_fwrite(&value, sizeof(value), 1, file) == 1 ? 0 : EOF;
}
DARWIN_SHIM(putw)

ssize_t shim_getdelim(char **line, size_t *capacity, int delimiter, FILE *file) {
    size_t length = 0;
    for (;;) {
        int character = get_char(file);
        if (character == EOF) {
            break;
        }
        if (*line == nullptr || length + 2 > *capacity) {
            size_t grown = *capacity < 128 ? 128 : *capacity * 2;
            char *resized = shim_realloc(*line, grown);
            if (resized == nullptr) {
                return -1;
            }
            *line = resized;
            *capacity = grown;
        }
        (*line)[length++] = (char)character;
        if (character == delimiter) {
            break;
        }
    }
    if (length == 0) {
        return -1;
    }
    (*line)[length] = '\0';
    return (ssize_t)length;
}
DARWIN_SHIM(getdelim)

ssize_t shim_getline(char **line, size_t *capacity, FILE *file) {
    return shim_getdelim(line, capacity, '\n', file);
}
DARWIN_SHIM(getline)

char *shim_fgetln(FILE *file, size_t *length) {
    darwin_file_extra *extra = extra_of(file);
    ssize_t count = shim_getline((char **)&extra->line, &extra->line_capacity, file);
    if (count < 0) {
        return nullptr;
    }
    *length = (size_t)count;
    return extra->line;
}
DARWIN_SHIM(fgetln)

// MARK: - State and positioning

int shim_feof(FILE *file) {
    return (file->_flags & __SEOF) != 0;
}
DARWIN_SHIM(feof)

int shim_ferror(FILE *file) {
    return (file->_flags & __SERR) != 0;
}
DARWIN_SHIM(ferror)

void shim_clearerr(FILE *file) {
    file->_flags &= ~(__SEOF | __SERR);
}
DARWIN_SHIM(clearerr)

int shim_fileno(FILE *file) {
    return file->_file;
}
DARWIN_SHIM(fileno)

void shim_flockfile(FILE *file) {
    (void)file;
}
DARWIN_SHIM(flockfile)

void shim_funlockfile(FILE *file) {
    (void)file;
}
DARWIN_SHIM(funlockfile)

int shim_ftrylockfile(FILE *file) {
    (void)file;
    return 0;
}
DARWIN_SHIM(ftrylockfile)

off_t shim_ftello(FILE *file) {
    darwin_file_extra *extra = extra_of(file);
    off_t position;
    if (extra->cookie_seek != nullptr) {
        position = extra->cookie_seek(extra->cookie, 0, SEEK_CUR);
    } else {
        position = shim_lseek(file->_file, 0, SEEK_CUR);
    }
    if (position < 0) {
        return -1;
    }
    if ((file->_flags & __SWR) != 0 && file->_bf._base != nullptr) {
        position += file->_p - file->_bf._base;
    } else if ((file->_flags & __SRD) != 0) {
        position -= file->_r;
    }
    return position;
}
DARWIN_SHIM(ftello)

long shim_ftell(FILE *file) {
    return (long)shim_ftello(file);
}
DARWIN_SHIM(ftell)

int shim_fseeko(FILE *file, off_t offset, int whence) {
    darwin_file_extra *extra = extra_of(file);
    if ((file->_flags & __SWR) != 0 && flush_write(file) != 0) {
        return -1;
    }
    if (whence == SEEK_CUR && (file->_flags & __SRD) != 0) {
        offset -= file->_r;
    }
    off_t result = extra->cookie_seek != nullptr ? extra->cookie_seek(extra->cookie, offset, whence)
                                                 : shim_lseek(file->_file, offset, whence);
    if (result < 0) {
        return -1;
    }
    file->_r = 0;
    file->_p = file->_bf._base;
    if ((file->_flags & __SWR) != 0) {
        update_write_space(file);
    }
    file->_flags &= ~__SEOF;
    return 0;
}
DARWIN_SHIM(fseeko)

int shim_fseek(FILE *file, long offset, int whence) {
    return shim_fseeko(file, offset, whence);
}
DARWIN_SHIM(fseek)

void shim_rewind(FILE *file) {
    shim_fseeko(file, 0, SEEK_SET);
    shim_clearerr(file);
}
DARWIN_SHIM(rewind)

int shim_fgetpos(FILE *file, fpos_t *position) {
    off_t offset = shim_ftello(file);
    if (offset < 0) {
        return -1;
    }
    *position = offset;
    return 0;
}
DARWIN_SHIM(fgetpos)

int shim_fsetpos(FILE *file, const fpos_t *position) {
    return shim_fseeko(file, *position, SEEK_SET);
}
DARWIN_SHIM(fsetpos)

// MARK: - Scanning

static int scan_read(void *cookie, char *buffer, int size) {
    (void)size;
    int character = get_char(cookie);
    if (character == EOF) {
        return 0;
    }
    buffer[0] = (char)character;
    return 1;
}

// The host scanners read through an unbuffered host stream one character at a time; whatever they pushed back
// afterwards still sits in that stream and goes back to the guest stream.
static FILE *scan_open(FILE *file) {
    FILE *host = funopen(file, scan_read, nullptr, nullptr, nullptr);
    if (host != nullptr) {
        setvbuf(host, nullptr, _IONBF, 0);
    }
    return host;
}

static void scan_close(FILE *host, FILE *file) {
    char pushed[16];
    int count = 0;
    while (host->_r > 0 && count < (int)sizeof(pushed)) {
        pushed[count++] = (char)getc(host);
    }
    while (count > 0) {
        shim_ungetc((unsigned char)pushed[--count], file);
    }
    fclose(host);
}

int shim_vfscanf_l(FILE *file, locale_t locale, const char *format, va_list arguments) {
    FILE *host = scan_open(file);
    if (host == nullptr) {
        return EOF;
    }
    int result = vfscanf_l(host, locale, format, arguments);
    scan_close(host, file);
    return result;
}
DARWIN_SHIM(vfscanf_l)

int shim_vfscanf(FILE *file, const char *format, va_list arguments) {
    return shim_vfscanf_l(file, uselocale(nullptr), format, arguments);
}
DARWIN_SHIM(vfscanf)

int shim_fscanf_l(FILE *file, locale_t locale, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vfscanf_l(file, locale, format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(fscanf_l)

int shim_vscanf_l(locale_t locale, const char *format, va_list arguments) {
    return shim_vfscanf_l(darwin_libc_current()->stdin_file, locale, format, arguments);
}
DARWIN_SHIM(vscanf_l)

int shim_scanf_l(locale_t locale, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vscanf_l(locale, format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(scanf_l)

// MARK: - Wide characters

static wint_t get_wide(FILE *file, locale_t locale) {
    orient(file, 1);
    mbstate_t state = {};
    bool partial = false;
    for (;;) {
        int character = get_char(file);
        if (character == EOF) {
            if (partial) {
                file->_flags |= __SERR;
                errno = EILSEQ;
            }
            return WEOF;
        }
        char byte = (char)character;
        wchar_t wide;
        size_t result = mbrtowc_l(&wide, &byte, 1, &state, locale);
        if (result == (size_t)-1) {
            file->_flags |= __SERR;
            return WEOF;
        }
        if (result != (size_t)-2) {
            return (wint_t)wide;
        }
        partial = true;
    }
}

static wint_t put_wide(wchar_t wide, FILE *file, locale_t locale) {
    orient(file, 1);
    char bytes[MB_LEN_MAX];
    mbstate_t state = {};
    size_t length = wcrtomb_l(bytes, wide, &state, locale);
    if (length == (size_t)-1) {
        file->_flags |= __SERR;
        return WEOF;
    }
    for (size_t index = 0; index < length; ++index) {
        if (put_char((unsigned char)bytes[index], file) == EOF) {
            return WEOF;
        }
    }
    return (wint_t)wide;
}

int shim_fwide(FILE *file, int mode) {
    if (mode != 0) {
        orient(file, mode > 0 ? 1 : -1);
    }
    return extra_of(file)->orientation;
}
DARWIN_SHIM(fwide)

wint_t shim_fgetwc_l(FILE *file, locale_t locale) {
    return get_wide(file, locale);
}
DARWIN_SHIM(fgetwc_l)
DARWIN_SHIM_AS(getwc_l, shim_fgetwc_l)

wint_t shim_fgetwc(FILE *file) {
    return get_wide(file, uselocale(nullptr));
}
DARWIN_SHIM(fgetwc)
DARWIN_SHIM_AS(getwc, shim_fgetwc)

wint_t shim_getwchar_l(locale_t locale) {
    return get_wide(darwin_libc_current()->stdin_file, locale);
}
DARWIN_SHIM(getwchar_l)

wint_t shim_getwchar(void) {
    return get_wide(darwin_libc_current()->stdin_file, uselocale(nullptr));
}
DARWIN_SHIM(getwchar)

wint_t shim_fputwc_l(wchar_t wide, FILE *file, locale_t locale) {
    return put_wide(wide, file, locale);
}
DARWIN_SHIM(fputwc_l)
DARWIN_SHIM_AS(putwc_l, shim_fputwc_l)

wint_t shim_fputwc(wchar_t wide, FILE *file) {
    return put_wide(wide, file, uselocale(nullptr));
}
DARWIN_SHIM(fputwc)
DARWIN_SHIM_AS(putwc, shim_fputwc)

wint_t shim_putwchar_l(wchar_t wide, locale_t locale) {
    return put_wide(wide, darwin_libc_current()->stdout_file, locale);
}
DARWIN_SHIM(putwchar_l)

wint_t shim_putwchar(wchar_t wide) {
    return put_wide(wide, darwin_libc_current()->stdout_file, uselocale(nullptr));
}
DARWIN_SHIM(putwchar)

wint_t shim_ungetwc_l(wint_t wide, FILE *file, locale_t locale) {
    orient(file, 1);
    if (wide == WEOF) {
        return WEOF;
    }
    char bytes[MB_LEN_MAX];
    mbstate_t state = {};
    size_t length = wcrtomb_l(bytes, (wchar_t)wide, &state, locale);
    if (length == (size_t)-1) {
        return WEOF;
    }
    while (length > 0) {
        if (shim_ungetc((unsigned char)bytes[--length], file) == EOF) {
            return WEOF;
        }
    }
    return wide;
}
DARWIN_SHIM(ungetwc_l)

wint_t shim_ungetwc(wint_t wide, FILE *file) {
    return shim_ungetwc_l(wide, file, uselocale(nullptr));
}
DARWIN_SHIM(ungetwc)

wchar_t *shim_fgetws_l(wchar_t *buffer, int size, FILE *file, locale_t locale) {
    if (size <= 0) {
        errno = EINVAL;
        return nullptr;
    }
    int index = 0;
    while (index < size - 1) {
        wint_t wide = get_wide(file, locale);
        if (wide == WEOF) {
            if ((file->_flags & __SERR) != 0) {
                return nullptr;
            }
            break;
        }
        buffer[index++] = (wchar_t)wide;
        if (wide == L'\n') {
            break;
        }
    }
    if (index == 0) {
        return nullptr;
    }
    buffer[index] = L'\0';
    return buffer;
}
DARWIN_SHIM(fgetws_l)

wchar_t *shim_fgetws(wchar_t *buffer, int size, FILE *file) {
    return shim_fgetws_l(buffer, size, file, uselocale(nullptr));
}
DARWIN_SHIM(fgetws)

int shim_fputws_l(const wchar_t *string, FILE *file, locale_t locale) {
    orient(file, 1);
    for (; *string != L'\0'; ++string) {
        if (put_wide(*string, file, locale) == WEOF) {
            return -1;
        }
    }
    return 0;
}
DARWIN_SHIM(fputws_l)

int shim_fputws(const wchar_t *string, FILE *file) {
    return shim_fputws_l(string, file, uselocale(nullptr));
}
DARWIN_SHIM(fputws)

wchar_t *shim_fgetwln_l(FILE *file, size_t *length, locale_t locale) {
    darwin_file_extra *extra = extra_of(file);
    size_t count = 0;
    for (;;) {
        wint_t wide = get_wide(file, locale);
        if (wide == WEOF) {
            if ((file->_flags & __SERR) != 0) {
                return nullptr;
            }
            break;
        }
        if ((count + 1) * sizeof(wchar_t) > extra->line_capacity) {
            size_t capacity = extra->line_capacity < 512 ? 512 : extra->line_capacity * 2;
            void *grown = shim_realloc(extra->line, capacity);
            if (grown == nullptr) {
                return nullptr;
            }
            extra->line = grown;
            extra->line_capacity = capacity;
        }
        ((wchar_t *)extra->line)[count++] = (wchar_t)wide;
        if (wide == L'\n') {
            break;
        }
    }
    if (count == 0) {
        return nullptr;
    }
    *length = count;
    return extra->line;
}
DARWIN_SHIM(fgetwln_l)

wchar_t *shim_fgetwln(FILE *file, size_t *length) {
    return shim_fgetwln_l(file, length, uselocale(nullptr));
}
DARWIN_SHIM(fgetwln)

static int wide_print_write(void *cookie, const char *data, int size) {
    return shim_fwrite(data, 1, (size_t)size, cookie) == (size_t)size ? size : -1;
}

int shim_vfwprintf_l(FILE *file, locale_t locale, const wchar_t *format, va_list arguments) {
    orient(file, 1);
    FILE *host = funopen(file, nullptr, wide_print_write, nullptr, nullptr);
    if (host == nullptr) {
        return -1;
    }
    int result = vfwprintf_l(host, locale, format, arguments);
    if (fclose(host) != 0) {
        file->_flags |= __SERR;
        result = -1;
    }
    return result;
}
DARWIN_SHIM(vfwprintf_l)

int shim_vfwprintf(FILE *file, const wchar_t *format, va_list arguments) {
    return shim_vfwprintf_l(file, uselocale(nullptr), format, arguments);
}
DARWIN_SHIM(vfwprintf)

int shim_fwprintf_l(FILE *file, locale_t locale, const wchar_t *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vfwprintf_l(file, locale, format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(fwprintf_l)

int shim_fwprintf(FILE *file, const wchar_t *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vfwprintf_l(file, uselocale(nullptr), format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(fwprintf)

int shim_vwprintf_l(locale_t locale, const wchar_t *format, va_list arguments) {
    return shim_vfwprintf_l(darwin_libc_current()->stdout_file, locale, format, arguments);
}
DARWIN_SHIM(vwprintf_l)

int shim_vwprintf(const wchar_t *format, va_list arguments) {
    return shim_vfwprintf_l(darwin_libc_current()->stdout_file, uselocale(nullptr), format, arguments);
}
DARWIN_SHIM(vwprintf)

int shim_wprintf_l(locale_t locale, const wchar_t *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vwprintf_l(locale, format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(wprintf_l)

int shim_wprintf(const wchar_t *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vwprintf_l(uselocale(nullptr), format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(wprintf)

int shim_vfwscanf_l(FILE *file, locale_t locale, const wchar_t *format, va_list arguments) {
    orient(file, 1);
    FILE *host = scan_open(file);
    if (host == nullptr) {
        return EOF;
    }
    int result = vfwscanf_l(host, locale, format, arguments);
    scan_close(host, file);
    return result;
}
DARWIN_SHIM(vfwscanf_l)

int shim_vfwscanf(FILE *file, const wchar_t *format, va_list arguments) {
    return shim_vfwscanf_l(file, uselocale(nullptr), format, arguments);
}
DARWIN_SHIM(vfwscanf)

int shim_fwscanf_l(FILE *file, locale_t locale, const wchar_t *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vfwscanf_l(file, locale, format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(fwscanf_l)

int shim_fwscanf(FILE *file, const wchar_t *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vfwscanf_l(file, uselocale(nullptr), format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(fwscanf)

int shim_vwscanf_l(locale_t locale, const wchar_t *format, va_list arguments) {
    return shim_vfwscanf_l(darwin_libc_current()->stdin_file, locale, format, arguments);
}
DARWIN_SHIM(vwscanf_l)

int shim_vwscanf(const wchar_t *format, va_list arguments) {
    return shim_vfwscanf_l(darwin_libc_current()->stdin_file, uselocale(nullptr), format, arguments);
}
DARWIN_SHIM(vwscanf)

int shim_wscanf_l(locale_t locale, const wchar_t *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vwscanf_l(locale, format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(wscanf_l)

int shim_wscanf(const wchar_t *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vwscanf_l(uselocale(nullptr), format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(wscanf)

int shim_fscanf(FILE *file, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vfscanf(file, format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(fscanf)

int shim_vscanf(const char *format, va_list arguments) {
    return shim_vfscanf(darwin_libc_current()->stdin_file, format, arguments);
}
DARWIN_SHIM(vscanf)

int shim_scanf(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = shim_vscanf(format, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(scanf)

// MARK: - Memory streams

typedef struct {
    char **buffer_out;
    size_t *size_out;
    char *buffer;
    size_t length;
    size_t capacity;
    size_t position;
} memory_stream;

static int memory_stream_write(void *cookie, const char *data, int size) {
    memory_stream *stream = cookie;
    size_t end = stream->position + (size_t)size;
    if (end + 1 > stream->capacity) {
        size_t capacity = stream->capacity * 2 > end + 1 ? stream->capacity * 2 : end + 1;
        char *grown = shim_realloc(stream->buffer, capacity);
        if (grown == nullptr) {
            errno = ENOMEM;
            return -1;
        }
        memset(grown + stream->capacity, 0, capacity - stream->capacity);
        stream->buffer = grown;
        stream->capacity = capacity;
    }
    memcpy(stream->buffer + stream->position, data, (size_t)size);
    stream->position = end;
    if (end > stream->length) {
        stream->length = end;
    }
    stream->buffer[stream->length] = '\0';
    *stream->buffer_out = stream->buffer;
    *stream->size_out = stream->position < stream->length ? stream->position : stream->length;
    return size;
}

static fpos_t memory_stream_seek(void *cookie, fpos_t offset, int whence) {
    memory_stream *stream = cookie;
    fpos_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (fpos_t)stream->position : (fpos_t)stream->length;
    if (base + offset < 0) {
        errno = EINVAL;
        return -1;
    }
    stream->position = (size_t)(base + offset);
    *stream->size_out = stream->position < stream->length ? stream->position : stream->length;
    return (fpos_t)stream->position;
}

static int memory_stream_close(void *cookie) {
    darwin_free(cookie);
    return 0;
}

FILE *shim_open_memstream(char **buffer_out, size_t *size_out) {
    memory_stream *stream = darwin_malloc(sizeof(*stream));
    char *buffer = darwin_malloc(64);
    if (stream == nullptr || buffer == nullptr) {
        darwin_free(stream);
        darwin_free(buffer);
        errno = ENOMEM;
        return nullptr;
    }
    memset(buffer, 0, 64);
    *stream = (memory_stream){
        .buffer_out = buffer_out, .size_out = size_out, .buffer = buffer, .capacity = 64};
    *buffer_out = buffer;
    *size_out = 0;
    FILE *file = shim_funopen(stream, nullptr, memory_stream_write, memory_stream_seek, memory_stream_close);
    if (file == nullptr) {
        darwin_free(buffer);
        darwin_free(stream);
    }
    return file;
}
DARWIN_SHIM(open_memstream)

typedef struct {
    wchar_t **buffer_out;
    size_t *size_out;
    wchar_t *buffer;
    size_t length;
    size_t capacity;
    size_t position;
    mbstate_t state;
} wide_memory_stream;

static void wide_memory_stream_publish(wide_memory_stream *stream) {
    *stream->buffer_out = stream->buffer;
    *stream->size_out = stream->position < stream->length ? stream->position : stream->length;
}

static int wide_memory_stream_write(void *cookie, const char *data, int size) {
    wide_memory_stream *stream = cookie;
    for (int index = 0; index < size; ++index) {
        wchar_t wide;
        size_t result = mbrtowc(&wide, data + index, 1, &stream->state);
        if (result == (size_t)-2) {
            continue;
        }
        if (result == (size_t)-1) {
            stream->state = (mbstate_t){};
            return -1;
        }
        if (stream->position + 2 > stream->capacity) {
            size_t capacity = stream->capacity * 2;
            wchar_t *grown = shim_realloc(stream->buffer, capacity * sizeof(wchar_t));
            if (grown == nullptr) {
                return -1;
            }
            stream->buffer = grown;
            stream->capacity = capacity;
        }
        if (stream->position > stream->length) {
            wmemset(stream->buffer + stream->length, L'\0', stream->position - stream->length);
        }
        stream->buffer[stream->position++] = wide;
        if (stream->position > stream->length) {
            stream->length = stream->position;
        }
        stream->buffer[stream->length] = L'\0';
    }
    wide_memory_stream_publish(stream);
    return size;
}

static fpos_t wide_memory_stream_seek(void *cookie, fpos_t offset, int whence) {
    wide_memory_stream *stream = cookie;
    fpos_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (fpos_t)stream->position : (fpos_t)stream->length;
    if (base + offset < 0) {
        errno = EINVAL;
        return -1;
    }
    stream->position = (size_t)(base + offset);
    stream->state = (mbstate_t){};
    wide_memory_stream_publish(stream);
    return (fpos_t)stream->position;
}

FILE *shim_open_wmemstream(wchar_t **buffer_out, size_t *size_out) {
    wide_memory_stream *stream = darwin_malloc(sizeof(*stream));
    wchar_t *buffer = darwin_malloc(64 * sizeof(wchar_t));
    if (stream == nullptr || buffer == nullptr) {
        darwin_free(stream);
        darwin_free(buffer);
        errno = ENOMEM;
        return nullptr;
    }
    buffer[0] = L'\0';
    *stream = (wide_memory_stream){.buffer_out = buffer_out, .size_out = size_out, .buffer = buffer, .capacity = 64};
    wide_memory_stream_publish(stream);
    FILE *file =
        shim_funopen(stream, nullptr, wide_memory_stream_write, wide_memory_stream_seek, memory_stream_close);
    if (file == nullptr) {
        darwin_free(buffer);
        darwin_free(stream);
        return nullptr;
    }
    shim_setvbuf(file, nullptr, _IONBF, 0);
    orient(file, 1);
    return file;
}
DARWIN_SHIM(open_wmemstream)

typedef struct {
    char *buffer;
    bool owned;
    bool binary;
    bool append;
    size_t size;
    size_t length;
    size_t offset;
} fixed_stream;

static int fixed_stream_read(void *cookie, char *data, int size) {
    fixed_stream *stream = cookie;
    size_t count = (size_t)size < stream->length - stream->offset ? (size_t)size : stream->length - stream->offset;
    memcpy(data, stream->buffer + stream->offset, count);
    stream->offset += count;
    return (int)count;
}

static int fixed_stream_write(void *cookie, const char *data, int size) {
    fixed_stream *stream = cookie;
    if (stream->append) {
        stream->offset = stream->length;
    }
    size_t count = (size_t)size < stream->size - stream->offset ? (size_t)size : stream->size - stream->offset;
    if (count == 0) {
        return 0;
    }
    memcpy(stream->buffer + stream->offset, data, count);
    stream->offset += count;
    if (stream->offset > stream->length) {
        stream->length = stream->offset;
    }
    if (!stream->binary && stream->offset < stream->size && stream->buffer[stream->offset - 1] != '\0') {
        stream->buffer[stream->offset] = '\0';
    }
    return (int)count;
}

static fpos_t fixed_stream_seek(void *cookie, fpos_t offset, int whence) {
    fixed_stream *stream = cookie;
    fpos_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (fpos_t)stream->offset : (fpos_t)stream->length;
    if ((whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) || base + offset < 0 ||
        base + offset > (fpos_t)(whence == SEEK_END ? stream->length : stream->size)) {
        errno = EINVAL;
        return -1;
    }
    stream->offset = (size_t)(base + offset);
    return (fpos_t)stream->offset;
}

static int fixed_stream_close(void *cookie) {
    fixed_stream *stream = cookie;
    if (stream->owned) {
        darwin_free(stream->buffer);
    }
    darwin_free(stream);
    return 0;
}

FILE *shim_fmemopen(void *buffer, size_t size, const char *mode) {
    int open_flags = 0;
    short flags = size == 0 ? 0 : parse_mode(mode, &open_flags);
    if (flags == 0 || (buffer == nullptr && flags != __SRW)) {
        errno = EINVAL;
        return nullptr;
    }
    fixed_stream *stream = darwin_malloc(sizeof(*stream));
    if (stream == nullptr) {
        return nullptr;
    }
    *stream = (fixed_stream){
        .buffer = buffer,
        .owned = buffer == nullptr,
        .binary = strchr(mode, 'b') != nullptr,
        .append = mode[0] == 'a',
        .size = size,
    };
    if (stream->owned && (stream->buffer = darwin_malloc(size)) == nullptr) {
        darwin_free(stream);
        return nullptr;
    }
    if (stream->owned || mode[0] == 'w') {
        stream->buffer[0] = '\0';
    }
    switch (mode[0]) {
    case 'a':
        stream->offset = stream->length = strnlen(stream->buffer, size);
        break;
    case 'r':
        stream->length = size;
        break;
    default:
        break;
    }
    FILE *file = shim_funopen(stream, flags == __SWR ? nullptr : fixed_stream_read,
                              flags == __SRD ? nullptr : fixed_stream_write, fixed_stream_seek, fixed_stream_close);
    if (file == nullptr) {
        fixed_stream_close(stream);
        return nullptr;
    }
    shim_setvbuf(file, nullptr, _IONBF, 0);
    return file;
}
DARWIN_SHIM(fmemopen)

// MARK: - Swift

void darwin_stdout_write(const void *bytes, size_t count) {
    shim_fwrite(bytes, 1, count, darwin_libc_current()->stdout_file);
}

// Reads a line of the standard input with its newline into a host buffer that the caller frees.
ssize_t darwin_stdin_read_line(char **line) {
    FILE *file = darwin_libc_current()->stdin_file;
    char *buffer = nullptr;
    size_t length = 0;
    size_t capacity = 0;
    for (int character; (character = get_char(file)) != EOF;) {
        if (length == capacity) {
            capacity = capacity < 128 ? 128 : capacity * 2;
            buffer = realloc(buffer, capacity);
        }
        buffer[length++] = (char)character;
        if (character == '\n') {
            break;
        }
    }
    *line = buffer;
    return (ssize_t)length;
}

extern char darwin_swift_print[];
extern char darwin_swift_debug_print[];
extern char darwin_swift_read_line[];
DARWIN_OVERRIDE("/usr/lib/swift/libswiftCore.dylib", "_$ss5print_9separator10terminatoryypd_S2StF", darwin_swift_print)
DARWIN_OVERRIDE("/usr/lib/swift/libswiftCore.dylib", "_$ss10debugPrint_9separator10terminatoryypd_S2StF",
                darwin_swift_debug_print)
DARWIN_OVERRIDE("/usr/lib/swift/libswiftCore.dylib", "_$ss8readLine16strippingNewlineSSSgSb_tF", darwin_swift_read_line)
