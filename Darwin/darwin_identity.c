#include "darwin_internal.h"
#include "darwin_libc.h"

#include <TargetConditionals.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach/machine.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static darwin_container *current_container(void) {
    return darwin_process_current()->container;
}

// MARK: - Identity

static darwin_identity identity;
static char system_version_plist[1024];
static char system_version_compat_plist[1024];

static void sysctl_string(const char *name, char *out, size_t size) {
    if (sysctlbyname(name, out, &size, nullptr, 0) != 0) {
        out[0] = '\0';
    }
}

// Darwin release numbering of macOS: 11 to 15 are Darwin 20 to 24, 26 is Darwin 25, and from 27 on the numbers
// match.
static int kernel_major(int major) {
    if (major <= 15) {
        return major + 9;
    }
    return major == 26 ? 25 : major;
}

static int plist_write(char *out, size_t size, const char *build, const char *version, const char *ios_support) {
    return snprintf(out, size,
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                    "<plist version=\"1.0\">\n<dict>\n"
                    "\t<key>ProductBuildVersion</key>\n\t<string>%s</string>\n"
                    "\t<key>ProductCopyright</key>\n\t<string>1983-2026 Apple Inc.</string>\n"
                    "\t<key>ProductName</key>\n\t<string>macOS</string>\n"
                    "\t<key>ProductUserVisibleVersion</key>\n\t<string>%s</string>\n"
                    "\t<key>ProductVersion</key>\n\t<string>%s</string>\n"
                    "\t<key>iOSSupportVersion</key>\n\t<string>%s</string>\n"
                    "</dict>\n</plist>\n",
                    build, version, version, ios_support);
}

static ssize_t plist_read(void *context, void *buffer, size_t size, off_t offset) {
    const char *plist = context;
    size_t length = strlen(plist);
    if ((size_t)offset >= length) {
        return 0;
    }
    size_t count = length - (size_t)offset < size ? length - (size_t)offset : size;
    memcpy(buffer, plist + offset, count);
    return (ssize_t)count;
}

static size_t plist_size(void *context) {
    return strlen(context);
}

// The macOS release of the host: iOS 17 and 18 correspond to macOS 14 and 15, and from 26 on the numbers match.
void darwin_identity_global_init(void) {
    char host_version[32];
    char host_build[32];
    char host_kernel[256];
    sysctl_string("kern.osproductversion", host_version, sizeof(host_version));
    sysctl_string("kern.osversion", host_build, sizeof(host_build));
    sysctl_string("kern.version", host_kernel, sizeof(host_kernel));
    int major = 0;
    int minor = 0;
    int patch = 0;
    sscanf(host_version, "%d.%d.%d", &major, &minor, &patch);
#if TARGET_OS_IPHONE
    strlcpy(identity.ios_support_version, host_version, sizeof(identity.ios_support_version));
    if (major <= 18) {
        major -= 3;
    }
#else
    sysctl_string("kern.iossupportversion", identity.ios_support_version, sizeof(identity.ios_support_version));
#endif
    identity.abi_version = (uint32_t)major << 16 | (uint32_t)minor << 8 | (uint32_t)patch;
    // The oldest release with the prebuilt packages that Homebrew installs.
    if (major < 15) {
        major = 15;
        minor = 0;
        patch = 0;
    }
    identity.version = (uint32_t)major << 16 | (uint32_t)minor << 8 | (uint32_t)patch;
    strcpy(identity.product_name, "macOS");
    if (patch != 0) {
        snprintf(identity.product_version, sizeof(identity.product_version), "%d.%d.%d", major, minor, patch);
    } else {
        snprintf(identity.product_version, sizeof(identity.product_version), "%d.%d", major, minor);
    }
    // Builds are numbered by Darwin release and minor version; the build number itself comes from the host.
    const char *number = host_build + strspn(host_build, "0123456789");
    number += *number != '\0';
    snprintf(identity.build_version, sizeof(identity.build_version), "%d%c%s", kernel_major(major), 'A' + minor,
             number);
    snprintf(identity.kernel_release, sizeof(identity.kernel_release), "%d.%d.0", kernel_major(major), minor);
    const char *details = strchr(host_kernel, ':');
    snprintf(identity.kernel_version, sizeof(identity.kernel_version), "Darwin Kernel Version %s%s",
             identity.kernel_release, details == nullptr ? "" : details);
    strcpy(identity.machine, "arm64");
    strcpy(identity.model, "Mac14,2");
    strcpy(identity.cpu_brand, "Apple M2");
    plist_write(system_version_plist, sizeof(system_version_plist), identity.build_version, identity.product_version,
                identity.ios_support_version);
    plist_write(system_version_compat_plist, sizeof(system_version_compat_plist), identity.build_version, "10.16",
                identity.ios_support_version);
    darwin_synthetic_file_register("/System/Library/CoreServices/SystemVersion.plist", plist_read, plist_size,
                                   system_version_plist);
    darwin_synthetic_file_register("/System/Library/CoreServices/SystemVersionCompat.plist", plist_read, plist_size,
                                   system_version_compat_plist);
}

const darwin_identity *darwin_identity_current(void) {
    return &identity;
}

int shim_uname(struct utsname *name) {
    memset(name, 0, sizeof(*name));
    strcpy(name->sysname, "Darwin");
    strlcpy(name->nodename, current_container()->hostname, sizeof(name->nodename));
    strlcpy(name->release, identity.kernel_release, sizeof(name->release));
    strlcpy(name->version, identity.kernel_version, sizeof(name->version));
    strlcpy(name->machine, identity.machine, sizeof(name->machine));
    return 0;
}
DARWIN_SHIM(uname)

int shim_gethostname(char *name, size_t size) {
    const char *hostname = current_container()->hostname;
    if (strlen(hostname) >= size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(name, hostname);
    return 0;
}
DARWIN_SHIM(gethostname)

int shim_sethostname(const char *name, int size) {
    (void)name;
    (void)size;
    errno = EPERM;
    return -1;
}
DARWIN_SHIM(sethostname)

// MARK: - Availability

enum : uint32_t {
    PLATFORM_MACOS_ID = 1,
    PLATFORM_IOS_ID = 2,
    PLATFORM_MACCATALYST_ID = 6,
};

typedef struct {
    uint32_t platform;
    uint32_t version;
} build_version;

static uint32_t ios_version(void) {
    int major = 0;
    int minor = 0;
    int patch = 0;
    sscanf(identity.ios_support_version, "%d.%d.%d", &major, &minor, &patch);
    return (uint32_t)major << 16 | (uint32_t)minor << 8 | (uint32_t)patch;
}

// Availability follows the macOS release whose interfaces the host libraries provide, not the reported one.
bool shim__availability_version_check(uint32_t count, const build_version *versions) {
    for (uint32_t index = 0; index < count; ++index) {
        switch (versions[index].platform) {
        case PLATFORM_MACOS_ID:
            return identity.abi_version >= versions[index].version;
        case PLATFORM_IOS_ID:
        case PLATFORM_MACCATALYST_ID:
            return ios_version() >= versions[index].version;
        default:
            break;
        }
    }
    return true;
}
DARWIN_SHIM(_availability_version_check)

int32_t shim___isPlatformVersionAtLeast(uint32_t platform, uint32_t major, uint32_t minor, uint32_t subminor) {
    build_version version = {.platform = platform, .version = major << 16 | minor << 8 | subminor};
    return shim__availability_version_check(1, &version);
}
DARWIN_SHIM(__isPlatformVersionAtLeast)

int32_t shim___isOSVersionAtLeast(int32_t major, int32_t minor, int32_t subminor) {
    return shim___isPlatformVersionAtLeast(PLATFORM_MACOS_ID, (uint32_t)major, (uint32_t)minor, (uint32_t)subminor);
}
DARWIN_SHIM(__isOSVersionAtLeast)

// MARK: - sysctl

enum : int {
    CPU_COUNT = 8,
    CPU_LEVEL_COUNT = 4,
    MIB_AUTO = 1000,
};

typedef enum {
    VALUE_NODE,
    VALUE_INT,
    VALUE_QUAD,
    VALUE_STRING,
    VALUE_OPAQUE,
    // The process table, selected by the remaining name components.
    VALUE_PROC,
    // A value of the host hardware that guest code executes on.
    VALUE_HOST,
} value_kind;

typedef enum {
    KEY_CONSTANT,
    KEY_BOOTTIME,
    KEY_BRAND,
    KEY_BUILD,
    KEY_CLOCKRATE,
    KEY_HOSTNAME,
    KEY_IOS_SUPPORT,
    KEY_KERNEL_RELEASE,
    KEY_KERNEL_VERSION,
    KEY_LOADAVG,
    KEY_MACHINE,
    KEY_MEMSIZE,
    KEY_MODEL,
    KEY_PRODUCT_VERSION,
    KEY_SWAPUSAGE,
} value_key;

typedef struct {
    const char *name;
    // Fixed numeric name; entries without one get {top, MIB_AUTO + index}.
    int mib[3];
    value_kind kind;
    value_key key;
    int64_t number;
    const char *string;
} sysctl_entry;

// Sorted by name, as sysctl -a lists them.
static const sysctl_entry sysctl_entries[] = {
    {.name = "hw.activecpu", .mib = {CTL_HW}, .kind = VALUE_INT, .number = CPU_COUNT},
    {.name = "hw.availcpu", .mib = {CTL_HW, HW_AVAILCPU}, .kind = VALUE_INT, .number = CPU_COUNT},
    {.name = "hw.byteorder", .mib = {CTL_HW, HW_BYTEORDER}, .kind = VALUE_INT, .number = 1234},
    {.name = "hw.cachelinesize", .mib = {CTL_HW, HW_CACHELINE}, .kind = VALUE_HOST},
    {.name = "hw.cpu64bit_capable", .mib = {CTL_HW}, .kind = VALUE_INT, .number = 1},
    {.name = "hw.cpufamily", .mib = {CTL_HW}, .kind = VALUE_INT, .number = CPUFAMILY_ARM_BLIZZARD_AVALANCHE},
    {.name = "hw.cpusubfamily", .mib = {CTL_HW}, .kind = VALUE_INT, .number = CPUSUBFAMILY_ARM_HG},
    {.name = "hw.cpusubtype", .mib = {CTL_HW}, .kind = VALUE_INT, .number = CPU_SUBTYPE_ARM64E},
    {.name = "hw.cputype", .mib = {CTL_HW}, .kind = VALUE_INT, .number = CPU_TYPE_ARM64},
    {.name = "hw.l1dcachesize", .mib = {CTL_HW, HW_L1DCACHESIZE}, .kind = VALUE_HOST},
    {.name = "hw.l1icachesize", .mib = {CTL_HW, HW_L1ICACHESIZE}, .kind = VALUE_HOST},
    {.name = "hw.l2cachesize", .mib = {CTL_HW, HW_L2CACHESIZE}, .kind = VALUE_HOST},
    {.name = "hw.logicalcpu", .mib = {CTL_HW}, .kind = VALUE_INT, .number = CPU_COUNT},
    {.name = "hw.logicalcpu_max", .mib = {CTL_HW}, .kind = VALUE_INT, .number = CPU_COUNT},
    {.name = "hw.machine", .mib = {CTL_HW, HW_MACHINE}, .kind = VALUE_STRING, .key = KEY_MACHINE},
    {.name = "hw.memsize", .mib = {CTL_HW, HW_MEMSIZE}, .kind = VALUE_QUAD, .key = KEY_MEMSIZE},
    {.name = "hw.model", .mib = {CTL_HW, HW_MODEL}, .kind = VALUE_STRING, .key = KEY_MODEL},
    {.name = "hw.ncpu", .mib = {CTL_HW, HW_NCPU}, .kind = VALUE_INT, .number = CPU_COUNT},
    {.name = "hw.nperflevels", .mib = {CTL_HW}, .kind = VALUE_INT, .number = 2},
    {.name = "hw.optional", .mib = {CTL_HW}, .kind = VALUE_HOST},
    {.name = "hw.packages", .mib = {CTL_HW}, .kind = VALUE_INT, .number = 1},
    {.name = "hw.pagesize", .mib = {CTL_HW, HW_PAGESIZE}, .kind = VALUE_QUAD, .number = DARWIN_PAGE_SIZE},
    {.name = "hw.perflevel0.logicalcpu", .mib = {CTL_HW}, .kind = VALUE_INT, .number = CPU_LEVEL_COUNT},
    {.name = "hw.perflevel0.logicalcpu_max", .mib = {CTL_HW}, .kind = VALUE_INT, .number = CPU_LEVEL_COUNT},
    {.name = "hw.perflevel0.name", .mib = {CTL_HW}, .kind = VALUE_STRING, .string = "Performance"},
    {.name = "hw.perflevel0.physicalcpu", .mib = {CTL_HW}, .kind = VALUE_INT, .number = CPU_LEVEL_COUNT},
    {.name = "hw.perflevel0.physicalcpu_max", .mib = {CTL_HW}, .kind = VALUE_INT, .number = CPU_LEVEL_COUNT},
    {.name = "hw.perflevel1.logicalcpu", .mib = {CTL_HW}, .kind = VALUE_INT, .number = CPU_LEVEL_COUNT},
    {.name = "hw.perflevel1.logicalcpu_max", .mib = {CTL_HW}, .kind = VALUE_INT, .number = CPU_LEVEL_COUNT},
    {.name = "hw.perflevel1.name", .mib = {CTL_HW}, .kind = VALUE_STRING, .string = "Efficiency"},
    {.name = "hw.perflevel1.physicalcpu", .mib = {CTL_HW}, .kind = VALUE_INT, .number = CPU_LEVEL_COUNT},
    {.name = "hw.perflevel1.physicalcpu_max", .mib = {CTL_HW}, .kind = VALUE_INT, .number = CPU_LEVEL_COUNT},
    {.name = "hw.physicalcpu", .mib = {CTL_HW}, .kind = VALUE_INT, .number = CPU_COUNT},
    {.name = "hw.physicalcpu_max", .mib = {CTL_HW}, .kind = VALUE_INT, .number = CPU_COUNT},
    {.name = "hw.physmem", .mib = {CTL_HW, HW_PHYSMEM}, .kind = VALUE_QUAD, .key = KEY_MEMSIZE},
    {.name = "hw.tbfrequency", .mib = {CTL_HW, HW_TB_FREQ}, .kind = VALUE_HOST},
    {.name = "hw.usermem", .mib = {CTL_HW, HW_USERMEM}, .kind = VALUE_QUAD, .key = KEY_MEMSIZE},
    {.name = "kern.argmax", .mib = {CTL_KERN, KERN_ARGMAX}, .kind = VALUE_INT, .number = 1048576},
    {.name = "kern.boottime", .mib = {CTL_KERN, KERN_BOOTTIME}, .kind = VALUE_OPAQUE, .key = KEY_BOOTTIME},
    {.name = "kern.clockrate", .mib = {CTL_KERN, KERN_CLOCKRATE}, .kind = VALUE_OPAQUE, .key = KEY_CLOCKRATE},
    {.name = "kern.hostid", .mib = {CTL_KERN, KERN_HOSTID}, .kind = VALUE_INT, .number = 0},
    {.name = "kern.hostname", .mib = {CTL_KERN, KERN_HOSTNAME}, .kind = VALUE_STRING, .key = KEY_HOSTNAME},
    {.name = "kern.hv_vmm_present", .mib = {CTL_KERN}, .kind = VALUE_INT, .number = 0},
    {.name = "kern.iossupportversion", .mib = {CTL_KERN}, .kind = VALUE_STRING, .key = KEY_IOS_SUPPORT},
    {.name = "kern.job_control", .mib = {CTL_KERN, KERN_JOB_CONTROL}, .kind = VALUE_INT, .number = 1},
    {.name = "kern.maxfiles", .mib = {CTL_KERN, KERN_MAXFILES}, .kind = VALUE_INT, .number = 184320},
    {.name = "kern.maxfilesperproc",
     .mib = {CTL_KERN, KERN_MAXFILESPERPROC},
     .kind = VALUE_INT,
     .number = DARWIN_MAX_FDS},
    {.name = "kern.maxproc", .mib = {CTL_KERN, KERN_MAXPROC}, .kind = VALUE_INT, .number = 6000},
    {.name = "kern.maxprocperuid", .mib = {CTL_KERN, KERN_MAXPROCPERUID}, .kind = VALUE_INT, .number = 4000},
    {.name = "kern.ngroups", .mib = {CTL_KERN, KERN_NGROUPS}, .kind = VALUE_INT, .number = NGROUPS_MAX},
    {.name = "kern.osproductversion", .mib = {CTL_KERN}, .kind = VALUE_STRING, .key = KEY_PRODUCT_VERSION},
    {.name = "kern.osrelease", .mib = {CTL_KERN, KERN_OSRELEASE}, .kind = VALUE_STRING, .key = KEY_KERNEL_RELEASE},
    {.name = "kern.osrevision", .mib = {CTL_KERN, KERN_OSREV}, .kind = VALUE_INT, .number = 199506},
    {.name = "kern.ostype", .mib = {CTL_KERN, KERN_OSTYPE}, .kind = VALUE_STRING, .string = "Darwin"},
    {.name = "kern.osversion", .mib = {CTL_KERN, KERN_OSVERSION}, .kind = VALUE_STRING, .key = KEY_BUILD},
    {.name = "kern.posix1version", .mib = {CTL_KERN, KERN_POSIX1}, .kind = VALUE_INT, .number = 200112},
    {.name = "kern.proc", .mib = {CTL_KERN, KERN_PROC}, .kind = VALUE_NODE},
    {.name = "kern.proc.all", .mib = {CTL_KERN, KERN_PROC, KERN_PROC_ALL}, .kind = VALUE_PROC},
    {.name = "kern.proc.pgrp", .mib = {CTL_KERN, KERN_PROC, KERN_PROC_PGRP}, .kind = VALUE_PROC},
    {.name = "kern.proc.pid", .mib = {CTL_KERN, KERN_PROC, KERN_PROC_PID}, .kind = VALUE_PROC},
    {.name = "kern.proc.ruid", .mib = {CTL_KERN, KERN_PROC, KERN_PROC_RUID}, .kind = VALUE_PROC},
    {.name = "kern.proc.session", .mib = {CTL_KERN, KERN_PROC, KERN_PROC_SESSION}, .kind = VALUE_PROC},
    {.name = "kern.proc.tty", .mib = {CTL_KERN, KERN_PROC, KERN_PROC_TTY}, .kind = VALUE_PROC},
    {.name = "kern.proc.uid", .mib = {CTL_KERN, KERN_PROC, KERN_PROC_UID}, .kind = VALUE_PROC},
    {.name = "kern.saved_ids", .mib = {CTL_KERN, KERN_SAVED_IDS}, .kind = VALUE_INT, .number = 1},
    {.name = "kern.secure_kernel", .mib = {CTL_KERN}, .kind = VALUE_INT, .number = 0},
    {.name = "kern.securelevel", .mib = {CTL_KERN, KERN_SECURELVL}, .kind = VALUE_INT, .number = 0},
    {.name = "kern.version", .mib = {CTL_KERN, KERN_VERSION}, .kind = VALUE_STRING, .key = KEY_KERNEL_VERSION},
    {.name = "machdep.cpu.brand_string", .mib = {CTL_MACHDEP}, .kind = VALUE_STRING, .key = KEY_BRAND},
    {.name = "machdep.cpu.core_count", .mib = {CTL_MACHDEP}, .kind = VALUE_INT, .number = CPU_COUNT},
    {.name = "machdep.cpu.cores_per_package", .mib = {CTL_MACHDEP}, .kind = VALUE_INT, .number = CPU_COUNT},
    {.name = "machdep.cpu.logical_per_package", .mib = {CTL_MACHDEP}, .kind = VALUE_INT, .number = CPU_COUNT},
    {.name = "machdep.cpu.thread_count", .mib = {CTL_MACHDEP}, .kind = VALUE_INT, .number = CPU_COUNT},
    {.name = "sysctl.proc_native", .mib = {CTL_UNSPEC}, .kind = VALUE_INT, .number = 1},
    {.name = "sysctl.proc_translated", .mib = {CTL_UNSPEC}, .kind = VALUE_INT, .number = 0},
    {.name = "vm.loadavg", .mib = {CTL_VM, VM_LOADAVG}, .kind = VALUE_OPAQUE, .key = KEY_LOADAVG},
    {.name = "vm.swapusage", .mib = {CTL_VM, VM_SWAPUSAGE}, .kind = VALUE_OPAQUE, .key = KEY_SWAPUSAGE},
};

enum : size_t {
    SYSCTL_ENTRY_COUNT = sizeof(sysctl_entries) / sizeof(sysctl_entries[0]),
};

static size_t entry_mib(size_t index, int mib[3]) {
    const sysctl_entry *entry = &sysctl_entries[index];
    if (entry->mib[1] == 0) {
        mib[0] = entry->mib[0];
        mib[1] = MIB_AUTO + (int)index;
        return 2;
    }
    memcpy(mib, entry->mib, sizeof(entry->mib));
    return entry->mib[2] == 0 && entry->kind != VALUE_PROC ? 2 : 3;
}

// Finds the entry for `name` or the hw.optional entry that passes its subtree to the host.
static const sysctl_entry *entry_named(const char *name) {
    for (size_t index = 0; index < SYSCTL_ENTRY_COUNT; ++index) {
        const sysctl_entry *entry = &sysctl_entries[index];
        size_t length = strlen(entry->name);
        if (strcmp(entry->name, name) == 0 ||
            (entry->kind == VALUE_HOST && strncmp(name, entry->name, length) == 0 && name[length] == '.')) {
            return entry;
        }
    }
    return nullptr;
}

static uint64_t host_memory(void) {
    uint64_t memory = 0;
    size_t size = sizeof(memory);
    sysctlbyname("hw.memsize", &memory, &size, nullptr, 0);
    return memory;
}

// Copies a value out as sysctl(3) does. 64-bit values read into an int-sized buffer are truncated.
static int value_out(const void *data, size_t size, bool quad, void *old, size_t *old_size) {
    if (old_size == nullptr) {
        return 0;
    }
    if (old == nullptr) {
        *old_size = size;
        return 0;
    }
    if (quad && *old_size == sizeof(int)) {
        int narrow = (int)*(const int64_t *)data;
        memcpy(old, &narrow, sizeof(narrow));
        return 0;
    }
    size_t copied = *old_size < size ? *old_size : size;
    memcpy(old, data, copied);
    *old_size = copied;
    if (copied < size) {
        errno = ENOMEM;
        return -1;
    }
    return 0;
}

static const char *entry_string(darwin_container *container, const sysctl_entry *entry) {
    switch (entry->key) {
    case KEY_BRAND:
        return identity.cpu_brand;
    case KEY_BUILD:
        return identity.build_version;
    case KEY_HOSTNAME:
        return container->hostname;
    case KEY_IOS_SUPPORT:
        return identity.ios_support_version;
    case KEY_KERNEL_RELEASE:
        return identity.kernel_release;
    case KEY_KERNEL_VERSION:
        return identity.kernel_version;
    case KEY_MACHINE:
        return identity.machine;
    case KEY_MODEL:
        return identity.model;
    case KEY_PRODUCT_VERSION:
        return identity.product_version;
    default:
        return entry->string;
    }
}

static void fill_kinfo(darwin_process *process, struct kinfo_proc *info) {
    darwin_container *container = process->container;
    *info = (struct kinfo_proc){};
    info->kp_proc.p_pid = process->pid;
    info->kp_proc.p_stat = process->state == DARWIN_PROCESS_ZOMBIE ? SZOMB : process->stopped ? SSTOP : SRUN;
    info->kp_proc.p_flag = P_EXEC;
    info->kp_proc.p_starttime.tv_sec = container->boot_time.tv_sec;
    info->kp_proc.p_starttime.tv_usec = (int)(container->boot_time.tv_nsec / 1000);
    if (process->domain != nullptr && process->domain->main_image != nullptr) {
        const char *path = process->domain->main_image->path;
        const char *slash = strrchr(path, '/');
        strlcpy(info->kp_proc.p_comm, slash == nullptr ? path : slash + 1, sizeof(info->kp_proc.p_comm));
    }
    info->kp_eproc.e_ppid = process->ppid;
    info->kp_eproc.e_pgid = process->pgid;
    info->kp_eproc.e_tdev = NODEV;
    const darwin_cred *cred = darwin_process_cred(process);
    info->kp_eproc.e_ucred.cr_uid = cred->uid;
    info->kp_eproc.e_ucred.cr_ngroups = (short)cred->ngroups;
    memcpy(info->kp_eproc.e_ucred.cr_groups, cred->groups, cred->ngroups * sizeof(gid_t));
    info->kp_eproc.e_pcred.p_ruid = cred->ruid;
    info->kp_eproc.e_pcred.p_svuid = cred->svuid;
    info->kp_eproc.e_pcred.p_rgid = cred->rgid;
    info->kp_eproc.e_pcred.p_svgid = cred->svgid;
    if (cred->sugid) {
        info->kp_proc.p_flag |= P_SUGID;
    }
}

static bool process_selected(const darwin_process *process, int selector, int argument) {
    switch (selector) {
    case KERN_PROC_ALL:
        return true;
    case KERN_PROC_PID:
        return process->pid == argument;
    case KERN_PROC_PGRP:
        return process->pgid == argument;
    case KERN_PROC_SESSION:
        return process->sid == argument;
    case KERN_PROC_UID:
        return darwin_process_cred(process)->uid == (uid_t)argument;
    case KERN_PROC_RUID:
        return darwin_process_cred(process)->ruid == (uid_t)argument;
    default:
        return false;
    }
}

// KERN_PROC with the components after it in `selector`.
static int sysctl_proc(darwin_container *container, const int *selector, size_t length, void *old, size_t *old_size) {
    if (length == 0 || (selector[0] != KERN_PROC_ALL && length < 2)) {
        errno = EINVAL;
        return -1;
    }
    int argument = length < 2 ? 0 : selector[1];
    pthread_mutex_lock(&container->lock);
    size_t capacity = 0;
    for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
        capacity++;
    }
    struct kinfo_proc *list = calloc(capacity == 0 ? 1 : capacity, sizeof(*list));
    size_t count = 0;
    for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
        if (process_selected(process, selector[0], argument)) {
            fill_kinfo(process, &list[count++]);
        }
    }
    pthread_mutex_unlock(&container->lock);
    int result;
    if (old == nullptr && old_size != nullptr) {
        *old_size = (count + 8) * sizeof(*list);
        result = 0;
    } else {
        result = value_out(list, count * sizeof(*list), false, old, old_size);
    }
    free(list);
    return result;
}

static int entry_read(darwin_container *container, const sysctl_entry *entry, const char *name, void *old,
                      size_t *old_size) {
    switch (entry->kind) {
    case VALUE_NODE:
        errno = EISDIR;
        return -1;
    case VALUE_HOST:
        return sysctlbyname(name, old, old_size, nullptr, 0);
    case VALUE_PROC: {
        int selector = entry->mib[2];
        return sysctl_proc(container, &selector, 1, old, old_size);
    }
    case VALUE_INT: {
        int value = (int)entry->number;
        return value_out(&value, sizeof(value), false, old, old_size);
    }
    case VALUE_QUAD: {
        int64_t value = entry->key == KEY_MEMSIZE ? (int64_t)host_memory() : entry->number;
        return value_out(&value, sizeof(value), true, old, old_size);
    }
    case VALUE_STRING: {
        const char *string = entry_string(container, entry);
        return value_out(string, strlen(string) + 1, false, old, old_size);
    }
    case VALUE_OPAQUE:
        break;
    }
    switch (entry->key) {
    case KEY_BOOTTIME: {
        struct timeval value = {.tv_sec = container->boot_time.tv_sec,
                                .tv_usec = (int)(container->boot_time.tv_nsec / 1000)};
        return value_out(&value, sizeof(value), false, old, old_size);
    }
    case KEY_CLOCKRATE: {
        struct clockinfo value = {.hz = 100, .tick = 10000, .stathz = 100, .profhz = 100};
        return value_out(&value, sizeof(value), false, old, old_size);
    }
    case KEY_LOADAVG: {
        struct loadavg value = {.fscale = FSCALE};
        return value_out(&value, sizeof(value), false, old, old_size);
    }
    case KEY_SWAPUSAGE: {
        struct xsw_usage value = {.xsu_pagesize = DARWIN_PAGE_SIZE};
        return value_out(&value, sizeof(value), false, old, old_size);
    }
    default:
        errno = ENOENT;
        return -1;
    }
}

int darwin_sysctl_name(darwin_container *container, const char *name, void *old, size_t *old_size,
                       const void *new_value, size_t new_size) {
    (void)new_size;
    const sysctl_entry *entry = entry_named(name);
    if (entry == nullptr) {
        size_t length = strlen(name);
        for (size_t index = 0; index < SYSCTL_ENTRY_COUNT; ++index) {
            if (strncmp(sysctl_entries[index].name, name, length) == 0 && sysctl_entries[index].name[length] == '.') {
                errno = EISDIR;
                return -1;
            }
        }
        errno = ENOENT;
        return -1;
    }
    if (new_value != nullptr) {
        errno = EPERM;
        return -1;
    }
    return entry_read(container, entry, name, old, old_size);
}

const char *darwin_sysctl_next(const char *name) {
    for (size_t index = 0; index < SYSCTL_ENTRY_COUNT; ++index) {
        const sysctl_entry *entry = &sysctl_entries[index];
        if (entry->kind != VALUE_NODE && entry->kind != VALUE_HOST && entry->kind != VALUE_PROC &&
            (name == nullptr || strcmp(entry->name, name) > 0)) {
            return entry->name;
        }
    }
    return nullptr;
}

int shim_sysctlbyname(const char *name, void *old, size_t *old_size, void *new_value, size_t new_size) {
    return darwin_sysctl_name(current_container(), name, old, old_size, new_value, new_size);
}
DARWIN_SHIM(sysctlbyname)

int shim_sysctlnametomib(const char *name, int *mib, size_t *size) {
    const sysctl_entry *entry = entry_named(name);
    if (entry == nullptr) {
        errno = ENOENT;
        return -1;
    }
    if (entry->kind == VALUE_HOST) {
        return sysctlnametomib(name, mib, size);
    }
    int numbers[3];
    size_t length = entry_mib((size_t)(entry - sysctl_entries), numbers);
    if (*size < length) {
        errno = ENOMEM;
        return -1;
    }
    memcpy(mib, numbers, length * sizeof(int));
    *size = length;
    return 0;
}
DARWIN_SHIM(sysctlnametomib)

int shim_sysctl(int *name, u_int length, void *old, size_t *old_size, void *new_value, size_t new_size) {
    darwin_container *container = current_container();
    if (length >= 2 && name[0] == CTL_KERN && name[1] == KERN_PROC) {
        return sysctl_proc(container, name + 2, length - 2, old, old_size);
    }
    for (size_t index = 0; index < SYSCTL_ENTRY_COUNT; ++index) {
        int mib[3];
        size_t mib_length = entry_mib(index, mib);
        if (mib_length == length && memcmp(mib, name, length * sizeof(int)) == 0 &&
            sysctl_entries[index].kind != VALUE_HOST) {
            if (new_value != nullptr) {
                errno = EPERM;
                return -1;
            }
            return entry_read(container, &sysctl_entries[index], sysctl_entries[index].name, old, old_size);
        }
    }
    if (length >= 2 && name[0] == CTL_HW) {
        return sysctl(name, length, old, old_size, nullptr, 0);
    }
    (void)new_size;
    errno = ENOENT;
    return -1;
}
DARWIN_SHIM(sysctl)

long shim_sysconf(int name) {
    switch (name) {
    case _SC_NPROCESSORS_CONF:
    case _SC_NPROCESSORS_ONLN:
        return CPU_COUNT;
    case _SC_PHYS_PAGES:
        return (long)(host_memory() / DARWIN_PAGE_SIZE);
    default:
        return sysconf(name);
    }
}
DARWIN_SHIM(sysconf)
