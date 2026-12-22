#include "darwin_internal.h"

#include <TargetConditionals.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

static darwin_identity identity;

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

// The macOS release of the host: iOS 17 and 18 correspond to macOS 14 and 15, and from 26 on the numbers match.
static void identity_init(void) {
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
    strcpy(identity.target_type, "J413");
    snprintf(identity.target, sizeof(identity.target), "%sAP", identity.target_type);
    strcpy(identity.cpu_brand, "Apple M2");
    // Generic IMG4 coprocessor on Apple Silicon macOS, independent of the physical SoC.
    identity.cryptex_chip = 0xff10;
    identity.cryptex_type = 3;
    identity.cryptex_product_class = 0xf1;
}

const darwin_identity *darwin_identity_current(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, identity_init);
    return &identity;
}
