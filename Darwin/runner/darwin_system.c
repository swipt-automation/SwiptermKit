#include "darwin_namespace.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <unistd.h>

// The platform implementation knows whether this process has per-thread
// protection for MAP_JIT. Never change the protections of unrelated mappings.
static pthread_once_t jit_once = PTHREAD_ONCE_INIT;
static void (*jit_protect)(int);
static int (*jit_supported)(void);

static void find_jit_functions(void) {
    jit_protect = dlsym(RTLD_DEFAULT, "pthread_jit_write_protect_np");
    jit_supported = dlsym(RTLD_DEFAULT, "pthread_jit_write_protect_supported_np");
}

static int shim_pthread_jit_write_protect_supported_np(void) {
    pthread_once(&jit_once, find_jit_functions);
    return jit_protect && jit_supported && jit_supported();
}
DARWIN_SHIM(pthread_jit_write_protect_supported_np)

static void shim_pthread_jit_write_protect_np(int enable) {
    if (shim_pthread_jit_write_protect_supported_np()) {
        jit_protect(enable);
    }
}
DARWIN_SHIM(pthread_jit_write_protect_np)

static void shim___clear_cache(void *begin, void *end) {
    if ((uintptr_t)end > (uintptr_t)begin) {
        sys_icache_invalidate(begin, (uintptr_t)end - (uintptr_t)begin);
    }
}
DARWIN_SHIM(__clear_cache)

// OSFifoQueueHead has two opaque pointers and a lock, all zero initially.
// The next pointer is embedded at the caller-supplied offset in each element.
typedef struct {
    void *first;
    void *last;
    os_unfair_lock lock;
} fifo_head;

static void shim_OSAtomicFifoEnqueue(fifo_head *queue, void *element, size_t offset) {
    void *next = nullptr;
    memcpy((char *)element + offset, &next, sizeof(next));
    os_unfair_lock_lock(&queue->lock);
    if (queue->last) {
        memcpy((char *)queue->last + offset, &element, sizeof(element));
    } else {
        queue->first = element;
    }
    queue->last = element;
    os_unfair_lock_unlock(&queue->lock);
}
DARWIN_SHIM(OSAtomicFifoEnqueue)

static void *shim_OSAtomicFifoDequeue(fifo_head *queue, size_t offset) {
    os_unfair_lock_lock(&queue->lock);
    void *element = queue->first;
    if (element) {
        memcpy(&queue->first, (char *)element + offset, sizeof(queue->first));
        if (!queue->first) {
            queue->last = nullptr;
        }
    }
    os_unfair_lock_unlock(&queue->lock);
    return element;
}
DARWIN_SHIM(OSAtomicFifoDequeue)

static void shim_os_unfair_lock_lock_with_flags(os_unfair_lock_t lock, uint32_t flags) {
    void (*lock_with_flags)(os_unfair_lock_t, uint32_t) = dlsym(RTLD_DEFAULT, "os_unfair_lock_lock_with_flags");
    if (lock_with_flags) {
        lock_with_flags(lock, flags);
    } else {
        os_unfair_lock_lock(lock);
    }
}
DARWIN_SHIM(os_unfair_lock_lock_with_flags)

static int shim_dup3(int source, int target, int flags) {
    if (source == target || (flags & ~O_CLOEXEC)) {
        errno = EINVAL;
        return -1;
    }
    if (!darwin_fd_visible(source) || !darwin_fd_visible(target)) {
        return -1;
    }
    pthread_mutex_lock(&darwin_locks.fd);
    int result = dup2(source, target);
    if (result >= 0 && flags && fcntl(target, F_SETFD, FD_CLOEXEC) < 0) {
        int error = errno;
        close(target);
        errno = error;
        result = -1;
    }
    pthread_mutex_unlock(&darwin_locks.fd);
    return result;
}
DARWIN_SHIM(dup3)

static int shim_pipe2(int fds[2], int flags) {
    if (flags & ~(O_CLOEXEC | O_NONBLOCK)) {
        errno = EINVAL;
        return -1;
    }
    int pair[2];
    pthread_mutex_lock(&darwin_locks.fd);
    int result = pipe(pair);
    if (!result) {
        for (unsigned i = 0; i < 2; ++i) {
            if (((flags & O_CLOEXEC) && fcntl(pair[i], F_SETFD, FD_CLOEXEC) < 0) ||
                ((flags & O_NONBLOCK) && fcntl(pair[i], F_SETFL, O_NONBLOCK) < 0)) {
                int error = errno;
                close(pair[0]);
                close(pair[1]);
                errno = error;
                result = -1;
                break;
            }
        }
        if (!result) {
            memcpy(fds, pair, sizeof(pair));
        }
    }
    pthread_mutex_unlock(&darwin_locks.fd);
    return result;
}
DARWIN_SHIM(pipe2)

// The iOS implementation lives outside libSystem.
static int (*query_bootarg_state)(uint64_t *);

static void find_bootarg_query(void) {
    void *handle = dlopen("/usr/lib/libmis.dylib", RTLD_LAZY | RTLD_LOCAL);
    if (handle) {
        query_bootarg_state = dlsym(handle, "amfi_interface_query_bootarg_state");
    }
}

static int shim_amfi_interface_query_bootarg_state(uint64_t *state) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, find_bootarg_query);
    return query_bootarg_state ? query_bootarg_state(state) : ENOENT;
}
DARWIN_SHIM(amfi_interface_query_bootarg_state)
