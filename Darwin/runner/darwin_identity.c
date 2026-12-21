#include "darwin_internal.h"

#include <CoreFoundation/CFString.h>
#include <dlfcn.h>
#include <errno.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/utsname.h>

int shim_uname(struct utsname *name) {
    memset(name, 0, sizeof(*name));
    strcpy(name->sysname, "Darwin");
    strlcpy(name->nodename, darwin_runtime.registry->hostname, sizeof(name->nodename));
    strlcpy(name->release, darwin_identity_current()->kernel_release, sizeof(name->release));
    strlcpy(name->version, darwin_identity_current()->kernel_version, sizeof(name->version));
    strlcpy(name->machine, darwin_identity_current()->machine, sizeof(name->machine));
    return 0;
}
DARWIN_SHIM(uname)

int shim_gethostname(char *name, size_t size) {
    const char *hostname = darwin_runtime.registry->hostname;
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
    sscanf(darwin_identity_current()->ios_support_version, "%d.%d.%d", &major, &minor, &patch);
    return (uint32_t)major << 16 | (uint32_t)minor << 8 | (uint32_t)patch;
}

// Availability follows the macOS release whose interfaces the host libraries provide, not the reported one.
bool shim__availability_version_check(uint32_t count, const build_version *versions) {
    for (uint32_t index = 0; index < count; ++index) {
        switch (versions[index].platform) {
        case PLATFORM_MACOS_ID:
            return darwin_identity_current()->abi_version >= versions[index].version;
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

// MARK: - AppleSystemInfo

#define APPLE_SYSTEM_INFO "/System/Library/PrivateFrameworks/AppleSystemInfo.framework/Versions/A/AppleSystemInfo"

static CFStringRef model_string(const char *text) {
    darwin_host_library *cf = darwin_host_library_open(DARWIN_CORE_FOUNDATION);
    typeof(&CFStringCreateWithCString) create = dlsym(darwin_host_library_handle(cf), "CFStringCreateWithCString");
    return create(nullptr, text, kCFStringEncodingUTF8);
}

static CFStringRef copy_computer_model_name(unsigned format) {
    return model_string(format ? darwin_identity_current()->model : "MacBook Air");
}
DARWIN_OVERRIDE(APPLE_SYSTEM_INFO, "_ASI_CopyComputerModelName", .address = copy_computer_model_name)

static CFStringRef copy_cpu_description(void) {
    return model_string(darwin_identity_current()->cpu_brand);
}
DARWIN_OVERRIDE(APPLE_SYSTEM_INFO, "_ASI_CopyCurrentCPUDescription", .address = copy_cpu_description)

static CFStringRef cpu_description_with_format(unsigned) {
    return copy_cpu_description();
}
DARWIN_OVERRIDE(APPLE_SYSTEM_INFO, "_ASI_GetCurrentCPUDescriptionWithFormat", .address = cpu_description_with_format)

static CFStringRef copy_serial_number(void) {
    darwin_host_library *iokit = darwin_host_library_open("/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit");
    if (!iokit) return nullptr;
    void *handle = darwin_host_library_handle(iokit);
    mach_port_t (*from_path)(mach_port_t, const char *) = dlsym(handle, "IORegistryEntryFromPath");
    kern_return_t (*property)(mach_port_t, const char *, char *, unsigned *) = dlsym(handle, "IORegistryEntryGetProperty");
    kern_return_t (*release)(mach_port_t) = dlsym(handle, "IOObjectRelease");
    if (!from_path || !property || !release) return nullptr;
    mach_port_t platform = from_path(MACH_PORT_NULL, "IOService:/");
    if (!platform) return nullptr;
    char serial[1024] = {};
    unsigned size = sizeof(serial) - 1;
    kern_return_t result = property(platform, "IOPlatformSerialNumber", serial, &size);
    release(platform);
    return result == KERN_SUCCESS && serial[0] ? model_string(serial) : nullptr;
}
DARWIN_OVERRIDE(APPLE_SYSTEM_INFO, "_ASI_CopyFormattedSerialNumber", .address = copy_serial_number)

static unsigned number_of_cpus(void) {
    // AppleSystemInfo reports CPU packages separately from physical and logical core counts.
    unsigned packages;
    size_t size = sizeof(packages);
    return sysctlbyname("hw.packages", &packages, &size, nullptr, 0) == 0 ? packages : 1;
}
DARWIN_OVERRIDE(APPLE_SYSTEM_INFO, "_ASI_NumberOfCPUs", .address = number_of_cpus)

static uint64_t hardware_value(const char *name) {
    uint64_t value = 0;
    size_t size = sizeof(value);
    return sysctlbyname(name, &value, &size, nullptr, 0) == 0 ? value : 0;
}

static unsigned cpu_frequency(void) {
    uint64_t current = hardware_value("hw.cpufrequency");
    uint64_t maximum = hardware_value("hw.cpufrequency_max");
    uint64_t frequency = current > maximum ? current : maximum;
    return frequency > UINT32_MAX ? UINT32_MAX : (unsigned)frequency;
}
DARWIN_OVERRIDE(APPLE_SYSTEM_INFO, "_ASI_CPUSpeedInHz", .address = cpu_frequency)

static unsigned bus_frequency(void) {
    return (unsigned)hardware_value("hw.busfrequency");
}
DARWIN_OVERRIDE(APPLE_SYSTEM_INFO, "_ASI_BusSpeedInHz", .address = bus_frequency)

static uint64_t physical_memory_size(void) {
    return hardware_value("hw.memsize");
}
DARWIN_OVERRIDE(APPLE_SYSTEM_INFO, "_ASI_PhysicalMemorySize", .address = physical_memory_size)

static CFTypeRef platform_plugin_property(CFStringRef) {
    return nullptr;
}
DARWIN_OVERRIDE("/System/Library/PrivateFrameworks/IOPlatformPluginFamily.framework/Versions/A/IOPlatformPluginFamily",
                "_IOPPFGetProperty", .address = platform_plugin_property)
