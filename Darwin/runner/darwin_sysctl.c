#include "darwin_procinfo.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <string.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <unistd.h>

enum {
    // XNU allocates OID_AUTO numbers from 100 up; CTL_UNSPEC defines fixed nodes 0..5.
    PROC_TRANSLATED_OID = 99,
    KIND_INT_RD = 0x80e00002,
};

typedef enum {
    AUTO_OSPRODUCTVERSION,
    AUTO_IOSSUPPORTVERSION,
    AUTO_TARGETTYPE,
    AUTO_PAGESIZE,
    AUTO_CPU_BRAND,
    AUTO_COUNT,
} auto_key;

typedef struct {
    int mib[CTL_MAXNAME];
    u_int length;
} host_mib;

static host_mib auto_mibs[AUTO_COUNT];
static bool synthesize_proc_translated;
static pthread_once_t init_once = PTHREAD_ONCE_INIT;

static void lookup_auto_mibs(void) {
    static const char *const names[AUTO_COUNT] = {
        [AUTO_OSPRODUCTVERSION] = "kern.osproductversion",
        [AUTO_IOSSUPPORTVERSION] = "kern.iossupportversion",
        [AUTO_TARGETTYPE] = "hw.targettype",
        [AUTO_PAGESIZE] = "hw.pagesize",
        [AUTO_CPU_BRAND] = "machdep.cpu.brand_string",
    };
    for (size_t i = 0; i < AUTO_COUNT; ++i) {
        size_t length = CTL_MAXNAME;
        if (sysctlnametomib(names[i], auto_mibs[i].mib, &length) == 0) {
            auto_mibs[i].length = (u_int)length;
        }
    }
    int mib[CTL_MAXNAME];
    size_t length = CTL_MAXNAME;
    synthesize_proc_translated = sysctlnametomib("sysctl.proc_translated", mib, &length) != 0;
}

static bool mib_equals(auto_key key, const int *name, u_int length) {
    const host_mib *entry = &auto_mibs[key];
    return entry->length != 0 && entry->length == length && memcmp(entry->mib, name, length * sizeof(int)) == 0;
}

// XNU's number and string handlers copy all or nothing.
static int leaf_out(darwin_sysctl_request *request, const void *data, size_t size) {
    if (request->old != nullptr && request->capacity - request->index < size) {
        return ENOMEM;
    }
    return darwin_sysctl_out(request, data, size);
}

static int int_out(darwin_sysctl_request *request, int value) {
    return leaf_out(request, &value, sizeof(value));
}

static int quad_out(darwin_sysctl_request *request, int64_t value) {
    if (request->old != nullptr && request->capacity == sizeof(int)) {
        if (value < INT_MIN || value > INT_MAX) {
            return ERANGE;
        }
        return int_out(request, (int)value);
    }
    return leaf_out(request, &value, sizeof(value));
}

static int string_out(darwin_sysctl_request *request, const char *value) {
    return leaf_out(request, value, strlen(value) + 1);
}

static bool override_meta(const int *name, u_int length, darwin_sysctl_request *request, const void *new_value,
                          size_t new_size, int *error) {
    if (!synthesize_proc_translated || length < 2 || name[0] != CTL_UNSPEC) {
        return false;
    }
    if (length == 2 && name[1] == 3 && new_value != nullptr) {
        size_t text_len = strnlen(new_value, new_size);
        if (text_len == strlen("sysctl.proc_translated") &&
            memcmp(new_value, "sysctl.proc_translated", text_len) == 0) {
            const int oid[2] = {CTL_UNSPEC, PROC_TRANSLATED_OID};
            *error = darwin_sysctl_out(request, oid, sizeof(oid));
            return true;
        }
        return false;
    }
    if (length == 4 && name[2] == CTL_UNSPEC && name[3] == PROC_TRANSLATED_OID) {
        switch (name[1]) {
        case 1:
            *error = darwin_sysctl_out(request, "sysctl.proc_translated", sizeof("sysctl.proc_translated"));
            return true;
        case 4: {
            uint32_t kind = KIND_INT_RD;
            *error = darwin_sysctl_out(request, &kind, sizeof(kind));
            if (*error == 0) {
                *error = darwin_sysctl_out(request, "I", 2);
            }
            return true;
        }
        case 5:
            *error = darwin_sysctl_out(request, "proc_translated", sizeof("proc_translated"));
            return true;
        }
    }
    return false;
}

static bool override_value(const int *name, u_int length, darwin_sysctl_request *request, int *error) {
    const darwin_identity *identity = darwin_identity_current();
    if (synthesize_proc_translated && length == 2 && name[0] == CTL_UNSPEC && name[1] == PROC_TRANSLATED_OID) {
        *error = int_out(request, 0);
        return true;
    }
    if (length >= 2 && name[0] == CTL_KERN) {
        if (name[1] == KERN_PROC) {
            *error = length == 2 ? ENOENT : darwin_sysctl_procs(name[2], name + 3, length - 3, request);
            return true;
        }
        if (name[1] == KERN_PROCARGS || name[1] == KERN_PROCARGS2) {
            *error = darwin_sysctl_procargs(name + 2, length - 2, name[1] == KERN_PROCARGS2, request);
            return true;
        }
        if (length == 2) {
            switch (name[1]) {
            case KERN_OSRELEASE:
                *error = string_out(request, identity->kernel_release);
                return true;
            case KERN_VERSION:
                *error = string_out(request, identity->kernel_version);
                return true;
            case KERN_HOSTNAME:
                *error = string_out(request, darwin_runtime.registry->hostname);
                return true;
            case KERN_BOOTTIME: {
                struct timespec boot = darwin_runtime.registry->boot_time;
                struct timeval value = {.tv_sec = boot.tv_sec, .tv_usec = (int)(boot.tv_nsec / 1000)};
                *error = leaf_out(request, &value, sizeof(value));
                return true;
            }
            case KERN_MAXFILESPERPROC:
                *error = int_out(request, darwin_runtime.registry->max_files);
                return true;
            case KERN_OSVERSION:
                *error = string_out(request, identity->build_version);
                return true;
            }
        }
    }
    if (length == 2 && name[0] == CTL_HW) {
        switch (name[1]) {
        case HW_MACHINE:
            *error = string_out(request, identity->machine);
            return true;
        case HW_MODEL:
        case HW_PRODUCT:
            *error = string_out(request, identity->model);
            return true;
        case HW_TARGET:
            *error = string_out(request, identity->target);
            return true;
        case HW_PAGESIZE:
            *error = int_out(request, DARWIN_PAGE_SIZE);
            return true;
        }
    }
    if (mib_equals(AUTO_OSPRODUCTVERSION, name, length)) {
        *error = string_out(request, identity->product_version);
        return true;
    }
    if (mib_equals(AUTO_IOSSUPPORTVERSION, name, length)) {
        *error = string_out(request, identity->ios_support_version);
        return true;
    }
    if (mib_equals(AUTO_TARGETTYPE, name, length)) {
        *error = string_out(request, identity->target_type);
        return true;
    }
    if (mib_equals(AUTO_PAGESIZE, name, length)) {
        *error = quad_out(request, DARWIN_PAGE_SIZE);
        return true;
    }
    if (mib_equals(AUTO_CPU_BRAND, name, length)) {
        *error = string_out(request, identity->cpu_brand);
        return true;
    }
    return false;
}

static int finish_override(const darwin_sysctl_request *request, size_t *old_size, int error) {
    if ((error == 0 || error == ENOMEM) && old_size != nullptr) {
        *old_size = request->old != nullptr && request->index > request->capacity ? request->capacity : request->index;
    }
    if (error != 0) {
        errno = error;
        return -1;
    }
    return 0;
}

int shim_sysctl(int *name, u_int length, void *old, size_t *old_size, void *new_value, size_t new_size) {
    if (length < 2 || length > CTL_MAXNAME) {
        errno = EINVAL;
        return -1;
    }
    pthread_once(&init_once, lookup_auto_mibs);
    darwin_sysctl_request request = {.old = old_size == nullptr ? nullptr : old,
                                     .capacity = old_size == nullptr ? 0 : *old_size};
    int error = 0;
    if (override_meta(name, length, &request, new_value, new_size, &error)) {
        return finish_override(&request, old_size, error);
    }
    if (!new_value && length == 2 && name[0] == CTL_KERN && name[1] == KERN_PROCNAME) {
        // XNU truncates p_name to fit any nonempty output buffer, including the NUL.
        char program[2 * MAXCOMLEN + 1];
        size_t size = sizeof(program);
        if (old && request.capacity && request.capacity < size) {
            size = request.capacity;
        }
        strlcpy(program, darwin_proc_name(darwin_guest.path), size);
        return finish_override(&request, old_size, string_out(&request, program));
    }
    if (override_value(name, length, &request, &error)) {
        if (new_value != nullptr) {
            errno = EPERM;
            return -1;
        }
        return finish_override(&request, old_size, error);
    }
    return sysctl(name, length, old, old_size, new_value, new_size);
}
DARWIN_SHIM(sysctl)

int shim_sysctlnametomib(const char *name, int *mib, size_t *size) {
    int query[2] = {CTL_UNSPEC, 3};
    size_t bytes = *size * sizeof(int);
    int result = shim_sysctl(query, 2, mib, &bytes, (void *)name, strlen(name));
    *size = bytes / sizeof(int);
    return result;
}
DARWIN_SHIM(sysctlnametomib)

int shim_sysctlbyname(const char *name, void *old, size_t *old_size, void *new_value, size_t new_size) {
    int mib[CTL_MAXNAME];
    size_t length = CTL_MAXNAME;
    if (shim_sysctlnametomib(name, mib, &length) != 0) {
        return -1;
    }
    return shim_sysctl(mib, (u_int)length, old, old_size, new_value, new_size);
}
DARWIN_SHIM(sysctlbyname)

long shim_sysconf(int name) {
    switch (name) {
    case _SC_OPEN_MAX:
        return shim_getdtablesize();
    case _SC_PHYS_PAGES: {
        uint64_t memory = 0;
        size_t size = sizeof(memory);
        return sysctlbyname("hw.memsize", &memory, &size, nullptr, 0) ? -1 : (long)(memory / DARWIN_PAGE_SIZE);
    }
    default:
        return sysconf(name);
    }
}
DARWIN_SHIM(sysconf)
