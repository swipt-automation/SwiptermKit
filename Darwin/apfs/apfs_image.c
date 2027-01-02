#include "apfs/apfs_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/param.h>
#include <unistd.h>

// Where a hole is worth its system call.
static const uint64_t k_min_hole_size = 65536;

int apfs_image_read(int fd, void *buf, size_t size, uint64_t offset) {
    size_t done = 0;
    while (done < size) {
        ssize_t n = pread(fd, (uint8_t *)buf + done, size - done, (off_t)(offset + done));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        if (n == 0) {
            memset((uint8_t *)buf + done, 0, size - done);
            break;
        }
        done += (size_t)n;
    }
    return 0;
}

int apfs_image_write(int fd, const void *buf, size_t size, uint64_t offset) {
    size_t done = 0;
    while (done < size) {
        ssize_t n = pwrite(fd, (const uint8_t *)buf + done, size - done, (off_t)(offset + done));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        done += (size_t)n;
    }
    return 0;
}

static int write_zeros(int fd, uint64_t start, uint64_t end) {
    static const uint8_t zeros[APFS_PAGE_SIZE];
    int err = 0;
    while (start < end && err == 0) {
        size_t part = (size_t)MIN(end - start, sizeof(zeros));
        err = apfs_image_write(fd, zeros, part, start);
        start += part;
    }
    return err;
}

int apfs_image_zero(int fd, uint64_t start, uint64_t end, bool may_punch) {
    const uint64_t hole_start = roundup(start, APFS_PAGE_SIZE);
    const uint64_t hole_end = end / APFS_PAGE_SIZE * APFS_PAGE_SIZE;
    if (may_punch && hole_start + k_min_hole_size <= hole_end) {
        fpunchhole_t hole = {.fp_offset = (off_t)hole_start, .fp_length = (off_t)(hole_end - hole_start)};
        if (fcntl(fd, F_PUNCHHOLE, &hole) == 0) {
            int err = write_zeros(fd, start, hole_start);
            return err != 0 ? err : write_zeros(fd, hole_end, end);
        }
    }
    return write_zeros(fd, start, end);
}
