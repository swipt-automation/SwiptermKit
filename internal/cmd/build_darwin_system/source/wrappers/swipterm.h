// The private interface of the container's libSystem to the libraries of the system that stand in front of host
// libraries. The runtime provides these functions; nothing else does.
#pragma once

#include <limits.h>
#include <stdbool.h>

#ifdef __OBJC__
#include <objc/runtime.h>
#define SWIPTERM_PACKAGE_TYPES sel_registerName("swiptermRegisteredPackageTypes")
#else
typedef struct objc_class *Class;
typedef struct objc_selector *SEL;
typedef void (*IMP)(void);
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define SWIPTERM_EXPORT __attribute__((visibility("default")))

bool swipterm_guest_address(const void *address);
#define SWIPTERM_GUEST_CALLER() swipterm_guest_address(__builtin_return_address(0))

// Only guest paths, absolute or relative to the guest working directory. Failure sets errno.
bool swipterm_path_to_host(const char *guest, char host[PATH_MAX], bool follow);

static inline const char *host_cpath(const char *guest, bool follow, char host[PATH_MAX]) {
    if (guest == nullptr || guest[0] == '\0') {
        return guest;
    }
    return swipterm_path_to_host(guest, host, follow) ? host : nullptr;
}

// A file name for nonfailable initializers. File operations on it fail with ENOTDIR.
#define SWIPTERM_UNRESOLVABLE_PATH "/dev/null/unresolvable"

// Returns whether the container shows `host`, even if the guest path is identical.
// Writes the guest path when visible and the original host path otherwise.
bool swipterm_path_to_guest(const char *host, char guest[PATH_MAX]);

// An address that stands for `name` (as Mach-O names it), an export of the library at `library` that the host's
// library lacks: calling it ends the process with the report of a missing symbol, as an import that no library
// provides does.
void *swipterm_missing_symbol(const char *library, const char *name);

IMP swipterm_objc_route(Class cls, SEL selector, IMP guest_caller);

#ifdef __cplusplus
}
#endif
