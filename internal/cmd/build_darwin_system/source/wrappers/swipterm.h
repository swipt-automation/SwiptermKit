// The private interface of the container's libSystem to the libraries of the system that stand in front of host
// libraries. The runtime provides these functions; nothing else does.
#pragma once

#include <limits.h>
#include <stdbool.h>

#ifdef __OBJC__
#include <objc/runtime.h>
#else
typedef struct objc_class *Class;
typedef struct objc_selector *SEL;
typedef void (*IMP)(void);
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define SWIPTERM_EXPORT __attribute__((visibility("default")))

// The host path of the file that the guest path `path` names, relative paths starting at the working directory of the
// process; host paths stay as they are. Returns false with errno set when the file has no host path.
bool swipterm_path_to_host(const char *path, char host[PATH_MAX], bool follow);
// The guest path of the host path `host`, which stays as it is when it is outside the container.
void swipterm_path_to_guest(const char *host, char guest[PATH_MAX]);

// Makes the message `selector` to instances of `cls` (a metaclass for class methods) reach `guest_caller` when guest
// code sends it, `guest_thread` when other code sends it on a thread of a guest process, and otherwise, or where either
// is null, the implementation it had, which it returns. A method that `cls` inherits gets its own definition there.
// Routing the same method again replaces the guest implementations and returns the same implementation.
IMP swipterm_objc_route(Class cls, SEL selector, IMP guest_caller, IMP guest_thread);

// A mutable CFDictionary of the current process for objects a library keeps per process, which the runtime releases
// when the process ends. Users synchronize their access themselves.
struct __CFDictionary *swipterm_process_objects(void);

#ifdef __cplusplus
}
#endif
