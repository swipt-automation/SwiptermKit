#include "runner/filesystem/descriptors.h"
#include "runner/process/procinfo.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "runner/system/sysctl.h"
#include "shared/credentials.h"
#include "shared/hold.h"
#include "shared/identity.h"

#include <errno.h>
#include <limits.h>
#include <mach/machine.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <unistd.h>

enum : uint32_t {
    // XNU allocates OID_AUTO numbers from 100 up; CTL_UNSPEC defines fixed nodes 0..5.
    SYNTHETIC_OID_BASE = 6,
    PROC_TRANSLATED_OID = 99,
    // CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2 | CTLFLAG_PERMANENT (0x00200000).
    KIND_RD = 0x80e00000,
};

enum : uint8_t {
    DENIED_VALUE = 1 << 0,
    DENIED_META = 1 << 1,
};

typedef enum {
    AUTO_OSPRODUCTVERSION,
    AUTO_IOSSUPPORTVERSION,
    AUTO_PAGESIZE,
} auto_key;

typedef enum {
    FALLBACK_META,
    FALLBACK_INT,
    FALLBACK_QUAD,
    FALLBACK_STRING,
    FALLBACK_MAXPROCPERUID,
    FALLBACK_MAXFILES,
    FALLBACK_NCPU,
} fallback_kind;

typedef struct {
    const char *name;
    int mib[CTL_MAXNAME];
    u_int length;
    uint32_t type;
    fallback_kind kind;
    int64_t number;
    const char *string;
    bool synthetic;
    _Atomic uint8_t denied;
} fallback_entry;

static fallback_entry fallbacks[] = {
    [AUTO_OSPRODUCTVERSION] = {.name = "kern.osproductversion", .type = CTLTYPE_STRING},
    [AUTO_IOSSUPPORTVERSION] = {.name = "kern.iossupportversion", .type = CTLTYPE_STRING},
    [AUTO_PAGESIZE] = {.name = "hw.pagesize", .type = CTLTYPE_QUAD},

    {.name = "machdep.cpu.brand_string", .type = CTLTYPE_STRING, .kind = FALLBACK_STRING, .string = "Apple Silicon"},
    {.name = "kern.bootargs", .type = CTLTYPE_STRING, .kind = FALLBACK_STRING, .string = ""},
    {.name = "kern.sysv.semmns", .type = CTLTYPE_INT, .kind = FALLBACK_INT, .number = 87381},
    {.name = "kern.sysv.shmmin", .type = CTLTYPE_QUAD, .kind = FALLBACK_QUAD, .number = 1},
    {.name = "hw.cputype", .type = CTLTYPE_INT, .kind = FALLBACK_INT, .number = CPU_TYPE_ARM64},
    {.name = "hw.cpusubtype", .type = CTLTYPE_INT, .kind = FALLBACK_INT, .number = CPU_SUBTYPE_ARM64_ALL},
    {.name = "hw.cpufamily", .type = CTLTYPE_INT, .kind = FALLBACK_INT, .number = 0},
    {.name = "hw.cpu64bit_capable", .type = CTLTYPE_INT, .kind = FALLBACK_INT, .number = 1},
    {.name = "hw.physicalcpu", .type = CTLTYPE_INT, .kind = FALLBACK_NCPU},
    {.name = "hw.physicalcpu_max", .type = CTLTYPE_INT, .kind = FALLBACK_NCPU},
    {.name = "hw.logicalcpu", .type = CTLTYPE_INT, .kind = FALLBACK_NCPU},
    {.name = "hw.logicalcpu_max", .type = CTLTYPE_INT, .kind = FALLBACK_NCPU},

    {.name = "kern.osrelease", .mib = {CTL_KERN, KERN_OSRELEASE}, .length = 2, .type = CTLTYPE_STRING},
    {.name = "kern.version", .mib = {CTL_KERN, KERN_VERSION}, .length = 2, .type = CTLTYPE_STRING},
    {.name = "kern.maxproc",
     .mib = {CTL_KERN, KERN_MAXPROC},
     .length = 2,
     .type = CTLTYPE_INT,
     .kind = FALLBACK_INT,
     .number = 2048},
    {.name = "kern.maxfiles",
     .mib = {CTL_KERN, KERN_MAXFILES},
     .length = 2,
     .type = CTLTYPE_INT,
     .kind = FALLBACK_MAXFILES},
    {.name = "kern.argmax",
     .mib = {CTL_KERN, KERN_ARGMAX},
     .length = 2,
     .type = CTLTYPE_INT,
     .kind = FALLBACK_INT,
     .number = 1048576},
    {.name = "kern.hostname", .mib = {CTL_KERN, KERN_HOSTNAME}, .length = 2, .type = CTLTYPE_STRING},
    {.name = "kern.posix1version",
     .mib = {CTL_KERN, KERN_POSIX1},
     .length = 2,
     .type = CTLTYPE_INT,
     .kind = FALLBACK_INT,
     .number = 200112},
    {.name = "kern.ngroups",
     .mib = {CTL_KERN, KERN_NGROUPS},
     .length = 2,
     .type = CTLTYPE_INT,
     .kind = FALLBACK_INT,
     .number = DARWIN_NGROUPS},
    {.name = "kern.saved_ids",
     .mib = {CTL_KERN, KERN_SAVED_IDS},
     .length = 2,
     .type = CTLTYPE_INT,
     .kind = FALLBACK_INT,
     .number = 1},
    {.name = "kern.maxfilesperproc", .mib = {CTL_KERN, KERN_MAXFILESPERPROC}, .length = 2, .type = CTLTYPE_INT},
    {.name = "kern.maxprocperuid",
     .mib = {CTL_KERN, KERN_MAXPROCPERUID},
     .length = 2,
     .type = CTLTYPE_INT,
     .kind = FALLBACK_MAXPROCPERUID},
    {.name = "kern.aiomax",
     .mib = {CTL_KERN, KERN_AIOMAX},
     .length = 2,
     .type = CTLTYPE_INT,
     .kind = FALLBACK_INT,
     .number = 1024},
    {.name = "kern.aioprocmax",
     .mib = {CTL_KERN, KERN_AIOPROCMAX},
     .length = 2,
     .type = CTLTYPE_INT,
     .kind = FALLBACK_INT,
     .number = 256},
    {.name = "kern.procname", .mib = {CTL_KERN, KERN_PROCNAME}, .length = 2, .type = CTLTYPE_STRING},
    {.name = "kern.osversion", .mib = {CTL_KERN, KERN_OSVERSION}, .length = 2, .type = CTLTYPE_STRING},
    {.name = "kern.safeboot",
     .mib = {CTL_KERN, KERN_SAFEBOOT},
     .length = 2,
     .type = CTLTYPE_INT,
     .kind = FALLBACK_INT,
     .number = 0},

    {.name = "hw.machine", .mib = {CTL_HW, HW_MACHINE}, .length = 2, .type = CTLTYPE_STRING},
    {.name = "hw.model", .mib = {CTL_HW, HW_MODEL}, .length = 2, .type = CTLTYPE_STRING},
    {.name = "hw.ncpu", .mib = {CTL_HW, HW_NCPU}, .length = 2, .type = CTLTYPE_INT, .kind = FALLBACK_INT, .number = 1},
    {.name = "hw.pagesize_compat", .mib = {CTL_HW, HW_PAGESIZE}, .length = 2, .type = CTLTYPE_INT},
    {.name = "hw.memsize", .mib = {CTL_HW, HW_MEMSIZE}, .length = 2, .type = CTLTYPE_QUAD},
    {.name = "hw.activecpu", .mib = {CTL_HW, HW_AVAILCPU}, .length = 2, .type = CTLTYPE_INT, .kind = FALLBACK_NCPU},
};

static bool synthesize_proc_translated;
static pthread_once_t init_once = PTHREAD_ONCE_INIT;

static void lookup_auto_mibs(void) {
    int next_oid = SYNTHETIC_OID_BASE;
    for (size_t i = 0; i < sizeof(fallbacks) / sizeof(*fallbacks); ++i) {
        if (fallbacks[i].name == nullptr || fallbacks[i].length != 0) {
            continue;
        }
        size_t length = CTL_MAXNAME;
        if (sysctlnametomib(fallbacks[i].name, fallbacks[i].mib, &length) == 0) {
            fallbacks[i].length = (u_int)length;
        } else if (next_oid < (int)PROC_TRANSLATED_OID) {
            fallbacks[i].mib[0] = CTL_UNSPEC;
            fallbacks[i].mib[1] = next_oid++;
            fallbacks[i].length = 2;
            fallbacks[i].synthetic = true;
        }
    }
    int mib[CTL_MAXNAME];
    size_t length = CTL_MAXNAME;
    synthesize_proc_translated = sysctlnametomib("sysctl.proc_translated", mib, &length) != 0;
}

static bool mib_matches(const fallback_entry *entry, const int *name, u_int length) {
    return entry->length != 0 && entry->length == length && memcmp(entry->mib, name, length * sizeof(int)) == 0;
}

static fallback_entry *find_fallback_mib(const int *name, u_int length) {
    for (size_t i = 0; i < sizeof(fallbacks) / sizeof(*fallbacks); ++i) {
        if (mib_matches(&fallbacks[i], name, length)) {
            return &fallbacks[i];
        }
    }
    return nullptr;
}

static fallback_entry *find_fallback_name(const char *name, size_t length) {
    for (size_t i = 0; i < sizeof(fallbacks) / sizeof(*fallbacks); ++i) {
        if (fallbacks[i].name != nullptr && strlen(fallbacks[i].name) == length &&
            memcmp(fallbacks[i].name, name, length) == 0) {
            return &fallbacks[i];
        }
    }
    return nullptr;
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

static int oidfmt_out(darwin_sysctl_request *request, uint32_t type) {
    uint32_t kind = KIND_RD | type;
    const char *format = type == CTLTYPE_QUAD ? "Q" : type == CTLTYPE_STRING ? "A" : "I";
    int error = darwin_sysctl_out(request, &kind, sizeof(kind));
    if (error == 0) {
        error = darwin_sysctl_out(request, format, 2);
    }
    return error;
}

static int fallback_maxprocperuid(void) {
    struct rlimit limit;
    if (getrlimit(RLIMIT_NPROC, &limit) == 0 && limit.rlim_cur > 0 && limit.rlim_cur <= INT_MAX) {
        return (int)limit.rlim_cur;
    }
    return 1392;
}

static int fallback_ncpu(void) {
    int mib[2] = {CTL_HW, HW_NCPU};
    int count = 0;
    size_t size = sizeof(count);
    if (sysctl(mib, 2, &count, &size, nullptr, 0) == 0 && size == sizeof(count) && count > 0) {
        return count;
    }
    return 1;
}

static bool fallback_entry_value(const fallback_entry *entry, darwin_sysctl_request *request, int *error) {
    switch (entry->kind) {
    case FALLBACK_META:
        return false;
    case FALLBACK_INT:
        *error = int_out(request, (int)entry->number);
        return true;
    case FALLBACK_QUAD:
        *error = quad_out(request, entry->number);
        return true;
    case FALLBACK_STRING:
        *error = string_out(request, entry->string);
        return true;
    case FALLBACK_MAXPROCPERUID:
        *error = int_out(request, fallback_maxprocperuid());
        return true;
    case FALLBACK_MAXFILES:
        *error = int_out(request, MAX(darwin_runtime.registry->max_files * 2, 10240));
        return true;
    case FALLBACK_NCPU:
        *error = int_out(request, fallback_ncpu());
        return true;
    }
    return false;
}

static bool meta_entry_out(const fallback_entry *entry, int selector, darwin_sysctl_request *request, int *error) {
    switch (selector) {
    case 1:
        if (entry->name == nullptr) {
            return false;
        }
        *error = darwin_sysctl_out(request, entry->name, strlen(entry->name) + 1);
        return true;
    case 4:
        *error = oidfmt_out(request, entry->type);
        return true;
    case 5: {
        if (entry->name == nullptr) {
            return false;
        }
        const char *dot = strrchr(entry->name, '.');
        const char *leaf = dot != nullptr ? dot + 1 : entry->name;
        *error = darwin_sysctl_out(request, leaf, strlen(leaf) + 1);
        return true;
    }
    default:
        return false;
    }
}

static bool fallback_meta(const int *name, u_int length, darwin_sysctl_request *request, bool cached_only, int *error) {
    if (length < 4 || name[0] != CTL_UNSPEC) {
        return false;
    }
    fallback_entry *entry = find_fallback_mib(name + 2, length - 2);
    if (entry == nullptr) {
        return false;
    }
    if (cached_only && (atomic_load_explicit(&entry->denied, memory_order_relaxed) & DENIED_META) == 0) {
        return false;
    }
    if (!meta_entry_out(entry, name[1], request, error)) {
        return false;
    }
    if (!cached_only) {
        atomic_fetch_or_explicit(&entry->denied, DENIED_META, memory_order_relaxed);
    }
    return true;
}

static bool fallback_name2oid(const int *name, u_int length, darwin_sysctl_request *request, const void *new_value,
                              size_t new_size, bool cached_only, int *error) {
    if (length != 2 || name[0] != CTL_UNSPEC || name[1] != 3 || new_value == nullptr) {
        return false;
    }
    fallback_entry *entry = find_fallback_name(new_value, strnlen(new_value, new_size));
    if (entry == nullptr || entry->length == 0) {
        return false;
    }
    if (cached_only && (atomic_load_explicit(&entry->denied, memory_order_relaxed) & DENIED_META) == 0) {
        return false;
    }
    *error = darwin_sysctl_out(request, entry->mib, entry->length * sizeof(int));
    if (!cached_only) {
        atomic_fetch_or_explicit(&entry->denied, DENIED_META, memory_order_relaxed);
    }
    return true;
}

static bool fallback_value(const int *name, u_int length, darwin_sysctl_request *request, bool cached_only,
                           int *error) {
    fallback_entry *entry = find_fallback_mib(name, length);
    if (entry == nullptr) {
        return false;
    }
    if (cached_only && (atomic_load_explicit(&entry->denied, memory_order_relaxed) & DENIED_VALUE) == 0) {
        return false;
    }
    if (!fallback_entry_value(entry, request, error)) {
        return false;
    }
    if (!cached_only) {
        atomic_fetch_or_explicit(&entry->denied, DENIED_VALUE, memory_order_relaxed);
    }
    return true;
}

static bool override_meta(const int *name, u_int length, darwin_sysctl_request *request, const void *new_value,
                          size_t new_size, int *error) {
    if (length < 2 || name[0] != CTL_UNSPEC) {
        return false;
    }
    if (length == 2 && name[1] == 3 && new_value != nullptr) {
        size_t text_len = strnlen(new_value, new_size);
        if (synthesize_proc_translated && text_len == strlen("sysctl.proc_translated") &&
            memcmp(new_value, "sysctl.proc_translated", text_len) == 0) {
            const int oid[2] = {CTL_UNSPEC, PROC_TRANSLATED_OID};
            *error = darwin_sysctl_out(request, oid, sizeof(oid));
            return true;
        }
        const fallback_entry *entry = find_fallback_name(new_value, text_len);
        if (entry != nullptr && entry->synthetic) {
            *error = darwin_sysctl_out(request, entry->mib, entry->length * sizeof(int));
            return true;
        }
        return false;
    }
    if (synthesize_proc_translated && length == 4 && name[2] == CTL_UNSPEC && name[3] == PROC_TRANSLATED_OID) {
        switch (name[1]) {
        case 1:
            *error = darwin_sysctl_out(request, "sysctl.proc_translated", sizeof("sysctl.proc_translated"));
            return true;
        case 4:
            *error = oidfmt_out(request, CTLTYPE_INT);
            return true;
        case 5:
            *error = darwin_sysctl_out(request, "proc_translated", sizeof("proc_translated"));
            return true;
        }
    }
    if (length >= 4) {
        const fallback_entry *entry = find_fallback_mib(name + 2, length - 2);
        if (entry != nullptr && entry->synthetic) {
            return meta_entry_out(entry, name[1], request, error);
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
            *error = string_out(request, identity->model);
            return true;
        case HW_PAGESIZE:
            *error = int_out(request, DARWIN_PAGE_SIZE);
            return true;
        }
    }
    if (mib_matches(&fallbacks[AUTO_OSPRODUCTVERSION], name, length)) {
        *error = string_out(request, identity->product_version);
        return true;
    }
    if (mib_matches(&fallbacks[AUTO_IOSSUPPORTVERSION], name, length)) {
        *error = string_out(request, identity->ios_support_version);
        return true;
    }
    if (mib_matches(&fallbacks[AUTO_PAGESIZE], name, length)) {
        *error = quad_out(request, DARWIN_PAGE_SIZE);
        return true;
    }
    const fallback_entry *entry = find_fallback_mib(name, length);
    if (entry != nullptr && entry->synthetic) {
        return fallback_entry_value(entry, request, error);
    }
    return false;
}

static int finish_override(const darwin_sysctl_request *request, size_t *old_size, int error) {
    if ((error == 0 || error == ENOMEM) && old_size != nullptr) {
        *old_size = request->old != nullptr && request->index > request->capacity ? request->capacity : request->index;
    }
    return error == 0 ? 0 : shim_fail(error);
}

static int set_hostname(const char *name, size_t size) {
    char *hostname = darwin_runtime.registry->hostname;
    if (darwin_cred_current()->uid != 0) {
        return EPERM;
    }
    if (size >= sizeof(darwin_runtime.registry->hostname)) {
        return EINVAL;
    }
    memcpy(hostname, name, size);
    hostname[size] = '\0';
    return 0;
}

int shim_sysctl(int *name, u_int length, void *old, size_t *old_size, void *new_value, size_t new_size) {
    if (length < 2 || length > CTL_MAXNAME) {
        return shim_fail(EINVAL);
    }
    darwin_once(&init_once, lookup_auto_mibs);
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
        if (new_value != nullptr && error == 0 && length == 2 && name[0] == CTL_KERN && name[1] == KERN_HOSTNAME) {
            error = set_hostname(new_value, new_size);
        } else if (new_value != nullptr) {
            return shim_fail(EPERM);
        }
        return finish_override(&request, old_size, error);
    }
    if (fallback_name2oid(name, length, &request, new_value, new_size, true, &error) ||
        (new_value == nullptr && (fallback_meta(name, length, &request, true, &error) ||
                                  fallback_value(name, length, &request, true, &error)))) {
        return finish_override(&request, old_size, error);
    }
    int saved = errno;
    if (sysctl(name, length, old, old_size, new_value, new_size) == 0) {
        return 0;
    }
    int host_error = errno;
    if ((host_error == EPERM || host_error == EACCES) &&
        (fallback_name2oid(name, length, &request, new_value, new_size, false, &error) ||
         (new_value == nullptr && (fallback_meta(name, length, &request, false, &error) ||
                                   fallback_value(name, length, &request, false, &error))))) {
        if (error == 0) {
            errno = saved;
        }
        return finish_override(&request, old_size, error);
    }
    return shim_fail(host_error);
}
DARWIN_SHIM(sysctl)

static int shim_sysctlnametomib(const char *name, int *mib, size_t *size) {
    int query[2] = {CTL_UNSPEC, 3};
    size_t bytes = *size * sizeof(int);
    int result = shim_sysctl(query, 2, mib, &bytes, (void *)name, strlen(name));
    *size = bytes / sizeof(int);
    return result;
}
DARWIN_SHIM(sysctlnametomib)

static int shim_sysctlbyname(const char *name, void *old, size_t *old_size, void *new_value, size_t new_size) {
    int mib[CTL_MAXNAME];
    size_t length = CTL_MAXNAME;
    int saved = errno;
    if (shim_sysctlnametomib(name, mib, &length) != 0) {
        int host_error = errno;
        if (new_value == nullptr && (host_error == EPERM || host_error == EACCES)) {
            const fallback_entry *entry = find_fallback_name(name, strlen(name));
            if (entry != nullptr) {
                darwin_sysctl_request request = {.old = old_size == nullptr ? nullptr : old,
                                                 .capacity = old_size == nullptr ? 0 : *old_size};
                int error = 0;
                if (fallback_entry_value(entry, &request, &error)) {
                    if (error == 0) {
                        errno = saved;
                    }
                    return finish_override(&request, old_size, error);
                }
            }
        }
        return shim_fail(host_error);
    }
    return shim_sysctl(mib, (u_int)length, old, old_size, new_value, new_size);
}
DARWIN_SHIM(sysctlbyname)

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
