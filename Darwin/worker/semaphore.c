#include "worker/semaphore.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/runtime.h"
#include "shared/allocation.h"
#include "shared/copy.h"
#include "shared/descriptors.h"
#include "shared/lock.h"
#include "shared/wait.h"
#include "worker/shim.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum : uint32_t {
    UL_COMPARE_AND_WAIT_SHARED = 3,
    ULF_NO_ERRNO = 0x1000000,
};

enum : size_t { NAME_SIZE = 31 };

enum : uint64_t { MAGIC = 0x65726f6870616d65 };

typedef struct {
    uint64_t magic;
    _Atomic uint32_t value;
} shared_state;

typedef struct {
    shared_state *shared;
    uint32_t refs;
} semaphore;

static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
static semaphore *semaphores[DARWIN_MAX_FILES];

// MARK: - Mappings

static void release(semaphore *item) {
    os_unfair_lock_lock(&lock);
    bool last = --item->refs == 0;
    os_unfair_lock_unlock(&lock);
    if (last) {
        munmap(item->shared, sizeof(*item->shared));
        process_free(item);
    }
}

static semaphore *map(int fd) {
    struct stat info;
    if (darwin_vfd_is_virtual(fd) || fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size != sizeof(shared_state)) {
        errno = EBADF;
        return nullptr;
    }
    shared_state *shared = mmap(nullptr, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (shared == MAP_FAILED || shared->magic != MAGIC) {
        if (shared != MAP_FAILED) {
            munmap(shared, sizeof(*shared));
        }
        errno = EBADF;
        return nullptr;
    }
    semaphore *item = process_malloc(sizeof(*item));
    if (!item) {
        munmap(shared, sizeof(*shared));
        errno = ENOMEM;
        return nullptr;
    }
    *item = (semaphore){.shared = shared, .refs = 1};
    return item;
}

static void forget(int fd) {
    os_unfair_lock_lock(&lock);
    semaphore *item = semaphores[fd];
    semaphores[fd] = nullptr;
    os_unfair_lock_unlock(&lock);
    if (item) {
        release(item);
    }
}

static semaphore *acquire(int fd) {
    if ((unsigned)fd >= DARWIN_MAX_FILES || !darwin_fd_visible(fd)) {
        errno = EBADF;
        return nullptr;
    }
    os_unfair_lock_lock(&lock);
    semaphore *item = semaphores[fd];
    if (item) {
        ++item->refs;
    }
    os_unfair_lock_unlock(&lock);
    if (item) {
        return item;
    }
    semaphore *mapped = map(fd);
    if (!mapped) {
        return nullptr;
    }
    os_unfair_lock_lock(&lock);
    item = semaphores[fd];
    if (!item) {
        item = semaphores[fd] = mapped;
        mapped = nullptr;
    }
    ++item->refs;
    os_unfair_lock_unlock(&lock);
    if (mapped) {
        release(mapped);
    }
    return item;
}

void semaphores_reset(void) {
    lock = OS_UNFAIR_LOCK_INIT;
    for (int fd = 0; fd < DARWIN_MAX_FILES; ++fd) {
        forget(fd);
    }
}
DARWIN_ENTRY(semaphores_reset)

// MARK: - Names

static int find(const char *name, char path[PATH_MAX]) {
    size_t length = strlen(name);
    if (length >= NAME_SIZE) {
        return ENAMETOOLONG;
    }
    // The name can contain slashes.
    char encoded[2 * NAME_SIZE];
    for (size_t index = 0; index < length; ++index) {
        snprintf(encoded + 2 * index, 3, "%02x", (uint8_t)name[index]);
    }
    encoded[2 * length] = '\0';
    return snprintf(path, PATH_MAX, "%s/semaphores/_%s", darwin_runtime.run_path, encoded) < PATH_MAX ? 0
                                                                                                      : ENAMETOOLONG;
}

// The name appears together with the value.
static int create(const char *path, unsigned value) {
    char temporary[PATH_MAX];
    HOST_CALL(snprintf(temporary, sizeof(temporary), "%s/semaphores", darwin_runtime.run_path));
    int status = HOST_CALL(mkdir(temporary, 0700));
    if (status < 0 && status != -EEXIST) {
        return status;
    }
    static _Atomic unsigned made_count;
    size_t length = strlen(temporary);
    HOST_CALL(snprintf(temporary + length, sizeof(temporary) - length, "/new.%d.%u", (getpid)(), ++made_count));
    int fd = HOST_CALL(open(temporary, O_RDWR | O_CREAT | O_EXCL, 0600));
    if (fd < 0) {
        return fd;
    }
    shared_state initial = {.magic = MAGIC, .value = value};
    ssize_t written = HOST_CALL(pwrite(fd, &initial, sizeof(initial), 0));
    status = written < 0                  ? (int)written
             : written != sizeof(initial) ? -EIO
                                          : HOST_CALL(renamex_np(temporary, path, RENAME_EXCL));
    if (status < 0) {
        HOST_CALL(unlink(temporary));
        HOST_CALL((close)(fd));
        return status;
    }
    return fd;
}

static sem_t *shim_sem_open(const char *name, int flags, ...) {
    unsigned value = 0;
    if (flags & O_CREAT) {
        va_list arguments;
        va_start(arguments, flags);
        (void)va_arg(arguments, int);
        value = va_arg(arguments, unsigned);
        va_end(arguments);
    }
    char path[PATH_MAX], given[DARWIN_PATH_MAX];
    if (!copyin_string(name, given, sizeof(given))) {
        return SEM_FAILED;
    }
    int error = value > SEM_VALUE_MAX ? EINVAL : find(given, path);
    if (error) {
        errno = error;
        return SEM_FAILED;
    }
    bool exclusive = (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL);
    int fd;
    do {
        fd = exclusive ? -ENOENT : HOST_CALL(open(path, O_RDWR));
        if (fd == -ENOENT && (flags & O_CREAT)) {
            fd = create(path, value);
        }
    } while (fd == -EEXIST && !exclusive);
    if (fd < 0) {
        errno = -fd;
        return SEM_FAILED;
    }
    fd = darwin_fd_created(fd);
    if (fd < 0) {
        return SEM_FAILED;
    }
    // The program can have closed the one that had the number without sem_close(3).
    HOST_CALL((forget(fd), 0));
    return (sem_t *)(intptr_t)fd;
}
WORKER_CALL(sem_open)

static int shim_sem_unlink(const char *name) {
    char path[PATH_MAX], given[DARWIN_PATH_MAX];
    if (!copyin_string(name, given, sizeof(given))) {
        return -1;
    }
    int error = find(given, path);
    if (error) {
        errno = error;
        return -1;
    }
    return unlink(path);
}
WORKER_CALL(sem_unlink)

static int shim_sem_close(sem_t *handle) {
    int fd = (int)(intptr_t)handle;
    semaphore *item = acquire(fd);
    if (!item) {
        return -1;
    }
    release(item);
    forget(fd);
    return shim_close(fd);
}
WORKER_CALL(sem_close)

// MARK: - Counting

static int take(sem_t *handle, bool wait) {
    semaphore *item = acquire((int)(intptr_t)handle);
    if (!item) {
        return -1;
    }
    _Atomic uint32_t *count = &item->shared->value;
    int error = 0;
    for (;;) {
        uint32_t value = atomic_load(count);
        while (value && !atomic_compare_exchange_weak(count, &value, value - 1)) {}
        if (value) {
            break;
        }
        if (!wait) {
            error = EAGAIN;
            break;
        }
        intptr_t result = DARWIN_WAIT(SYS_ulock_wait, UL_COMPARE_AND_WAIT_SHARED, count);
        if (result == -1 && errno == EINTR && !wait_disturbed(result)) {
            error = EINTR;
            break;
        }
    }
    release(item);
    if (error) {
        errno = error;
        return -1;
    }
    return 0;
}

static int shim_sem_wait(sem_t *handle) {
    return take(handle, true);
}
WORKER_CALL_CANCELABLE(sem_wait)

static int shim_sem_trywait(sem_t *handle) {
    return take(handle, false);
}
WORKER_CALL(sem_trywait)

static int shim_sem_post(sem_t *handle) {
    semaphore *item = acquire((int)(intptr_t)handle);
    if (!item) {
        return -1;
    }
    atomic_fetch_add(&item->shared->value, 1);
    __ulock_wake(UL_COMPARE_AND_WAIT_SHARED | ULF_NO_ERRNO, &item->shared->value, 0);
    release(item);
    return 0;
}
WORKER_CALL(sem_post)
