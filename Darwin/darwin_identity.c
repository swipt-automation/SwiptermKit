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
}

const char *darwin_identity_system_version(bool compat) {
    return compat ? system_version_compat_plist : system_version_plist;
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
