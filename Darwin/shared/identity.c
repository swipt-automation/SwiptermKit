#include "shared/identity.h"

#include "shared/gate.h"
#include "shared/lock.h"

#include <TargetConditionals.h>
#include <stdio.h>
#include <string.h>
#include <sys/param.h>
#include <sys/sysctl.h>

static darwin_identity identity;

static void sysctl_string(const char *name, char *out, size_t size) {
    if (sysctlbyname(name, out, &size, nullptr, 0) != 0) {
        out[0] = '\0';
    }
}

// The macOS release of the host: iOS 15 to 18 correspond to macOS 12 to 15, and from 26 on the numbers match. macOS 12
// and 13 were one minor version behind, except for the last ones, 12.7 and 13.7.
static void identity_init(void) {
    char host_version[32];
    char host_build[32];
    sysctl_string("kern.osproductversion", host_version, sizeof(host_version));
    sysctl_string("kern.osversion", host_build, sizeof(host_build));
    int major = 0;
    int minor = 0;
    int patch = 0;
    sscanf(host_version, "%d.%d.%d", &major, &minor, &patch);
#if TARGET_OS_IPHONE
    strlcpy(identity.ios_support_version, host_version, sizeof(identity.ios_support_version));
    if (major <= 18) {
        major -= 3;
    }
    if (major <= 13) {
        minor = minor >= 7 ? 7 : MAX(minor - 1, 0);
    }
#else
    sysctl_string("kern.iossupportversion", identity.ios_support_version, sizeof(identity.ios_support_version));
#endif
    identity.version = (uint32_t)major << 16 | (uint32_t)minor << 8 | (uint32_t)patch;
    strcpy(identity.product_name, "macOS");
    if (patch != 0) {
        snprintf(identity.product_version, sizeof(identity.product_version), "%d.%d.%d", major, minor, patch);
    } else {
        snprintf(identity.product_version, sizeof(identity.product_version), "%d.%d", major, minor);
    }
    // The builds of macOS 11 to 15 start with 20 to 24, those of macOS 26 with 25. The rest is the same as on iOS.
    snprintf(identity.build_version, sizeof(identity.build_version), "%d%s", major <= 15 ? major + 9 : major - 1,
             host_build + strspn(host_build, "0123456789"));
    sysctl_string("kern.osrelease", identity.kernel_release, sizeof(identity.kernel_release));
    sysctl_string("kern.version", identity.kernel_version, sizeof(identity.kernel_version));
    strcpy(identity.machine, "arm64");
    sysctl_string("hw.product", identity.model, sizeof(identity.model));
}

const darwin_identity *darwin_identity_current(void) {
    static darwin_once once;
    darwin_run_once(&once, identity_init);
    return &identity;
}
DARWIN_ENTRY(darwin_identity_current)
