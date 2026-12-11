// Shared parts of the CoreFoundation of the container, which adapts the host's CoreFoundation to guest processes. Only
// guests call what it defines; the host's libraries keep calling the host's CoreFoundation.
#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>

#include "swipterm.h"

// The host's implementation of the function `name`.
#define HOST(name)                                                                                                     \
    ({                                                                                                                 \
        static typeof(&name) function;                                                                                 \
        if (function == nullptr) {                                                                                     \
            function = (typeof(&name))dlsym(                                                                           \
                dlopen("@host/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation", RTLD_LAZY), \
                #name);                                                                                                \
        }                                                                                                              \
        function;                                                                                                      \
    })

#define EXPORT SWIPTERM_EXPORT

// The host path of the guest path `path`, `path` itself when it has none.
const char *host_cpath(const char *path, bool follow, char host[PATH_MAX]);
// The host path of a guest path as a new string, or a new reference to `path` when it stays as it is.
CFStringRef host_string(CFStringRef path, bool follow);
// The guest path of a host path as a new string, or a new reference to `host` when it stays as it is.
CFStringRef guest_string(CFStringRef host);
// A file URL of the host file at the guest path `path`.
CFURLRef host_url(const char *path, bool directory);
// Whether the host path `host` is a file of the container.
bool in_container(const char *host);

// The object of the current process under `key`, made by `create` on first use; NULL on threads of no process.
CFTypeRef process_object(CFStringRef key, CFTypeRef (*create)(void));
// The mutex of the objects of every process that the library changes.
void objects_lock(void);
void objects_unlock(void);

// The home directory of the process's user, as a guest path.
void guest_home(char home[PATH_MAX]);
// The home directory of the user `name`, as a guest path; false when there is no such user.
bool user_home(const char *name, char home[PATH_MAX]);

// The identifier of the main bundle, or the name of the program when it has none, which names the preferences domain
// of the process.
CFStringRef current_application(void);
