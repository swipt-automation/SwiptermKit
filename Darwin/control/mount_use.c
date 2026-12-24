#include "control/mount.h"

#include "shared/container.h"
#include "shared/namespace.h"
#include "shared/proc_info.h"

#include <errno.h>
#include <stdlib.h>
#include <sys/param.h>

static int query_error(int size) {
    return size == 0 && errno != 0 ? errno : EIO;
}

// The results of the path queries end with the path.
static int check_path(const darwin_mount *mount, const char *result, int size) {
    if (size < MAXPATHLEN) {
        return query_error(size);
    }
    return path_within(result + size - MAXPATHLEN, mount->host, mount->host_length) ? EBUSY : 0;
}

static int check_directory(const darwin_mount *mount, pid_t pid) {
    char info[4 * MAXPATHLEN];
    int size = proc_pidinfo(pid, XNU_PROC_PIDVNODEPATHINFO, 0, info, sizeof(info));
    return check_path(mount, info, size / 2);
}

static int check_threads(const darwin_mount *mount, pid_t pid) {
    int capacity = 32 * sizeof(uint64_t);
    uint64_t *threads = nullptr;
    int size;
    do {
        capacity *= 2;
        threads = reallocf(threads, (size_t)capacity);
        if (threads == nullptr) {
            return ENOMEM;
        }
        size = proc_pidinfo(pid, XNU_PROC_PIDLISTTHREADS, 0, threads, capacity);
    } while (size == capacity);
    int error = size <= 0 ? query_error(size) : 0;
    for (int i = 0; error == 0 && i < size / (int)sizeof(*threads); ++i) {
        char info[2 * MAXPATHLEN];
        error = check_path(mount, info, proc_pidinfo(pid, XNU_PROC_PIDTHREADPATHINFO, threads[i], info, sizeof(info)));
    }
    free(threads);
    return error;
}

static int check_files(darwin_container *container, const darwin_mount *mount, const darwin_slot *slot, pid_t pid) {
    int capacity = (int)sizeof(darwin_fd_info) * (slot->max_files + DARWIN_RESERVED_FDS + 1);
    darwin_fd_info *files = malloc((size_t)capacity);
    if (files == nullptr) {
        return ENOMEM;
    }
    int size = proc_pidinfo(pid, XNU_PROC_PIDLISTFDS, 0, files, capacity);
    int error = size <= 0 ? query_error(size) : size == capacity ? EOVERFLOW : 0;
    for (int i = 0; error == 0 && i < size / (int)sizeof(*files); ++i) {
        if (files[i].fd < container->registry->max_files && files[i].type == XNU_PROX_FDTYPE_VNODE) {
            char info[2 * MAXPATHLEN];
            error = check_path(mount, info,
                               proc_pidfdinfo(pid, files[i].fd, XNU_PROC_PIDFDVNODEPATHINFO, info, sizeof(info)));
        }
    }
    free(files);
    return error;
}

static int check_regions(const darwin_mount *mount, pid_t pid) {
    union {
        char bytes[2 * MAXPATHLEN];

        // struct proc_regioninfo
        struct {
            uint32_t fields[20];
            uint64_t address;
            uint64_t size;
        } region;
    } info;

    for (uint64_t next = 0;;) {
        int size = proc_pidinfo(pid, XNU_PROC_PIDREGIONPATHINFO, next, &info, sizeof(info));
        // XNU's proc_pidregionpathinfo returns EINVAL at the end of the region list.
        if (size == 0 && next != 0 && errno == EINVAL) {
            return 0;
        }
        int error = check_path(mount, info.bytes, size);
        if (error != 0) {
            return error;
        }
        uint64_t end;
        if (__builtin_add_overflow(info.region.address, info.region.size, &end) || end <= next) {
            return EIO;
        }
        next = end;
    }
}

// The sandbox of an app may keep it from looking into its extensions. What cannot be seen does not count as use there,
// as unmounting would be impossible while any process of the container runs.
static int accept_denial(const darwin_container *container, int error) {
    return container->backend && (error == EPERM || error == EACCES) ? 0 : error;
}

int darwin_mount_check_use(darwin_container *container, const darwin_mount *mount, pid_t *busy) {
    const darwin_slot *slot = nullptr;
    pid_t member;
    while (darwin_member_next(container->registry, &slot, &member)) {
        pid_t pid = darwin_registry_virtual ? (pid_t)slot->unique_id : member;
        int error = accept_denial(container, check_directory(mount, pid));
        if (error == 0) {
            error = accept_denial(container, check_threads(mount, pid));
        }
        if (error == 0) {
            error = accept_denial(container, check_files(container, mount, slot, pid));
        }
        if (error == 0) {
            error = accept_denial(container, check_regions(mount, pid));
        }
        if (error != 0) {
            if (error == EBUSY && busy != nullptr) {
                *busy = member;
            }
            return error;
        }
    }
    return 0;
}
