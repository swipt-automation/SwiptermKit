#include "darwin_internal.h"

#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

const struct mach_header *shim__NSGetMachExecuteHeader(void) {
    return (const struct mach_header *)darwin_main_image->base;
}
DARWIN_SHIM(_NSGetMachExecuteHeader)

int shim__NSGetExecutablePath(char *buffer, uint32_t *size) {
    const char *path = darwin_guest.path;
    uint32_t length = (uint32_t)strlen(path) + 1;
    if (*size < length) {
        *size = length;
        return -1;
    }
    memcpy(buffer, path, length);
    return 0;
}
DARWIN_SHIM(_NSGetExecutablePath)

static uint32_t shim__dyld_image_count(void) {
    return (uint32_t)darwin_image_count();
}
DARWIN_SHIM(_dyld_image_count)

const struct mach_header *shim__dyld_get_image_header(uint32_t index) {
    darwin_image *image = darwin_image_at(index);
    return image != nullptr ? (const struct mach_header *)image->base : nullptr;
}
DARWIN_SHIM(_dyld_get_image_header)

const char *shim__dyld_get_image_name(uint32_t index) {
    darwin_image *image = darwin_image_at(index);
    return image != nullptr ? image->path : nullptr;
}
DARWIN_SHIM(_dyld_get_image_name)

// dyld's checks of the macOS release that the program requires or was built with, for a release of one platform or for
// a set of releases across platforms, which dyld's table maps to a release of each platform.
typedef struct {
    uint32_t platform;
    uint32_t version;
} dyld_build_version_t;

enum : uint32_t {
    VERSION_SET = 0xFFFFFFFF,
};

typedef bool (*version_token_at_least)(uint64_t token, dyld_build_version_t version);

static version_token_at_least host_token_at_least;

// dyld_version_token_at_least() of the host's dyld (iOS 18 and later), the one check of dyld that takes the macOS
// release of a set from its table on another platform: that of the token, whose layout, a dyld_build_version_t, this
// confirms against the token of the host's own program.
static void host_token_load(void) {
    uint64_t (*sdk_token)(void) = dlsym(RTLD_DEFAULT, "dyld_get_program_sdk_version_token");
    uint32_t (*active_platform)(void) = dlsym(RTLD_DEFAULT, "dyld_get_active_platform");
    uint32_t (*sdk_version)(void) = dlsym(RTLD_DEFAULT, "dyld_get_program_sdk_version");
    version_token_at_least at_least = dlsym(RTLD_DEFAULT, "dyld_version_token_at_least");
    if (sdk_token == nullptr || active_platform == nullptr || sdk_version == nullptr || at_least == nullptr) {
        return;
    }
    uint64_t token = sdk_token();
    dyld_build_version_t own = {.platform = active_platform(), .version = sdk_version()};
    if (memcmp(&token, &own, sizeof(token)) == 0) {
        host_token_at_least = at_least;
    }
}

static bool program_at_least(const char *check, dyld_build_version_t version, bool sdk) {
    const darwin_image *program = darwin_main_image;
    uint32_t release = sdk ? program->sdk_version : program->minimum_version;
    if (version.platform != VERSION_SET) {
        return version.platform == PLATFORM_MACOS && release >= version.version;
    }
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, host_token_load);
    if (host_token_at_least == nullptr) {
        char message[256];
        snprintf(message, sizeof(message),
                 "dyld: %s(): the host's dyld has no macOS release for the version set 0x%08X before iOS 18", check,
                 version.version);
        darwin_log("%s\n", message);
        abort();
    }
    dyld_build_version_t program_version = {.platform = PLATFORM_MACOS, .version = release};
    uint64_t token;
    memcpy(&token, &program_version, sizeof(token));
    return host_token_at_least(token, version);
}

bool shim_dyld_program_minos_at_least(dyld_build_version_t version) {
    return program_at_least("dyld_program_minos_at_least", version, false);
}
DARWIN_SHIM(dyld_program_minos_at_least)

bool shim_dyld_program_sdk_at_least(dyld_build_version_t version) {
    return program_at_least("dyld_program_sdk_at_least", version, true);
}
DARWIN_SHIM(dyld_program_sdk_at_least)

uint32_t shim_dyld_get_program_sdk_version(void) {
    return darwin_main_image->sdk_version;
}
DARWIN_SHIM(dyld_get_program_sdk_version)

intptr_t shim__dyld_get_image_vmaddr_slide(uint32_t index) {
    darwin_image *image = darwin_image_at(index);
    return image != nullptr ? (intptr_t)image->base - (intptr_t)image->vm_base : 0;
}
DARWIN_SHIM(_dyld_get_image_vmaddr_slide)

static _Thread_local char last_error[PATH_MAX + 128];
static _Thread_local bool error_pending;
static char system_handle;

static void *lookup_error(const char *message) {
    strlcpy(last_error, message, sizeof(last_error));
    error_pending = true;
    return nullptr;
}

static char *shim_dlerror(void) {
    if (!error_pending) {
        return nullptr;
    }
    error_pending = false;
    return last_error;
}
DARWIN_SHIM(dlerror)

static void *shim_NSLookupAndBindSymbol(const char *mangled) {
    uintptr_t address;
    size_t count = darwin_image_count();
    for (size_t index = 0; index < count; ++index) {
        darwin_image *image = darwin_image_at(index);
        if (image != nullptr && darwin_image_lookup(image, mangled, &address)) {
            return (void *)address;
        }
    }
    if (darwin_libsystem_resolve(mangled, &address)) {
        return (void *)address;
    }
    for (size_t index = 0; index < count; ++index) {
        darwin_image *image = darwin_image_at(index);
        if (image == nullptr) {
            continue;
        }
        for (uint32_t i = 0; i < image->dep_count; ++i) {
            const darwin_dep *dep = &image->deps[i];
            if (dep->kind == DARWIN_DEP_HOST && darwin_host_library_lookup(dep->host, mangled, &address)) {
                return (void *)address;
            }
        }
    }
    return nullptr;
}
DARWIN_SHIM(NSLookupAndBindSymbol)

static void *shim_NSAddressOfSymbol(void *symbol) {
    return symbol;
}
DARWIN_SHIM(NSAddressOfSymbol)

static darwin_image *shim_NSModuleForSymbol(void *symbol) {
    return darwin_image_containing((uintptr_t)symbol);
}
DARWIN_SHIM(NSModuleForSymbol)

static const char *shim_NSLibraryNameForModule(darwin_image *image) {
    return image != nullptr ? image->path : nullptr;
}
DARWIN_SHIM(NSLibraryNameForModule)

static void *shim_dlsym(void *handle, const char *name) {
    char mangled[1024];
    snprintf(mangled, sizeof(mangled), "_%s", name);
    uintptr_t address;
    if (handle == RTLD_MAIN_ONLY) {
        handle = darwin_main_image;
    }
    if (handle == RTLD_DEFAULT || handle == RTLD_NEXT || handle == RTLD_SELF) {
        void *symbol = shim_NSLookupAndBindSymbol(mangled);
        return symbol != nullptr ? symbol : lookup_error("symbol not found");
    }
    if (handle == &system_handle) {
        return darwin_libsystem_resolve(mangled, &address) ? (void *)address : lookup_error("symbol not found");
    }
    if (darwin_host_library_is(handle)) {
        if (darwin_host_library_lookup(handle, mangled, &address)) {
            return (void *)address;
        }
        void *symbol = dlsym(darwin_host_library_handle(handle), name);
        return symbol != nullptr ? symbol : lookup_error("symbol not found");
    }
    size_t count = darwin_image_count();
    for (size_t index = 0; index < count; ++index) {
        darwin_image *image = darwin_image_at(index);
        if (image == nullptr || image != handle) {
            continue;
        }
        if (darwin_image_lookup(image, mangled, &address)) {
            return (void *)address;
        }
        for (uint32_t i = 0; i < image->dep_count; ++i) {
            const darwin_dep *dep = &image->deps[i];
            if (dep->kind == DARWIN_DEP_IMAGE && darwin_image_lookup(dep->image, mangled, &address)) {
                return (void *)address;
            }
        }
        break;
    }
    return lookup_error("symbol not found");
}
DARWIN_SHIM(dlsym)

static void *shim_dlopen(const char *path, int mode) {
    if (path == nullptr) {
        return RTLD_DEFAULT;
    }
    if (strncmp(path, "/usr/lib/libSystem.", 19) == 0 || strncmp(path, "/usr/lib/system/", 16) == 0) {
        return &system_handle;
    }
    char *error = nullptr;
    darwin_image *caller = darwin_image_containing((uintptr_t)__builtin_return_address(0));
    void *handle = darwin_open_library(path, caller, mode, &error);
    if (handle == nullptr) {
        lookup_error(error != nullptr ? error : "image not found");
    }
    free(error);
    return handle;
}
DARWIN_SHIM(dlopen)

static int shim_dlclose(void *handle) {
    if (handle == RTLD_DEFAULT || handle == &system_handle || darwin_host_library_is(handle)) {
        return 0;
    }
    if (darwin_close_library(handle) != 0) {
        lookup_error("invalid handle");
        return -1;
    }
    return 0;
}
DARWIN_SHIM(dlclose)

static int shim_dladdr(const void *address, Dl_info *info) {
    darwin_image *image = darwin_image_containing((uintptr_t)address);
    if (image == nullptr) {
        return dladdr(address, info);
    }
    *info = (Dl_info){.dli_fname = image->path, .dli_fbase = (void *)image->base};
    return 1;
}
DARWIN_SHIM(dladdr)

int shim_settimeofday(const struct timeval *time, const struct timezone *zone) {
    (void)time;
    (void)zone;
    errno = EPERM;
    return -1;
}
DARWIN_SHIM(settimeofday)

// MARK: - Functions newer than the host

char *shim_strchrnul(const char *string, int character) {
    while (*string != '\0' && *string != (char)character) {
        string++;
    }
    return (char *)string;
}
DARWIN_SHIM(strchrnul)
