#include "runner/loader/host.h"
#include "runner/loader/macho.h"
#include "runner/loader/symbols.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/identity.h"
#include "shared/mounts.h"
#ifdef DARWIN_WORKER
#include "worker/shim.h"
#include <mach-o/ldsyms.h>
#endif

#include <dlfcn.h>
#include <string.h>

static const struct mach_header *shim__NSGetMachExecuteHeader(void) {
    return (const struct mach_header *)darwin_main_image->base;
}
DARWIN_SHIM(_NSGetMachExecuteHeader)

static int shim__NSGetExecutablePath(char *buffer, uint32_t *size) {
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

static const struct mach_header *shim__dyld_get_image_header(uint32_t index) {
    darwin_image *image = darwin_image_at(index);
    return image != nullptr ? (const struct mach_header *)image->base : nullptr;
}
DARWIN_SHIM(_dyld_get_image_header)

static const char *shim__dyld_get_image_name(uint32_t index) {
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
    if (!image->host_path) {
        return false;
    }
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

static uint32_t shim_dyld_get_program_sdk_version(void) {
    return system_image(darwin_main_image) ? darwin_identity_current()->version : darwin_main_image->sdk_version;
}
DARWIN_SHIM(dyld_get_program_sdk_version)

static bool shim_dyld_program_minos_at_least(dyld_build_version_t version) {
    return macos_release_at_least(shim_dyld_get_program_min_os_version(), version);
}
DARWIN_SHIM(dyld_program_minos_at_least)

static bool shim_dyld_program_sdk_at_least(dyld_build_version_t version) {
    return macos_release_at_least(shim_dyld_get_program_sdk_version(), version);
}
DARWIN_SHIM(dyld_program_sdk_at_least)

static bool image_versions(const struct mach_header *header, uint32_t *sdk, uint32_t *minimum) {
    if (!header) {
        return false;
    }
    const darwin_image *image = darwin_image_containing((uintptr_t)header);
    if (image) {
        if (!image->macos) {
            return false;
        }
        if (!system_image(image)) {
            *sdk = image->sdk_version;
            *minimum = image->minimum_version;
            return true;
        }
    } else {
#ifdef DARWIN_WORKER
        if (runner_module_header(header)) {
            *sdk = *minimum = darwin_identity_current()->version;
            return true;
        }
#endif
        Dl_info info;
        if (!dladdr(header, &info) || info.dli_fbase != header) {
            return false;
        }
    }
    *sdk = *minimum = darwin_identity_current()->version;
    return true;
}

extern bool dyld_minos_at_least(const struct mach_header *header, dyld_build_version_t version);
extern bool dyld_sdk_at_least(const struct mach_header *header, dyld_build_version_t version);
extern uint32_t dyld_get_sdk_version(const struct mach_header *header);
extern uint32_t dyld_get_min_os_version(const struct mach_header *header);

static bool shim_dyld_minos_at_least(const struct mach_header *header, dyld_build_version_t version) {
    if (!header) {
        return false;
    }
    uint32_t sdk, minimum;
    return image_versions(header, &sdk, &minimum) ? macos_release_at_least(minimum, version)
                                                  : dyld_minos_at_least(header, version);
}
DARWIN_SHIM(dyld_minos_at_least)

static bool shim_dyld_sdk_at_least(const struct mach_header *header, dyld_build_version_t version) {
    if (!header) {
        return false;
    }
    uint32_t sdk, minimum;
    return image_versions(header, &sdk, &minimum) ? macos_release_at_least(sdk, version)
                                                  : dyld_sdk_at_least(header, version);
}
DARWIN_SHIM(dyld_sdk_at_least)

static uint32_t shim_dyld_get_sdk_version(const struct mach_header *header) {
    if (!header) {
        return 0;
    }
    uint32_t sdk, minimum;
    return image_versions(header, &sdk, &minimum) ? sdk : dyld_get_sdk_version(header);
}
DARWIN_SHIM(dyld_get_sdk_version)

static uint32_t shim_dyld_get_min_os_version(const struct mach_header *header) {
    if (!header) {
        return 0;
    }
    uint32_t sdk, minimum;
    return image_versions(header, &sdk, &minimum) ? minimum : dyld_get_min_os_version(header);
}
DARWIN_SHIM(dyld_get_min_os_version)

static intptr_t shim__dyld_get_image_vmaddr_slide(uint32_t index) {
    darwin_image *image = darwin_image_at(index);
    return image != nullptr ? darwin_image_slide(image) : 0;
}
DARWIN_SHIM(_dyld_get_image_vmaddr_slide)

DARWIN_SHIM_AS(_dyld_get_prog_image_header, shim__NSGetMachExecuteHeader)

static uint32_t shim_dyld_get_active_platform(void) {
    return PLATFORM_MACOS;
}
DARWIN_SHIM(dyld_get_active_platform)

static const struct mach_header *shim__dyld_get_dlopen_image_header(void *handle) {
    if (handle == RTLD_MAIN_ONLY || handle == RTLD_DEFAULT) {
        return shim__NSGetMachExecuteHeader();
    }
    darwin_host_library *host = darwin_host_library_for_handle(handle);
    if (host) {
        const struct mach_header *(*header)(void *) = dlsym(RTLD_DEFAULT, "_dyld_get_dlopen_image_header");
        return header ? header(darwin_host_library_handle(host)) : nullptr;
    }
    darwin_image *image = darwin_image_for_handle(handle);
    return image != nullptr ? (const struct mach_header *)image->base : nullptr;
}
DARWIN_SHIM(_dyld_get_dlopen_image_header)

static intptr_t shim__dyld_get_image_slide(const struct mach_header *header) {
    if (!header) {
        return 0;
    }
    darwin_image *image = darwin_image_containing((uintptr_t)header);
    if (image) {
        return darwin_image_slide(image);
    }
#ifdef DARWIN_WORKER
    if (runner_module_header(header)) {
        return (intptr_t)&_mh_dylib_header;
    }
#endif
    intptr_t (*slide)(const struct mach_header *) = dlsym(RTLD_DEFAULT, "_dyld_get_image_slide");
    return slide ? slide(header) : 0;
}
DARWIN_SHIM(_dyld_get_image_slide)

static const struct mach_header *shim_dyld_image_header_containing_address(const void *pointer) {
    darwin_image *image = darwin_image_containing((uintptr_t)pointer);
    if (image) {
        return (const struct mach_header *)image->base;
    }
#ifdef DARWIN_WORKER
    if (runner_module_contains(pointer)) {
        return (const struct mach_header *)&_mh_dylib_header;
    }
#endif
    Dl_info info;
    return dladdr(pointer, &info) ? info.dli_fbase : nullptr;
}
DARWIN_SHIM(dyld_image_header_containing_address)

static const char *shim_dyld_image_path_containing_address(const void *pointer) {
    darwin_image *image = darwin_image_containing((uintptr_t)pointer);
    if (image) {
        return image->path;
    }
#ifdef DARWIN_WORKER
    if (runner_module_contains(pointer)) {
        return "/usr/lib/libSystem.B.dylib";
    }
#endif
    Dl_info info;
    return dladdr(pointer, &info) ? info.dli_fname : nullptr;
}
DARWIN_SHIM(dyld_image_path_containing_address)

static void shim_dyld_get_image_versions(const struct mach_header *header,
                                         void (^callback)(uint32_t, uint32_t, uint32_t)) {
    if (!header) {
        return;
    }
    uint32_t sdk, minimum;
    if (image_versions(header, &sdk, &minimum)) {
        callback(PLATFORM_MACOS, sdk, minimum);
        return;
    }
    typeof(&shim_dyld_get_image_versions) versions = dlsym(RTLD_DEFAULT, "dyld_get_image_versions");
    if (versions) {
        versions(header, callback);
    }
}
DARWIN_SHIM(dyld_get_image_versions)

static int32_t shim_NSVersionOfLinkTimeLibrary(const char *name) {
    size_t length = strlen(name);
    for (darwin_commands commands = darwin_image_commands(darwin_main_image->header); darwin_next_command(&commands);) {
        const struct dylib_command *library = (const void *)commands.command;
        if (library->cmd != LC_LOAD_DYLIB && library->cmd != LC_LOAD_WEAK_DYLIB && library->cmd != LC_REEXPORT_DYLIB) {
            continue;
        }
        const char *path = (const char *)library + library->dylib.name.offset;
        const char *leaf = strrchr(path, '/');
        leaf = leaf != nullptr ? leaf + 1 : path;
        if (strncmp(leaf, "lib", 3) == 0) {
            leaf += 3;
        }
        if (strncmp(leaf, name, length) == 0 && (leaf[length] == '.' || leaf[length] == '\0')) {
            return (int32_t)library->dylib.current_version;
        }
    }
    return -1;
}
DARWIN_SHIM(NSVersionOfLinkTimeLibrary)
