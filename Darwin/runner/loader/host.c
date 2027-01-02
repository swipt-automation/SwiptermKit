#include "runner/loader/host.h"

#include "runner/filesystem/foundation.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/macho.h"
#include "runner/loader/symbols.h"
#include "runner/loader/syscall_hooks.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "runner/state.h"
#include "shared/allocation.h"
#include "shared/gate.h"
#include "shared/log.h"

#include <TargetConditionals.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <uuid/uuid.h>

// From <mach-o/dyld_priv.h>
typedef struct {
    uint64_t version;
    uint64_t address;
    uint64_t text_size;
    uuid_t uuid;
    const char *path;
    uint64_t offset;
} cache_library;

extern int dyld_shared_cache_iterate_text(const uuid_t cache, void (^callback)(const cache_library *library));
extern const void *_dyld_get_shared_cache_range(size_t *size);
extern bool _dyld_get_shared_cache_uuid(uuid_t uuid);

struct darwin_host_libraries darwin_mapped_hosts = TAILQ_HEAD_INITIALIZER(darwin_mapped_hosts);

static darwin_host_library **libraries;
static size_t library_count;

#if TARGET_OS_IOS
// iOS frameworks have no Versions directory.
static void flat_path(const char *name, char *out, size_t size) {
    size_t length = 0;
    while (*name != '\0' && length + 1 < size) {
        const char *binary = strncmp(name, ".framework/Versions/", 20) == 0 ? strchr(name + 20, '/') : nullptr;
        if (binary != nullptr) {
            length += strlcpy(out + length, ".framework", size - length);
            length = length < size ? length : size - 1;
            name = binary;
            continue;
        }
        out[length++] = *name++;
    }
    out[length] = '\0';
}
#endif

void darwin_host_library_path(const char *name, char *out, size_t size) {
#if TARGET_OS_IOS
    flat_path(name, out, size);
    // iOS 15 ships ColorSync under PrivateFrameworks.
    if (strcmp(out, "/System/Library/Frameworks/ColorSync.framework/ColorSync") == 0 &&
        !_dyld_shared_cache_contains_path(out)) {
        strlcpy(out, "/System/Library/PrivateFrameworks/ColorSync.framework/ColorSync", size);
    }
#else
    strlcpy(out, name, size);
#endif
}

bool darwin_host_library_exists(const char *name) {
    char path[DARWIN_PATH_MAX];
    darwin_host_library_path(name, path, sizeof(path));
    return _dyld_shared_cache_contains_path(path);
}
DARWIN_SHIM_AS(_dyld_shared_cache_contains_path, darwin_host_library_exists)

uint32_t darwin_host_library_version(const char *name) {
    char buffer[DARWIN_PATH_MAX];
    darwin_host_library_path(name, buffer, sizeof(buffer));
    const char *path = buffer;
    DARWIN_HOST_BYPASS;
    size_t size;
    const char *cache = _dyld_get_shared_cache_range(&size);
    uuid_t uuid;
    _dyld_get_shared_cache_uuid(uuid);
    __block uint32_t version = 0;
    dyld_shared_cache_iterate_text(uuid, ^(const cache_library *library) {
        if (strcmp(library->path, path) == 0) {
            version = darwin_library_version((const void *)(cache + library->offset));
        }
    });
    return version;
}

bool darwin_is_host_name(const char *name) {
    return strncmp(name, "@host/", 6) == 0;
}

static darwin_host_library *named_locked(const char *path) {
    for (size_t i = 0; i < library_count; ++i) {
        if (strcmp(libraries[i]->path, path) == 0) {
            return libraries[i];
        }
    }
    return nullptr;
}

darwin_host_library *darwin_host_library_named(const char *name) {
    char path[DARWIN_PATH_MAX];
    darwin_host_library_path(name, path, sizeof(path));
    pthread_mutex_lock(&darwin_locks.host_library);
    darwin_host_library *library = named_locked(path);
    pthread_mutex_unlock(&darwin_locks.host_library);
    return library;
}

bool darwin_host_library_is_mapped(const char *host_executable) {
    if (!host_executable) {
        return false;
    }
    darwin_loader_lock();
    darwin_host_library *library = darwin_host_library_named(host_executable);
    bool mapped = library && library->mappings != 0;
    darwin_loader_unlock();
    return mapped;
}
DARWIN_SHIM_AS(swipterm_host_library_is_mapped, darwin_host_library_is_mapped)

static int load(const char *path, int mode, void **handle, char **error_message) {
    int error = strcmp(path, "/usr/lib/libSystem.B.dylib") == 0 ? 0 : darwin_syscall_hooks_ensure(error_message);
    DARWIN_HOST_BYPASS;
    *handle = error == 0 ? dlopen(path, mode) : nullptr;
    return error;
}

void *darwin_host_dlopen(const char *path, int mode) {
    void *handle;
    char *message = nullptr;
    if (load(path, mode, &handle, &message) != 0) {
        darwin_log("dyld: %s\n", message);
        process_free(message);
    }
    return handle;
}

int darwin_host_library_open(const char *name, darwin_host_library **out, char **error_message) {
    *out = darwin_host_library_named(name);
    if (*out != nullptr) {
        return 0;
    }
    char path[DARWIN_PATH_MAX];
    darwin_host_library_path(name, path, sizeof(path));
    if (!_dyld_shared_cache_contains_path(path)) {
        return 0;
    }
    void *handle;
    int error = load(path, RTLD_LAZY | RTLD_GLOBAL | RTLD_FIRST, &handle, error_message);
    if (handle == nullptr) {
        return error;
    }
    pthread_mutex_lock(&darwin_locks.host_library);
    darwin_host_library *library = named_locked(path);
    if (library == nullptr) {
        library = runtime_calloc(1, sizeof(*library));
        library->path = runtime_strdup(path);
        library->handle = handle;
        handle = nullptr;
        libraries = runtime_realloc(libraries, (library_count + 1) * sizeof(*libraries));
        libraries[library_count++] = library;
    }
    pthread_mutex_unlock(&darwin_locks.host_library);
    if (handle != nullptr) {
        dlclose(handle);
    }
    *out = library;
    return 0;
}

darwin_host_library *darwin_host_library_for_handle(const void *handle) {
    pthread_mutex_lock(&darwin_locks.host_library);
    darwin_host_library *found = nullptr;
    for (size_t i = 0; i < library_count && found == nullptr; ++i) {
        if (handle == libraries[i] || handle == &libraries[i]->private_handle) {
            found = libraries[i];
        }
    }
    pthread_mutex_unlock(&darwin_locks.host_library);
    return found;
}

void *darwin_host_library_handle(darwin_host_library *library) {
#ifdef DARWIN_WORKER
    if (library->handle == nullptr) {
        library->handle = darwin_host_dlopen(library->path, RTLD_LAZY | RTLD_GLOBAL | RTLD_FIRST);
    }
#endif
    return library->handle;
}

#ifdef DARWIN_WORKER
int darwin_host_libraries_restored(char **error_message) {
    // A mapped library must have run its initializers before the program calls it again.
    for (size_t i = 0; i < library_count; ++i) {
        darwin_host_library *library = libraries[i];
        library->handle = nullptr;
        if (library->mappings != 0) {
            int error = load(library->path, RTLD_LAZY | RTLD_GLOBAL | RTLD_FIRST, &library->handle, error_message);
            if (error != 0) {
                return error;
            }
        }
    }
    return 0;
}
#endif

void darwin_host_library_map(darwin_host_library *library, bool local) {
    if (!library->mappings++) {
        library->load_order = darwin_next_load_order();
        library->local = local;
        TAILQ_INSERT_TAIL(&darwin_mapped_hosts, library, mapping);
        if (library->handle != darwin_libsystem_handle) {
            darwin_foundation_install();
        }
        // Either writes messages to the standard error by itself.
        if (strstr(library->path, "/CoreFoundation.framework/") != nullptr ||
            strcmp(library->path, "/usr/lib/swift/libswiftCore.dylib") == 0) {
            darwin_vfd_use_host(STDERR_FILENO);
        }
    } else if (!local) {
        library->local = false;
    }
}

void darwin_host_library_unmap(darwin_host_library *library) {
    if (!--library->mappings) {
        TAILQ_REMOVE(&darwin_mapped_hosts, library, mapping);
    }
}
