#include "darwin_procinfo.h"

#include <errno.h>
#include <limits.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

enum : int {
    MIB_DEPTH = 3,
};

enum : uint32_t {
    KIND_NODE_RW = 0xc0e00001,
    KIND_NODE_RD = 0x80e00001,
    KIND_NODE_RD_KERN = 0x81e00001,
    KIND_INT = 0x81e00002,
    KIND_INT_MASKED = 0x84e00002,
    KIND_INT_RW = 0xc0e00002,
    KIND_INT_RW_KERN = 0xc1e00002,
    KIND_INT_RD = 0x80e00002,
    KIND_INT_ANYBODY = 0x11e00002,
    KIND_QUAD = 0x81e00004,
    KIND_STRING = 0x81e00003,
    KIND_STRING_MASKED = 0x84e00003,
    KIND_STRING_RW = 0xc0e00003,
    KIND_STRING_RW_KERN = 0xc1e00003,
    KIND_STRING_RD = 0x80e00003,
    KIND_OPAQUE = 0x81e00005,
    KIND_OPAQUE_RD = 0x80e00005,
    KIND_HANDLER = 0x80800001,
    KIND_NAME2OID = 0xd1800002,
};

typedef enum {
    SOURCE_NODE,
    SOURCE_INT,
    SOURCE_QUAD,
    SOURCE_STRING,
    SOURCE_HOST,
    SOURCE_FD_LIMIT,
    SOURCE_BOOTTIME,
    SOURCE_PROC,
    SOURCE_PROCARGS,
    SOURCE_PROCARGS2,
    SOURCE_HOST_NODE,
    SOURCE_META_NAME,
    SOURCE_META_NEXT,
    SOURCE_META_NAME2OID,
    SOURCE_META_OIDFMT,
    SOURCE_META_DESCRIPTION,
} value_source;

typedef enum {
    STRING_OSTYPE,
    STRING_BRAND,
    STRING_BUILD,
    STRING_HOSTNAME,
    STRING_IOS_SUPPORT,
    STRING_KERNEL_RELEASE,
    STRING_KERNEL_VERSION,
    STRING_MACHINE,
    STRING_MODEL,
    STRING_PRODUCT_VERSION,
} string_key;

typedef struct {
    const char *name;
    int mib[MIB_DEPTH];
    uint32_t kind;
    const char *format;
    const char *description;
    value_source source;
    int64_t number;
    string_key key;
} sysctl_entry;

#define NODE(n, k, d, ...) {.name = n, .mib = {__VA_ARGS__}, .kind = k, .format = "N", .description = d}
#define INT(n, k, v, d, ...)                                                                                           \
    {.name = n, .mib = {__VA_ARGS__}, .kind = k, .format = "I", .description = d, .source = SOURCE_INT, .number = v}
#define HOST(n, k, f, d, ...) {.name = n, .mib = {__VA_ARGS__}, .kind = k, .format = f, .description = d, .source = SOURCE_HOST}
#define STRING(n, k, s, d, ...)                                                                                        \
    {.name = n, .mib = {__VA_ARGS__}, .kind = k, .format = "A", .description = d, .source = SOURCE_STRING, .key = s}
#define HOST_NODE(n, d, ...)                                                                                           \
    {.name = n, .mib = {__VA_ARGS__}, .kind = KIND_NODE_RD_KERN, .format = "N", .description = d, .source = SOURCE_HOST_NODE}
#define HANDLER(n, s, ...) {.name = n, .mib = {__VA_ARGS__}, .kind = KIND_HANDLER, .description = "", .source = s}

// Ordered by number, as XNU keeps the children of a node.
static const sysctl_entry entries[] = {
    NODE("sysctl", KIND_NODE_RW, "Sysctl internal magic", CTL_UNSPEC),
    HANDLER("sysctl.name", SOURCE_META_NAME, CTL_UNSPEC, 1),
    HANDLER("sysctl.next", SOURCE_META_NEXT, CTL_UNSPEC, 2),
    {.name = "sysctl.name2oid",
     .mib = {CTL_UNSPEC, 3},
     .kind = KIND_NAME2OID,
     .format = "I",
     .description = "",
     .source = SOURCE_META_NAME2OID},
    HANDLER("sysctl.oidfmt", SOURCE_META_OIDFMT, CTL_UNSPEC, 4),
    HANDLER("sysctl.oiddescr", SOURCE_META_DESCRIPTION, CTL_UNSPEC, 5),
    INT("sysctl.proc_translated", KIND_INT_RD, 0, "proc_translated", CTL_UNSPEC, 100),
    INT("sysctl.proc_native", KIND_INT_RD, 1, "proc_native", CTL_UNSPEC, 101),
    NODE("kern", KIND_NODE_RW, "High kernel, proc, limits &c", CTL_KERN),
    STRING("kern.ostype", KIND_STRING, STRING_OSTYPE, "", CTL_KERN, KERN_OSTYPE),
    STRING("kern.osrelease", KIND_STRING, STRING_KERNEL_RELEASE, "", CTL_KERN, KERN_OSRELEASE),
    // XNU's BSD revision (BSD in sys/param.h).
    INT("kern.osrevision", KIND_INT, 199506, "", CTL_KERN, KERN_OSREV),
    STRING("kern.version", KIND_STRING, STRING_KERNEL_VERSION, "", CTL_KERN, KERN_VERSION),
    HOST("kern.maxproc", KIND_INT_RW, "I", "", CTL_KERN, KERN_MAXPROC),
    HOST("kern.maxfiles", KIND_INT_RW_KERN, "I", "", CTL_KERN, KERN_MAXFILES),
    INT("kern.argmax", KIND_INT, ARG_MAX, "", CTL_KERN, KERN_ARGMAX),
    INT("kern.securelevel", KIND_INT_RW, 0, "", CTL_KERN, KERN_SECURELVL),
    STRING("kern.hostname", KIND_STRING_RW, STRING_HOSTNAME, "", CTL_KERN, KERN_HOSTNAME),
    INT("kern.hostid", KIND_INT_RW_KERN, 0, "", CTL_KERN, KERN_HOSTID),
    HOST("kern.clockrate", KIND_OPAQUE_RD, "S,clockinfo", "", CTL_KERN, KERN_CLOCKRATE),
    NODE("kern.proc", KIND_NODE_RD, "", CTL_KERN, KERN_PROC),
    HANDLER("kern.proc.all", SOURCE_PROC, CTL_KERN, KERN_PROC, KERN_PROC_ALL),
    HANDLER("kern.proc.pid", SOURCE_PROC, CTL_KERN, KERN_PROC, KERN_PROC_PID),
    HANDLER("kern.proc.pgrp", SOURCE_PROC, CTL_KERN, KERN_PROC, KERN_PROC_PGRP),
    HANDLER("kern.proc.tty", SOURCE_PROC, CTL_KERN, KERN_PROC, KERN_PROC_TTY),
    HANDLER("kern.proc.uid", SOURCE_PROC, CTL_KERN, KERN_PROC, KERN_PROC_UID),
    HANDLER("kern.proc.ruid", SOURCE_PROC, CTL_KERN, KERN_PROC, KERN_PROC_RUID),
    HANDLER("kern.proc.lcid", SOURCE_PROC, CTL_KERN, KERN_PROC, KERN_PROC_LCID),
    INT("kern.posix1version", KIND_INT, 200112, "", CTL_KERN, KERN_POSIX1),
    INT("kern.ngroups", KIND_INT, NGROUPS_MAX, "", CTL_KERN, KERN_NGROUPS),
    INT("kern.job_control", KIND_INT, 1, "", CTL_KERN, KERN_JOB_CONTROL),
    INT("kern.saved_ids", KIND_INT, 1, "", CTL_KERN, KERN_SAVED_IDS),
    {.name = "kern.boottime",
     .mib = {CTL_KERN, KERN_BOOTTIME},
     .kind = KIND_OPAQUE,
     .format = "S,timeval",
     .description = "",
     .source = SOURCE_BOOTTIME},
    {.name = "kern.maxfilesperproc",
     .mib = {CTL_KERN, KERN_MAXFILESPERPROC},
     .kind = KIND_INT_RW,
     .format = "I",
     .description = "Maximum files allowed open per process",
     .source = SOURCE_FD_LIMIT},
    HOST("kern.maxprocperuid", KIND_INT_RW, "I", "Maximum processes allowed per userid", CTL_KERN,
         KERN_MAXPROCPERUID),
    HANDLER("kern.procargs", SOURCE_PROCARGS, CTL_KERN, KERN_PROCARGS),
    HANDLER("kern.procargs2", SOURCE_PROCARGS2, CTL_KERN, KERN_PROCARGS2),
    STRING("kern.osversion", KIND_STRING_RW_KERN, STRING_BUILD, "", CTL_KERN, KERN_OSVERSION),
    STRING("kern.osproductversion", KIND_STRING_RW_KERN, STRING_PRODUCT_VERSION,
           "The ProductVersion from SystemVersion.plist", CTL_KERN, 152),
    STRING("kern.iossupportversion", KIND_STRING_RW_KERN, STRING_IOS_SUPPORT,
           "The iOSSupportVersion from SystemVersion.plist", CTL_KERN, 154),
    HOST("kern.hv_vmm_present", KIND_INT_ANYBODY, "I", "running on a vmm", CTL_KERN, 295),
    HOST("kern.secure_kernel", KIND_INT_RD, "I", "", CTL_KERN, 297),
    NODE("vm", KIND_NODE_RW, "Virtual memory", CTL_VM),
    HOST("vm.loadavg", KIND_OPAQUE_RD, "S,loadavg", "", CTL_VM, VM_LOADAVG),
    HOST("vm.swapusage", KIND_OPAQUE_RD, "S,xsw_usage", "", CTL_VM, VM_SWAPUSAGE),
    NODE("hw", KIND_NODE_RW, "hardware", CTL_HW),
    STRING("hw.machine", KIND_STRING_MASKED, STRING_MACHINE, "", CTL_HW, HW_MACHINE),
    STRING("hw.model", KIND_STRING_MASKED, STRING_MODEL, "", CTL_HW, HW_MODEL),
    HOST("hw.ncpu", KIND_INT, "I", "", CTL_HW, HW_NCPU),
    INT("hw.byteorder", KIND_INT, 1234, "", CTL_HW, HW_BYTEORDER),
    HOST("hw.physmem", KIND_INT_MASKED, "IU", "", CTL_HW, HW_PHYSMEM),
    HOST("hw.usermem", KIND_INT_MASKED, "I", "", CTL_HW, HW_USERMEM),
    INT("hw.pagesize_compat", KIND_INT_MASKED, DARWIN_PAGE_SIZE, "", CTL_HW, HW_PAGESIZE),
    HOST("hw.cachelinesize_compat", KIND_INT_MASKED, "I", "", CTL_HW, HW_CACHELINE),
    HOST("hw.l1icachesize_compat", KIND_INT_MASKED, "I", "", CTL_HW, HW_L1ICACHESIZE),
    HOST("hw.l1dcachesize_compat", KIND_INT_MASKED, "I", "", CTL_HW, HW_L1DCACHESIZE),
    HOST("hw.l2cachesize_compat", KIND_INT_MASKED, "I", "", CTL_HW, HW_L2CACHESIZE),
    HOST("hw.tbfrequency_compat", KIND_INT_MASKED, "I", "", CTL_HW, HW_TB_FREQ),
    HOST("hw.memsize", KIND_QUAD, "Q", "", CTL_HW, HW_MEMSIZE),
    HOST("hw.activecpu", KIND_INT, "I", "", CTL_HW, HW_AVAILCPU),
    // XNU registers the nodes of three performance levels whatever the machine has.
    HOST_NODE("hw.perflevel0", "Perf level 0 topology and cache geometry parameters", CTL_HW, 100),
    HOST_NODE("hw.perflevel1", "Perf level 1 topology and cache geometry parameters", CTL_HW, 101),
    HOST_NODE("hw.perflevel2", "Perf level 2 topology and cache geometry parameters", CTL_HW, 102),
    {.name = "hw.optional",
     .mib = {CTL_HW, 103},
     .kind = KIND_NODE_RW,
     .format = "N",
     .description = "optional features",
     .source = SOURCE_HOST_NODE},
    HOST("hw.physicalcpu", KIND_INT, "I", "", CTL_HW, 105),
    HOST("hw.physicalcpu_max", KIND_INT, "I", "", CTL_HW, 106),
    HOST("hw.logicalcpu", KIND_INT, "I", "", CTL_HW, 107),
    HOST("hw.logicalcpu_max", KIND_INT, "I", "", CTL_HW, 108),
    HOST("hw.cputype", KIND_INT, "I", "", CTL_HW, 109),
    HOST("hw.cpusubtype", KIND_INT, "I", "", CTL_HW, 110),
    INT("hw.cpu64bit_capable", KIND_INT, 1, "", CTL_HW, 111),
    HOST("hw.cpufamily", KIND_INT, "I", "", CTL_HW, 112),
    HOST("hw.cpusubfamily", KIND_INT, "I", "", CTL_HW, 113),
    {.name = "hw.pagesize",
     .mib = {CTL_HW, 116},
     .kind = KIND_QUAD,
     .format = "Q",
     .description = "",
     .source = SOURCE_QUAD,
     .number = DARWIN_PAGE_SIZE},
    HOST("hw.cachelinesize", KIND_QUAD, "Q", "", CTL_HW, 124),
    HOST("hw.l1icachesize", KIND_QUAD, "Q", "", CTL_HW, 125),
    HOST("hw.l1dcachesize", KIND_QUAD, "Q", "", CTL_HW, 126),
    HOST("hw.l2cachesize", KIND_QUAD, "Q", "", CTL_HW, 127),
    HOST("hw.tbfrequency", KIND_QUAD, "Q", "", CTL_HW, 129),
    HOST("hw.packages", KIND_INT, "I", "", CTL_HW, 131),
    HOST("hw.nperflevels", KIND_INT, "I", "Number of performance levels supported by this system", CTL_HW, 138),
    NODE("machdep", KIND_NODE_RW, "machine dependent", CTL_MACHDEP),
    NODE("machdep.cpu", KIND_NODE_RW, "CPU info", CTL_MACHDEP, 101),
    HOST("machdep.cpu.cores_per_package", KIND_INT_RD, "I", "CPU cores per package", CTL_MACHDEP, 101, 100),
    HOST("machdep.cpu.core_count", KIND_INT_RD, "I", "Number of enabled cores per package", CTL_MACHDEP, 101, 101),
    HOST("machdep.cpu.logical_per_package", KIND_INT_RD, "I", "CPU logical cpus per package", CTL_MACHDEP, 101,
         102),
    HOST("machdep.cpu.thread_count", KIND_INT_RD, "I", "Number of enabled threads per package", CTL_MACHDEP, 101,
         103),
    STRING("machdep.cpu.brand_string", KIND_STRING_RD, STRING_BRAND, "CPU brand string", CTL_MACHDEP, 101, 104),
};

enum : size_t {
    ENTRY_COUNT = sizeof(entries) / sizeof(entries[0]),
};

// MARK: - Host subtree

static int host_numbers[ENTRY_COUNT];
static pthread_once_t host_numbers_once = PTHREAD_ONCE_INIT;

static void host_numbers_lookup(void) {
    for (size_t index = 0; index < ENTRY_COUNT; ++index) {
        host_numbers[index] = -1;
        if (entries[index].source != SOURCE_HOST_NODE) {
            continue;
        }
        int mib[CTL_MAXNAME];
        size_t length = CTL_MAXNAME;
        if (sysctlnametomib(entries[index].name, mib, &length) == 0 && length == 2 && mib[0] == entries[index].mib[0]) {
            host_numbers[index] = mib[1];
        }
    }
}

static int host_number(const sysctl_entry *entry) {
    pthread_once(&host_numbers_once, host_numbers_lookup);
    return host_numbers[entry - entries];
}

static void host_oid(const sysctl_entry *node, int *host, const int *name, u_int length) {
    memcpy(host, name, length * sizeof(int));
    host[1] = host_number(node);
}

static bool guest_oid(const sysctl_entry *node, int *name, size_t size) {
    if (size < 2 * sizeof(int) || name[0] != node->mib[0] || name[1] != host_number(node)) {
        return false;
    }
    name[1] = node->mib[1];
    return true;
}

static int host_call(int *name, u_int length, darwin_sysctl_request *request) {
    request->index = request->old ? request->capacity : 0;
    return sysctl(name, length, request->old, &request->index, nullptr, 0) == 0 ? 0 : errno;
}

// MARK: - Tree

static size_t entry_depth(const sysctl_entry *entry) {
    const char *name = entry->name;
    size_t depth = 1;
    for (; *name != '\0'; ++name) {
        depth += *name == '.';
    }
    return depth;
}

static bool entry_is_node(const sysctl_entry *entry) {
    return (entry->kind & CTLTYPE) == CTLTYPE_NODE;
}

static bool entry_is_branch(const sysctl_entry *entry) {
    return entry_is_node(entry) && entry->format != nullptr;
}

static const char *entry_component(const sysctl_entry *entry) {
    const char *dot = strrchr(entry->name, '.');
    return dot == nullptr ? entry->name : dot + 1;
}

typedef struct {
    const sysctl_entry *parent;
    size_t index;
} child_cursor;

static const sysctl_entry *child_next(child_cursor *cursor) {
    size_t depth = cursor->parent == nullptr ? 1 : entry_depth(cursor->parent) + 1;
    for (; cursor->index < ENTRY_COUNT; ++cursor->index) {
        const sysctl_entry *entry = &entries[cursor->index];
        if (entry_depth(entry) != depth) {
            continue;
        }
        if (cursor->parent != nullptr &&
            memcmp(entry->mib, cursor->parent->mib, (depth - 1) * sizeof(int)) != 0) {
            continue;
        }
        if (entry->source == SOURCE_HOST_NODE && host_number(entry) < 0) {
            continue;
        }
        cursor->index++;
        return entry;
    }
    return nullptr;
}

static const sysctl_entry *child_numbered(const sysctl_entry *parent, int number) {
    child_cursor cursor = {.parent = parent};
    for (const sysctl_entry *entry = child_next(&cursor); entry != nullptr; entry = child_next(&cursor)) {
        if (entry->mib[parent == nullptr ? 0 : entry_depth(parent)] == number) {
            return entry;
        }
    }
    return nullptr;
}

// MARK: - Lookup

typedef struct {
    const sysctl_entry *entry;
    u_int consumed;
} oid_match;

static int oid_find(const int *name, u_int length, oid_match *match) {
    const sysctl_entry *parent = nullptr;
    for (u_int index = 0; index < length;) {
        const sysctl_entry *entry = child_numbered(parent, name[index]);
        if (entry == nullptr) {
            return ENOENT;
        }
        index++;
        *match = (oid_match){.entry = entry, .consumed = index};
        if (!entry_is_node(entry)) {
            return index == length ? 0 : EISDIR;
        }
        if (!entry->format || index == length || entry->source == SOURCE_HOST_NODE) {
            return 0;
        }
        parent = entry;
    }
    return ENOENT;
}

static const char *entry_string(const sysctl_entry *entry) {
    const darwin_identity *identity = darwin_identity_current();
    switch (entry->key) {
    case STRING_BRAND:
        return identity->cpu_brand;
    case STRING_BUILD:
        return identity->build_version;
    case STRING_HOSTNAME:
        return darwin_runtime.registry->hostname;
    case STRING_IOS_SUPPORT:
        return identity->ios_support_version;
    case STRING_KERNEL_RELEASE:
        return identity->kernel_release;
    case STRING_KERNEL_VERSION:
        return identity->kernel_version;
    case STRING_MACHINE:
        return identity->machine;
    case STRING_MODEL:
        return identity->model;
    case STRING_PRODUCT_VERSION:
        return identity->product_version;
    case STRING_OSTYPE:
        return "Darwin";
    }
}

// MARK: - Meta

static int name_component(darwin_sysctl_request *request, const char *component) {
    int error = request->index != 0 ? darwin_sysctl_out(request, ".", 1) : 0;
    return error != 0 ? error : darwin_sysctl_out(request, component, strlen(component));
}

static int meta_name(const int *name, u_int length, darwin_sysctl_request *request) {
    const sysctl_entry *parent = nullptr;
    bool listing = true;
    for (u_int index = 0; index < length;) {
        const sysctl_entry *entry = listing ? child_numbered(parent, name[index]) : nullptr;
        int error;
        if (entry == nullptr) {
            listing = false;
            char number[16];
            snprintf(number, sizeof(number), "%d", name[index]);
            if ((error = name_component(request, number)) != 0) {
                return error;
            }
            index++;
            continue;
        }
        if ((error = name_component(request, entry_component(entry))) != 0) {
            return error;
        }
        index++;
        if (entry->source == SOURCE_HOST_NODE && index < length) {
            int host[CTL_MAXNAME + 2] = {0, 1};
            host_oid(entry, host + 2, name, length);
            char text[1024];
            size_t size = sizeof(text);
            if (sysctl(host, length + 2, text, &size, nullptr, 0) != 0) {
                return errno;
            }
            const char *rest = text + strlen(entry->name);
            if ((error = darwin_sysctl_out(request, rest, strlen(rest))) != 0) {
                return error;
            }
            break;
        }
        listing = entry_is_branch(entry);
        parent = entry;
    }
    return darwin_sysctl_out(request, "", 1);
}

static u_int host_next(const sysctl_entry *node, const int *name, u_int length, int *next) {
    int query[CTL_MAXNAME + 2] = {CTL_UNSPEC, 2, node->mib[0], host_number(node)};
    if (length) {
        memcpy(query + 4, name, length * sizeof(int));
    }
    size_t size = CTL_MAXNAME * sizeof(int);
    if (sysctl(query, length + 4, next, &size, nullptr, 0) != 0 || !guest_oid(node, next, size)) {
        return 0;
    }
    return (u_int)(size / sizeof(int));
}

static u_int next_oid(const sysctl_entry *parent, const int *name, u_int length, int *next) {
    child_cursor cursor = {.parent = parent};
    for (const sysctl_entry *entry = child_next(&cursor); entry; entry = child_next(&cursor)) {
        u_int depth = (u_int)entry_depth(entry);
        int number = entry->mib[depth - 1];
        if (length && number < name[0]) {
            continue;
        }
        if (length && number > name[0]) {
            length = 0;
        }
        if (!entry_is_branch(entry)) {
            if (length) {
                continue;
            }
            memcpy(next, entry->mib, depth * sizeof(int));
            return depth;
        }
        const int *rest = length ? name + 1 : nullptr;
        u_int rest_length = length ? length - 1 : 0;
        u_int count = entry->source == SOURCE_HOST_NODE ? host_next(entry, rest, rest_length, next)
                                                       : next_oid(entry, rest, rest_length, next);
        if (count) {
            return count;
        }
        length = 0;
    }
    return 0;
}

static int meta_next(const int *name, u_int length, darwin_sysctl_request *request) {
    int next[CTL_MAXNAME];
    u_int count = next_oid(nullptr, name, length, next);
    return count ? darwin_sysctl_out(request, next, count * sizeof(int)) : ENOENT;
}

static int meta_name2oid(void *new_value, size_t new_size, darwin_sysctl_request *request) {
    if (new_size < 1) {
        return ENOENT;
    }
    if (new_size >= MAXPATHLEN) {
        return ENAMETOOLONG;
    }
    char name[MAXPATHLEN];
    memcpy(name, new_value, new_size);
    name[new_size] = '\0';
    size_t length = strlen(name);
    if (length > 0 && name[length - 1] == '.') {
        name[--length] = '\0';
    }
    const sysctl_entry *parent = nullptr;
    char *cursor = name;
    for (;;) {
        char *dot = strchr(cursor, '.');
        if (dot != nullptr) {
            *dot = '\0';
        }
        child_cursor children = {.parent = parent};
        const sysctl_entry *found = nullptr;
        for (const sysctl_entry *entry = child_next(&children); entry != nullptr; entry = child_next(&children)) {
            if (strcmp(entry_component(entry), cursor) == 0) {
                found = entry;
                break;
            }
        }
        if (!found) {
            return ENOENT;
        }
        if (!dot) {
            return darwin_sysctl_out(request, found->mib, entry_depth(found) * sizeof(int));
        }
        if (found->source == SOURCE_HOST_NODE) {
            int host[CTL_MAXNAME];
            size_t size = sizeof(host);
            int query[2] = {0, 3};
            if (sysctl(query, 2, host, &size, new_value, length) != 0) {
                return errno;
            }
            return guest_oid(found, host, size) ? darwin_sysctl_out(request, host, size) : ENOENT;
        }
        if (!entry_is_branch(found)) {
            return ENOENT;
        }
        parent = found;
        cursor = dot + 1;
    }
}

static int meta_describe(const int *name, u_int length, bool format, darwin_sysctl_request *request) {
    oid_match match;
    int error = oid_find(name, length, &match);
    if (error != 0) {
        return error;
    }
    if (match.entry->source == SOURCE_HOST_NODE && match.consumed < length) {
        int host[CTL_MAXNAME + 2] = {0, format ? 4 : 5};
        host_oid(match.entry, host + 2, name, length);
        return host_call(host, length + 2, request);
    }
    if (format) {
        if (match.entry->format == nullptr) {
            return ENOENT;
        }
        error = darwin_sysctl_out(request, &match.entry->kind, sizeof(match.entry->kind));
        if (error == 0) {
            error = darwin_sysctl_out(request, match.entry->format, strlen(match.entry->format) + 1);
        }
        return error;
    }
    return darwin_sysctl_out(request, match.entry->description, strlen(match.entry->description) + 1);
}

// MARK: - Values

// XNU's number and string handlers copy all or nothing.
static int leaf_out(darwin_sysctl_request *request, const void *data, size_t size) {
    if (request->old != nullptr && request->capacity - request->index < size) {
        return ENOMEM;
    }
    return darwin_sysctl_out(request, data, size);
}

static int quad_out(darwin_sysctl_request *request, int64_t value) {
    if (request->old != nullptr && request->capacity == sizeof(int)) {
        if (value < INT_MIN || value > INT_MAX) {
            return ERANGE;
        }
        int narrow = (int)value;
        return leaf_out(request, &narrow, sizeof(narrow));
    }
    return leaf_out(request, &value, sizeof(value));
}

static int sysctl_call(const int *name, u_int length, darwin_sysctl_request *request, void *new_value,
                       size_t new_size) {
    if (length < 2 || length > CTL_MAXNAME) {
        return EINVAL;
    }
    oid_match match;
    int error = oid_find(name, length, &match);
    if (error != 0) {
        return error;
    }
    const sysctl_entry *entry = match.entry;
    const int *rest = name + match.consumed;
    u_int rest_length = length - match.consumed;
    if (new_value && entry->source != SOURCE_META_NAME2OID) {
        return EPERM;
    }
    switch (entry->source) {
    case SOURCE_NODE:
        return ENOENT;
    case SOURCE_HOST_NODE: {
        if (rest_length == 0) {
            return ENOENT;
        }
        int host[CTL_MAXNAME];
        host_oid(entry, host, name, length);
        return host_call(host, length, request);
    }
    case SOURCE_PROC:
        return darwin_sysctl_procs(name[2], rest, rest_length, request);
    case SOURCE_PROCARGS:
    case SOURCE_PROCARGS2:
        return darwin_sysctl_procargs(rest, rest_length, entry->source == SOURCE_PROCARGS2, request);
    case SOURCE_META_NAME:
        return meta_name(rest, rest_length, request);
    case SOURCE_META_NEXT:
        return meta_next(rest, rest_length, request);
    case SOURCE_META_NAME2OID:
        return meta_name2oid(new_value, new_size, request);
    case SOURCE_META_OIDFMT:
        return meta_describe(rest, rest_length, true, request);
    case SOURCE_META_DESCRIPTION:
        return meta_describe(rest, rest_length, false, request);
    case SOURCE_INT: {
        int value = (int)entry->number;
        return leaf_out(request, &value, sizeof(value));
    }
    case SOURCE_QUAD:
        return quad_out(request, entry->number);
    case SOURCE_STRING: {
        const char *string = entry_string(entry);
        return leaf_out(request, string, strlen(string) + 1);
    }
    case SOURCE_BOOTTIME: {
        struct timespec boot = darwin_runtime.registry->boot_time;
        struct timeval value = {.tv_sec = boot.tv_sec, .tv_usec = (int)(boot.tv_nsec / 1000)};
        return leaf_out(request, &value, sizeof(value));
    }
    case SOURCE_FD_LIMIT: {
        int limit = darwin_runtime.registry->max_files;
        return leaf_out(request, &limit, sizeof(limit));
    }
    case SOURCE_HOST: {
        if ((entry->kind & CTLTYPE) == CTLTYPE_QUAD) {
            int64_t value = 0;
            size_t size = sizeof(value);
            if (sysctlbyname(entry->name, &value, &size, nullptr, 0) != 0) {
                return errno;
            }
            return quad_out(request, value);
        }
        char value[256];
        size_t size = sizeof(value);
        if (sysctlbyname(entry->name, value, &size, nullptr, 0) != 0) {
            return errno;
        }
        return leaf_out(request, value, size);
    }
    }
}

// MARK: - Exports

int shim_sysctl(int *name, u_int length, void *old, size_t *old_size, void *new_value, size_t new_size) {
    darwin_sysctl_request request = {.old = old_size == nullptr ? nullptr : old,
                                     .capacity = old_size == nullptr ? 0 : *old_size};
    int error = sysctl_call(name, length, &request, new_value, new_size);
    if ((error == 0 || error == ENOMEM) && old_size != nullptr) {
        *old_size = request.old != nullptr && request.index > request.capacity ? request.capacity : request.index;
    }
    if (error != 0) {
        errno = error;
        return -1;
    }
    return 0;
}
DARWIN_SHIM(sysctl)

int shim_sysctlnametomib(const char *name, int *mib, size_t *size) {
    int query[2] = {0, 3};
    *size *= sizeof(int);
    int result = shim_sysctl(query, 2, mib, size, (void *)name, strlen(name));
    *size /= sizeof(int);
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
