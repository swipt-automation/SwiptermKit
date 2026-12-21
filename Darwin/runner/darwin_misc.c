#include "darwin_internal.h"

#include <errno.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <string.h>

struct ttyent *shim_getttynam(const char *name) {
    (void)name;
    return nullptr;
}
DARWIN_SHIM(getttynam)

void *shim__vprocmgr_detach_from_console(unsigned int flags) {
    (void)flags;
    return nullptr;
}
DARWIN_SHIM(_vprocmgr_detach_from_console)

kern_return_t shim_host_kernel_version(host_t host, kernel_version_t version) {
    (void)host;
    strlcpy(version, darwin_identity_current()->kernel_version, sizeof(kernel_version_t));
    return KERN_SUCCESS;
}
DARWIN_SHIM(host_kernel_version)

[[noreturn]] void shim_dyld_stub_binder(void) {
    abort();
}
DARWIN_SHIM(dyld_stub_binder)
