#include "darwin_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

int darwin_map_file(const char *path, void **data, size_t *size) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return errno;
    }
    struct stat info;
    int error = fstat(fd, &info) == 0 ? 0 : errno;
    if (error == 0) {
        *size = (size_t)info.st_size;
        *data = mmap(nullptr, *size, PROT_READ, MAP_SHARED, fd, 0);
        if (*data == MAP_FAILED) {
            error = errno;
        }
    }
    close(fd);
    return error;
}

int darwin_write_all(int fd, const void *bytes, size_t length) {
    const char *cursor = bytes;
    while (length != 0) {
        ssize_t n = write(fd, cursor, length);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return n == 0 ? EIO : errno;
        }
        cursor += n;
        length -= n;
    }
    return 0;
}

void darwin_set_error(char **error_message, const char *format, ...) {
    if (error_message == nullptr) {
        return;
    }
    va_list arguments;
    va_start(arguments, format);
    free(*error_message);
    if (vasprintf(error_message, format, arguments) < 0) {
        *error_message = nullptr;
    }
    va_end(arguments);
}

void darwin_log(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vdprintf(STDERR_FILENO, format, arguments);
    va_end(arguments);
}

char *darwin_notify_name(darwin_container *container, const char *name) {
    char *prefixed = nullptr;
    const struct timespec *boot = &container->registry->boot_time;
    asprintf(&prefixed, "swipterm.%lld.%ld.%s", (long long)boot->tv_sec, boot->tv_nsec, name);
    return prefixed;
}
