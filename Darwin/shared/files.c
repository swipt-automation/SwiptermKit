#include "shared/files.h"

#include "shared/gate.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/attr.h>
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
DARWIN_ENTRY(darwin_map_file)

int darwin_host_directory(char path[PATH_MAX]) {
    struct attrlist list = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_FULLPATH};

    struct {
        uint32_t length;
        attrreference_t reference;
        char path[PATH_MAX];
    } attributes;

    if (getattrlist(".", &list, &attributes, sizeof(attributes), 0) != 0) {
        return -1;
    }
    strlcpy(path, (const char *)&attributes.reference + attributes.reference.attr_dataoffset, PATH_MAX);
    return 0;
}
DARWIN_ENTRY(darwin_host_directory)

int darwin_host_lchflags(const char *path, uint32_t flags) {
    struct attrlist list = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_FLAGS};
    return setattrlist(path, &list, &flags, sizeof(flags), FSOPT_NOFOLLOW);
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
DARWIN_ENTRY(darwin_write_all)
