#include "darwin_namespace.h"

#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

const struct mach_header *shim__NSGetMachExecuteHeader(void) {
    return (const struct mach_header *)darwin_main_image->base;
}
DARWIN_SHIM(_NSGetMachExecuteHeader)

int shim__NSGetExecutablePath(char *buffer, uint32_t *size) {
    const char *path = darwin_guest.exec_path;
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

static const struct {
    uint32_t set;
    uint32_t macos;
} version_sets[] = {
    {0x07DB0901, 0x000A0700}, {0x07DC0901, 0x000A0800}, {0x07DD0901, 0x000A0900}, {0x07DE0901, 0x000A0A00},
    {0x07DF0901, 0x000A0B00}, {0x07E00901, 0x000A0C00}, {0x07E10901, 0x000A0D00}, {0x07E11201, 0x000A0D02},
    {0x07E20301, 0x000A0D04}, {0x07E20901, 0x000A0E00}, {0x07E21015, 0x000A0E01}, {0x07E30301, 0x000A0E04},
    {0x07E30601, 0x000A0E05}, {0x07E30715, 0x000A0E06}, {0x07E30901, 0x000A0F00}, {0x07E30902, 0x000A0F00},
    {0x07E31015, 0x000A0F01}, {0x07E31201, 0x000A0F01}, {0x07E40301, 0x000A0F04}, {0x07E40415, 0x000A0F04},
    {0x07E40601, 0x000A0F04}, {0x07E40715, 0x000A0F04}, {0x07E40901, 0x000A1000}, {0x07E41015, 0x000A1000},
    {0x07E41201, 0x000B0100}, {0x07E50301, 0x000B0300}, {0x07E50901, 0x000C0000}, {0x07E51015, 0x000C0000},
    {0x07E51201, 0x000C0100}, {0x07E51215, 0x000C0200}, {0x07E60301, 0x000C0300}, {0x07E6040F, 0x000C0400},
    {0x07E60601, 0x000C0500}, {0x07E60901, 0x000D0000}, {0x07E61015, 0x000D0100}, {0x07E62100, 0x000D0100},
    {0x07E62200, 0x000D0200}, {0x07E62300, 0x000D0300}, {0x07E62400, 0x000D0400}, {0x07E62500, 0x000D0700},
    {0x07E70901, 0x000E0000}, {0x07E70C01, 0x000E0100}, {0x07E70D01, 0x000E0200}, {0x07E70E01, 0x000E0300},
    {0x07E70F01, 0x000E0400}, {0x07E71001, 0x000E0500}, {0x07E71101, 0x000E0700}, {0x07E80000, 0x000F0000},
    {0x07E80100, 0x000F0100}, {0x07E80200, 0x000F0200}, {0x07E80300, 0x000F0300}, {0x07E80400, 0x000F0400},
    {0x07E80500, 0x000F0500}, {0x07E80600, 0x000F0600}, {0x07E90000, 0x00100000}, {0x07E90100, 0x001A0100},
    {0x07E90200, 0x001A0200}, {0x07E90300, 0x001A0300}, {0x07E90400, 0x001A0400}, {0x07E90500, 0x001A0500},
    {0x07E90600, 0x001A0600}, {0x07EA0000, 0x001B0000}, {0x07EA0200, 0x001B0200}, {0x07EA0300, 0x001B0300},
};

static bool macos_release_at_least(uint32_t release, dyld_build_version_t version) {
    if (version.platform != VERSION_SET) {
        return version.platform == PLATFORM_MACOS && release >= version.version;
    }
    for (size_t i = 0; i < sizeof(version_sets) / sizeof(version_sets[0]); ++i) {
        if (version_sets[i].set >= version.version) {
            return release >= version_sets[i].macos;
        }
    }
    return false;
}

static bool system_image(const darwin_image *image) {
    if (!image->host_path) return false;
    char guest[DARWIN_PATH_MAX];
    darwin_mounts *mounts = darwin_mounts_acquire(&darwin_runtime);
    const darwin_mount *mount = darwin_mount_of_host(mounts, image->host_path, guest);
    bool system = mount && mount->options.metadata == DARWIN_METADATA_MANIFEST;
    darwin_mounts_release(mounts);
    return system;
}

static uint32_t shim_dyld_get_program_min_os_version(void) {
    return system_image(darwin_main_image) ? darwin_identity_current()->version : darwin_main_image->minimum_version;
}
DARWIN_SHIM(dyld_get_program_min_os_version)

uint32_t shim_dyld_get_program_sdk_version(void) {
    return system_image(darwin_main_image) ? darwin_identity_current()->version : darwin_main_image->sdk_version;
}
DARWIN_SHIM(dyld_get_program_sdk_version)

bool shim_dyld_program_minos_at_least(dyld_build_version_t version) {
    return macos_release_at_least(shim_dyld_get_program_min_os_version(), version);
}
DARWIN_SHIM(dyld_program_minos_at_least)

bool shim_dyld_program_sdk_at_least(dyld_build_version_t version) {
    return macos_release_at_least(shim_dyld_get_program_sdk_version(), version);
}
DARWIN_SHIM(dyld_program_sdk_at_least)

// A program may pass a loaded image or the header of a file it has mapped for inspection. Only the system
// libraries serving the guest take their platform and release from the container's system identity.
static bool image_versions(const struct mach_header *header, uint32_t *sdk, uint32_t *minimum) {
    const darwin_image *image = darwin_image_containing((uintptr_t)header);
    if (image) {
        if (!image->macos) return false;
        if (!system_image(image)) {
            *sdk = image->sdk_version;
            *minimum = image->minimum_version;
            return true;
        }
    } else {
        Dl_info info;
        if (!dladdr(header, &info) || info.dli_fbase != header) return false;
    }
    *sdk = *minimum = darwin_identity_current()->version;
    return true;
}

extern bool dyld_minos_at_least(const struct mach_header *header, dyld_build_version_t version);
extern bool dyld_sdk_at_least(const struct mach_header *header, dyld_build_version_t version);
extern uint32_t dyld_get_sdk_version(const struct mach_header *header);
extern uint32_t dyld_get_min_os_version(const struct mach_header *header);

static bool shim_dyld_minos_at_least(const struct mach_header *header, dyld_build_version_t version) {
    uint32_t sdk, minimum;
    return image_versions(header, &sdk, &minimum) ? macos_release_at_least(minimum, version) :
                                                  dyld_minos_at_least(header, version);
}
DARWIN_SHIM(dyld_minos_at_least)

static bool shim_dyld_sdk_at_least(const struct mach_header *header, dyld_build_version_t version) {
    uint32_t sdk, minimum;
    return image_versions(header, &sdk, &minimum) ? macos_release_at_least(sdk, version) :
                                                  dyld_sdk_at_least(header, version);
}
DARWIN_SHIM(dyld_sdk_at_least)

static uint32_t shim_dyld_get_sdk_version(const struct mach_header *header) {
    uint32_t sdk, minimum;
    return image_versions(header, &sdk, &minimum) ? sdk : dyld_get_sdk_version(header);
}
DARWIN_SHIM(dyld_get_sdk_version)

static uint32_t shim_dyld_get_min_os_version(const struct mach_header *header) {
    uint32_t sdk, minimum;
    return image_versions(header, &sdk, &minimum) ? minimum : dyld_get_min_os_version(header);
}
DARWIN_SHIM(dyld_get_min_os_version)

intptr_t shim__dyld_get_image_vmaddr_slide(uint32_t index) {
    darwin_image *image = darwin_image_at(index);
    return image != nullptr ? (intptr_t)image->base - (intptr_t)image->vm_base : 0;
}
DARWIN_SHIM(_dyld_get_image_vmaddr_slide)

static _Thread_local char last_error[PATH_MAX + 128];
static _Thread_local bool error_pending;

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

DARWIN_SHIM_AS(NSLookupAndBindSymbol, darwin_lookup_default)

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
        void *symbol = darwin_lookup_default(mangled);
        return symbol != nullptr ? symbol : lookup_error("symbol not found");
    }
    darwin_host_library *host = darwin_host_library_for_handle(handle);
    if (host) {
        return darwin_host_library_lookup(host, mangled, &address) ? (void *)address : lookup_error("symbol not found");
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
            darwin_dep *dep = &image->deps[i];
            if (dep->kind != DARWIN_DEP_PRIVATE_HOST && darwin_dep_lookup(dep, mangled, &address)) {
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
    if (handle == RTLD_DEFAULT) {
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

DARWIN_SHIM_AS(_dyld_get_prog_image_header, shim__NSGetMachExecuteHeader)

static uint32_t shim_dyld_get_active_platform(void) {
    return PLATFORM_MACOS;
}
DARWIN_SHIM(dyld_get_active_platform)

static const struct mach_header *shim__dyld_get_dlopen_image_header(void *handle) {
    if (handle == RTLD_MAIN_ONLY || handle == RTLD_DEFAULT) return shim__NSGetMachExecuteHeader();
    darwin_host_library *host = darwin_host_library_for_handle(handle);
    if (host) {
        const struct mach_header *(*header)(void *) = dlsym(RTLD_DEFAULT, "_dyld_get_dlopen_image_header");
        return header ? header(darwin_host_library_handle(host)) : nullptr;
    }
    size_t count = darwin_image_count();
    for (size_t index = 0; index < count; ++index) {
        darwin_image *image = darwin_image_at(index);
        if (image && image == handle) return (const struct mach_header *)image->base;
    }
    return nullptr;
}
DARWIN_SHIM(_dyld_get_dlopen_image_header)

static intptr_t shim__dyld_get_image_slide(const struct mach_header *header) {
    darwin_image *image = darwin_image_containing((uintptr_t)header);
    if (image) return (intptr_t)image->base - (intptr_t)image->vm_base;
    intptr_t (*slide)(const struct mach_header *) = dlsym(RTLD_DEFAULT, "_dyld_get_image_slide");
    return slide ? slide(header) : 0;
}
DARWIN_SHIM(_dyld_get_image_slide)

static const struct mach_header *shim_dyld_image_header_containing_address(const void *pointer) {
    darwin_image *image = darwin_image_containing((uintptr_t)pointer);
    if (image) return (const struct mach_header *)image->base;
    Dl_info info;
    return dladdr(pointer, &info) ? info.dli_fbase : nullptr;
}
DARWIN_SHIM(dyld_image_header_containing_address)

static const char *shim_dyld_image_path_containing_address(const void *pointer) {
    darwin_image *image = darwin_image_containing((uintptr_t)pointer);
    if (image) return image->path;
    Dl_info info;
    return dladdr(pointer, &info) ? info.dli_fname : nullptr;
}
DARWIN_SHIM(dyld_image_path_containing_address)

static void shim_dyld_get_image_versions(const struct mach_header *header, void (^callback)(uint32_t, uint32_t, uint32_t)) {
    uint32_t sdk, minimum;
    if (image_versions(header, &sdk, &minimum)) {
        callback(PLATFORM_MACOS, sdk, minimum);
        return;
    }
    typeof(&shim_dyld_get_image_versions) versions = dlsym(RTLD_DEFAULT, "dyld_get_image_versions");
    if (versions) versions(header, callback);
}
DARWIN_SHIM(dyld_get_image_versions)

static int32_t shim_NSVersionOfLinkTimeLibrary(const char *name) {
    const struct mach_header_64 *header = darwin_main_image->header;
    const struct load_command *command = (const struct load_command *)(header + 1);
    size_t length = strlen(name);
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        if (command->cmd == LC_LOAD_DYLIB || command->cmd == LC_LOAD_WEAK_DYLIB || command->cmd == LC_REEXPORT_DYLIB) {
            const struct dylib_command *library = (const struct dylib_command *)command;
            const char *path = (const char *)library + library->dylib.name.offset;
            const char *base = strrchr(path, '/');
            base = base ? base + 1 : path;
            if (strncmp(base, "lib", 3) == 0) base += 3;
            if (!strncmp(base, name, length) && (base[length] == '.' || !base[length])) {
                return (int32_t)library->dylib.current_version;
            }
        }
        command = (const struct load_command *)((const char *)command + command->cmdsize);
    }
    return -1;
}
DARWIN_SHIM(NSVersionOfLinkTimeLibrary)
