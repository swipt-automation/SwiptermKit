#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "shared/allocation.h"
#include "shared/descriptors.h"
#include "worker/control.h"
#include "worker/shim.h"
#include "worker/terminal.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern ssize_t __getdirentries64(int, char *, size_t, off_t *);

enum : size_t { BUFFER_SIZE = 32 << 10 };

typedef struct position {
    struct position *next;
    off_t block;
    size_t offset;
} position;

typedef struct _telldir {
    position *first;
    // Where the current block starts.
    off_t block;
} positions;

DIR *guest_fdopendir(int fd) {
    struct stat info;
    if (shim_fstat(fd, &info) != 0) {
        return nullptr;
    }
    if (!S_ISDIR(info.st_mode)) {
        errno = ENOTDIR;
        return nullptr;
    }
    DIR *directory;
    HOST_CALL((directory = runtime_calloc(1, sizeof(*directory) + sizeof(positions))) ? 0 : -1);
    char *buffer = nullptr;
    if (directory) {
        HOST_CALL((buffer = guest_malloc(BUFFER_SIZE)) ? 0 : -1);
    }
    if (!buffer) {
        runtime_free(directory);
        errno = ENOMEM;
        return nullptr;
    }
    if (darwin_vfd_is_virtual(fd)) {
        darwin_vfd_fcntl(fd, F_SETFD, FD_CLOEXEC);
    } else {
        HOST_CALL(fcntl(fd, F_SETFD, FD_CLOEXEC));
    }
    directory->__dd_fd = fd;
    directory->__dd_buf = buffer;
    directory->__dd_len = (int)BUFFER_SIZE;
    directory->__dd_td = (struct _telldir *)(directory + 1);
    return directory;
}

static DIR *shim_fdopendir(int fd) {
    return darwin_fd_visible(fd) ? guest_fdopendir(fd) : nullptr;
}
WORKER_SHIM(fdopendir)

struct dirent *guest_readdir(DIR *directory) {
    for (;;) {
        if ((size_t)directory->__dd_loc >= (size_t)directory->__dd_size) {
            if (directory->__dd_flags & __DTF_ATEND) {
                return nullptr;
            }
            int fd = directory->__dd_fd;
            off_t *base = &directory->__dd_td->block;
            size_t length = (size_t)directory->__dd_len;
            ssize_t size = darwin_vfd_is_virtual(fd)
                               ? darwin_vfd_getdirentries(fd, directory->__dd_buf, length, base)
                               : HOST_CALL(__getdirentries64(fd, directory->__dd_buf, length, base));
            directory->__dd_loc = 0;
            directory->__dd_size = size > 0 ? (typeof(directory->__dd_size))size : 0;
            if (size <= 0) {
                if (size < 0) {
                    errno = (int)-size;
                }
                return nullptr;
            }
        }
        struct dirent *entry = (struct dirent *)(directory->__dd_buf + directory->__dd_loc);
        if (!entry->d_reclen) {
            return nullptr;
        }
        directory->__dd_loc += entry->d_reclen;
        if (entry->d_ino) {
            return entry;
        }
    }
}

static int directory_free(DIR *directory) {
    if (!directory) {
        errno = EINVAL;
        return -1;
    }
    int fd = directory->__dd_fd;
    for (position *item = directory->__dd_td->first; item;) {
        position *next = item->next;
        runtime_free(item);
        item = next;
    }
    HOST_CALL((guest_free(directory->__dd_buf), 0));
    runtime_free(directory);
    return fd;
}

int guest_closedir(DIR *directory) {
    int fd = directory_free(directory);
    return fd < 0 ? -1 : shim_close(fd);
}
WORKER_SHIM_AS(closedir, guest_closedir)
WORKER_SHIM_AS(fdclosedir, directory_free)

static void restart(DIR *directory, off_t block) {
    if (darwin_vfd_is_virtual(directory->__dd_fd)) {
        darwin_vfd_lseek(directory->__dd_fd, block, SEEK_SET);
    } else {
        HOST_CALL(lseek(directory->__dd_fd, block, SEEK_SET));
    }
    directory->__dd_loc = 0;
    if (!(directory->__dd_flags & __DTF_SKIPREAD)) {
        directory->__dd_size = 0;
    }
}

static long shim_telldir(DIR *directory) {
    position *item = runtime_malloc(sizeof(*item));
    if (!item) {
        return -1;
    }
    bool started = directory->__dd_size != 0;
    off_t cur = started
                    ? directory->__dd_td->block
                    : (darwin_vfd_is_virtual(directory->__dd_fd) ? darwin_vfd_lseek(directory->__dd_fd, 0, SEEK_CUR)
                                                                 : HOST_CALL(lseek(directory->__dd_fd, 0, SEEK_CUR)));
    *item = (position){
        .next = directory->__dd_td->first, .block = cur, .offset = started ? (size_t)directory->__dd_loc : 0};
    directory->__dd_td->first = item;
    return (long)item;
}
WORKER_SHIM(telldir)

static void shim_seekdir(DIR *directory, long token) {
    for (const position *item = directory->__dd_td->first; item; item = item->next) {
        if ((long)item == token) {
            restart(directory, item->block);
            while ((size_t)directory->__dd_loc < item->offset &&
                   HOST_CALL((int)(guest_readdir(directory) != nullptr))) {}
            return;
        }
    }
}
WORKER_SHIM(seekdir)

static void shim_rewinddir(DIR *directory) {
    // A list of descriptors is made again.
    directory->__dd_flags &= ~(__DTF_SKIPREAD | __DTF_ATEND);
    restart(directory, 0);
}
WORKER_SHIM(rewinddir)

static int shim_dirfd(DIR *directory) {
    return directory->__dd_fd;
}
WORKER_SHIM(dirfd)
