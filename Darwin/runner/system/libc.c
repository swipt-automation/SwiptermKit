#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/host.h"
#include "runner/shim.h"
#include "runner/system/locale.h"
#include "runner/system/sysctl.h"
#include "shared/allocation.h"
#include "shared/common.h"

#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <limits.h>
#include <locale.h>
#include <os/lock.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <ttyent.h>
#include <unistd.h>
#include <xlocale.h>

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
    void *handle = darwin_host_dlopen("/usr/lib/libmis.dylib", RTLD_LAZY | RTLD_LOCAL);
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

// MARK: - Messages that libc writes to a descriptor by itself

static int shim_vdprintf(int fd, const char *format, va_list arguments) {
    char *text;
    int length = runtime_vasprintf(&text, format, arguments);
    if (length < 0) {
        return -1;
    }
    int written = 0;
    while (written < length) {
        ssize_t count = darwin_fd_write(fd, text + written, (size_t)(length - written));
        if (count < 0) {
            length = -1;
        } else {
            written += (int)count;
        }
    }
    runtime_free(text);
    return length;
}
DARWIN_SHIM(vdprintf)

static int shim_dprintf(int fd, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int length = shim_vdprintf(fd, format, arguments);
    va_end(arguments);
    return length;
}
DARWIN_SHIM(dprintf)

static void write_message(const char *prefix, const char *message) {
    bool prefixed = prefix != nullptr && *prefix != '\0';
    shim_dprintf(STDERR_FILENO, "%s%s%s\n", prefixed ? prefix : "", prefixed ? ": " : "", message);
}

static void shim_perror(const char *prefix) {
    write_message(prefix, strerror(errno));
}
DARWIN_SHIM(perror)

static void shim_psignal(int number, const char *prefix) {
    char unknown[32];
    snprintf(unknown, sizeof(unknown), "Unknown signal: %d", number);
    write_message(prefix, number >= 0 && number < NSIG ? sys_siglist[number] : unknown);
}
DARWIN_SHIM(psignal)

static void shim_psiginfo(const siginfo_t *info, const char *prefix) {
    shim_psignal(info->si_signo, prefix);
}
DARWIN_SHIM(psiginfo)

#ifndef DARWIN_WORKER
[[noreturn]] static void shim___assert_rtn(const char *function, const char *file, int line, const char *expression) {
    if (darwin_vfd_is_virtual(STDERR_FILENO)) {
        if (function == (const char *)-1) {
            fprintf(stderr, "Assertion failed: %s, file %s, line %d.\n", expression, file, line);
        } else {
            fprintf(stderr, "Assertion failed: (%s), function %s, file %s, line %d.\n", expression, function, file,
                    line);
        }
        abort();
    }
    __assert_rtn(function, file, line, expression);
}
DARWIN_SHIM(__assert_rtn)
#endif

#ifndef DARWIN_WORKER
static char *shim_setlocale(int category, const char *locale) {
    darwin_locale_prepare(locale);
    return setlocale(category, locale);
}
DARWIN_SHIM(setlocale)

static locale_t shim_newlocale(int mask, const char *locale, locale_t base) {
    darwin_locale_prepare(locale);
    return newlocale(mask, locale, base);
}
DARWIN_SHIM(newlocale)
#endif

static long shim_sysconf(int name) {
    int mib[2] = {};
    bool yesno = false;
    switch (name) {
    case _SC_ARG_MAX:
        mib[0] = CTL_KERN;
        mib[1] = KERN_ARGMAX;
        break;
    case _SC_NGROUPS_MAX:
        mib[0] = CTL_KERN;
        mib[1] = KERN_NGROUPS;
        break;
    case _SC_VERSION:
        mib[0] = CTL_KERN;
        mib[1] = KERN_POSIX1;
        break;
    case _SC_SAVED_IDS:
        mib[0] = CTL_KERN;
        mib[1] = KERN_SAVED_IDS;
        yesno = true;
        break;
    case _SC_AIO_LISTIO_MAX:
    case _SC_AIO_MAX:
        mib[0] = CTL_KERN;
        mib[1] = KERN_AIOMAX;
        break;
    case _SC_NPROCESSORS_CONF:
        mib[0] = CTL_HW;
        mib[1] = HW_NCPU;
        break;
    case _SC_NPROCESSORS_ONLN:
        mib[0] = CTL_HW;
        mib[1] = HW_AVAILCPU;
        break;
    case _SC_SEM_NSEMS_MAX: {
        int value = 0;
        size_t size = sizeof(value);
        return shim_sysctlbyname("kern.sysv.semmns", &value, &size, nullptr, 0) == 0 ? value : -1;
    }
    case _SC_XOPEN_SHM: {
        int saved = errno;
        int64_t value = 0;
        size_t size = sizeof(value);
        int result = shim_sysctlbyname("kern.sysv.shmmin", &value, &size, nullptr, 0);
        errno = saved;
        return result == 0 ? 1 : -1;
    }
    case _SC_OPEN_MAX:
    case _SC_STREAM_MAX:
        return shim_getdtablesize();
    case _SC_PAGESIZE:
        return DARWIN_PAGE_SIZE;
    case _SC_PHYS_PAGES: {
        uint64_t memory = 0;
        size_t size = sizeof(memory);
        return shim_sysctlbyname("hw.memsize", &memory, &size, nullptr, 0) == 0 ? (long)(memory / DARWIN_PAGE_SIZE)
                                                                                : -1;
    }
    case _SC_TZNAME_MAX:
    case _SC_TTY_NAME_MAX: {
        int saved = errno;
        long value = sysconf(name);
        if (value == -1 && (errno == EPERM || errno == EACCES)) {
            errno = saved;
            return NAME_MAX;
        }
        return value;
    }
    default:
        return sysconf(name);
    }
    int value = 0;
    size_t size = sizeof(value);
    if (shim_sysctl(mib, 2, &value, &size, nullptr, 0) != 0) {
        return -1;
    }
    return yesno && value == 0 ? -1 : value;
}
DARWIN_SHIM(sysconf)
