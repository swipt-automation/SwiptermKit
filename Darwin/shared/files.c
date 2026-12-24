#include "shared/files.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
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
    (close)(fd);
    return error;
}

int darwin_write_all(int fd, const void *bytes, size_t length) {
    const char *cursor = bytes;
    while (length != 0) {
        ssize_t n = (write)(fd, cursor, length);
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

void darwin_close(int fd) {
    int saved = errno;
    close(fd);
    errno = saved;
}
