#include "worker/control.h"

#include <string.h>

_Atomic bool worker_tainted;

// Libraries whose state either stays with their callers or is one of those that the worker replaces.
static bool stateless(const char *path) {
    static const char *const libraries[] = {
        "/usr/lib/libSystem.B.dylib",    "/usr/lib/libc++.1.dylib",   "/usr/lib/libc++abi.dylib",
        "/usr/lib/libz.1.dylib",         "/usr/lib/libiconv.2.dylib", "/usr/lib/libcharset.1.dylib",
        "/usr/lib/libbz2.1.0.dylib",     "/usr/lib/liblzma.5.dylib",  "/usr/lib/libresolv.9.dylib",
        "/usr/lib/libcompression.dylib", "/usr/lib/libutil.dylib",    "/usr/lib/libexpat.1.dylib",
        "/usr/lib/libffi.dylib",
    };
    static const char system[] = "/usr/lib/system/";
    if (strncmp(path, system, sizeof(system) - 1) == 0) {
        return true;
    }
    for (size_t index = 0; index < sizeof(libraries) / sizeof(*libraries); ++index) {
        if (strcmp(path, libraries[index]) == 0) {
            return true;
        }
    }
    return false;
}

// The part of ncurses that shells use keeps the current terminal at most, which every user selects first.
static bool terminal_description(const char *library, const char *name) {
    static const char *const prefixes[] = {"_tget",      "_tgoto",    "_tputs",       "_tparm",       "_tiget",
                                           "_setupterm", "_cur_term", "_del_curterm", "_set_curterm", "_ospeed",
                                           "_PC",        "_UP",       "_BC"};
    static const char curses[] = "/usr/lib/libncurses";
    if (strncmp(library, curses, sizeof(curses) - 1) != 0) {
        return false;
    }
    for (size_t index = 0; index < sizeof(prefixes) / sizeof(*prefixes); ++index) {
        if (strncmp(name, prefixes[index], strlen(prefixes[index])) == 0) {
            return true;
        }
    }
    return false;
}

static bool stateless_dispatch(const char *name) {
    return strcmp(name, "_dispatch_once") == 0 || strcmp(name, "_dispatch_once_f") == 0 ||
           strcmp(name, "_dispatch_time") == 0;
}

void worker_symbol_used(const char *library, const char *name) {
    static const char *const prefixes[] = {"_dispatch_", "_xpc_", "_notify_"};
    if (!stateless(library) && !terminal_description(library, name)) {
        worker_taint();
    }
    if (stateless_dispatch(name)) {
        return;
    }
    for (size_t index = 0; index < sizeof(prefixes) / sizeof(*prefixes); ++index) {
        if (strncmp(name, prefixes[index], strlen(prefixes[index])) == 0) {
            worker_taint();
        }
    }
}
