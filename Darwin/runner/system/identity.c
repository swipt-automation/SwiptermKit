#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/identity.h"

#include <errno.h>
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>

static int shim_uname(struct utsname *name) {
    memset(name, 0, sizeof(*name));
    strcpy(name->sysname, "Darwin");
    strlcpy(name->nodename, darwin_runtime.registry->hostname, sizeof(name->nodename));
    strlcpy(name->release, darwin_identity_current()->kernel_release, sizeof(name->release));
    strlcpy(name->version, darwin_identity_current()->kernel_version, sizeof(name->version));
    strlcpy(name->machine, darwin_identity_current()->machine, sizeof(name->machine));
    return 0;
}
DARWIN_SHIM(uname)

static kern_return_t shim_host_kernel_version(host_t host, kernel_version_t version) {
    (void)host;
    strlcpy(version, darwin_identity_current()->kernel_version, sizeof(kernel_version_t));
    return KERN_SUCCESS;
}
DARWIN_SHIM(host_kernel_version)

static int shim_gethostname(char *name, size_t size) {
    const char *hostname = darwin_runtime.registry->hostname;
    if (strlen(hostname) >= size) {
        return shim_fail(ENAMETOOLONG);
    }
    strcpy(name, hostname);
    return 0;
}
DARWIN_SHIM(gethostname)

static int shim_sethostname(const char *name, int size) {
    (void)name;
    (void)size;
    return shim_fail(EPERM);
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

static bool shim__availability_version_check(uint32_t count, const build_version *versions) {
    for (uint32_t index = 0; index < count; ++index) {
        switch (versions[index].platform) {
        case PLATFORM_MACOS_ID:
            return darwin_identity_current()->version >= versions[index].version;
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

static int32_t shim___isPlatformVersionAtLeast(uint32_t platform, uint32_t major, uint32_t minor, uint32_t subminor) {
    build_version version = {.platform = platform, .version = major << 16 | minor << 8 | subminor};
    return shim__availability_version_check(1, &version);
}
DARWIN_SHIM(__isPlatformVersionAtLeast)

static int32_t shim___isOSVersionAtLeast(int32_t major, int32_t minor, int32_t subminor) {
    return shim___isPlatformVersionAtLeast(PLATFORM_MACOS_ID, (uint32_t)major, (uint32_t)minor, (uint32_t)subminor);
}
DARWIN_SHIM(__isOSVersionAtLeast)
