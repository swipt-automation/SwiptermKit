#include "runner/shim.h"

#include <dlfcn.h>
#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <os/lock.h>
#include <pthread.h>
#include <string.h>
#include <sys/time.h>
#include <ttyent.h>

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

static struct ttyent *shim_getttynam(const char *name) {
    (void)name;
    return nullptr;
}
DARWIN_SHIM(getttynam)

static void *shim__vprocmgr_detach_from_console(unsigned int flags) {
    (void)flags;
    return nullptr;
}
DARWIN_SHIM(_vprocmgr_detach_from_console)

static int shim_settimeofday(const struct timeval *time, const struct timezone *zone) {
    (void)time;
    (void)zone;
    return shim_fail(EPERM);
}
DARWIN_SHIM(settimeofday)

static char *shim_strchrnul(const char *string, int character) {
    while (*string != '\0' && *string != (char)character) {
        string++;
    }
    return (char *)string;
}
DARWIN_SHIM(strchrnul)
