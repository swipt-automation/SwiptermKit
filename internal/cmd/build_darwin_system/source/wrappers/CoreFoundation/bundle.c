// The main bundle of a guest process describes its executable, and bundles whose executables are files of the
// container load into the process rather than into the host.
#include "corefoundation.h"

#include <mach-o/dyld.h>
#include <stdlib.h>
#include <string.h>

// MARK: - Main bundle

// The guest path of the bundle of the executable `executable`, which is its directory unless it is the
// X.app/Contents/MacOS/X of a bundle.
static bool main_bundle_path(const char *executable, char bundle[PATH_MAX]) {
    strlcpy(bundle, executable, PATH_MAX);
    char *slash = strrchr(bundle, '/');
    if (slash == nullptr) {
        return false;
    }
    *slash = '\0';
    size_t length = strlen(bundle);
    static const char suffix[] = "/Contents/MacOS";
    if (length > sizeof(suffix) - 1 && strcmp(bundle + length - (sizeof(suffix) - 1), suffix) == 0) {
        bundle[length - (sizeof(suffix) - 1)] = '\0';
        return true;
    }
    return false;
}

static bool executable_path(char path[PATH_MAX]) {
    uint32_t size = PATH_MAX;
    return _NSGetExecutablePath(path, &size) == 0;
}

static CFTypeRef create_main_bundle(void) {
    char executable[PATH_MAX], bundle[PATH_MAX];
    if (!executable_path(executable)) {
        return nullptr;
    }
    main_bundle_path(executable, bundle);
    CFURLRef url = host_url(bundle, true);
    CFBundleRef created = CFBundleCreate(nullptr, url);
    CFRelease(url);
    return created;
}

static CFBundleRef main_bundle(void) {
    return (CFBundleRef)process_object(CFSTR("CFBundle.main"), create_main_bundle);
}

// The Info.plist of the bundle, or the one the executable embeds when it is no bundle.
static CFTypeRef create_main_info(void) {
    char executable[PATH_MAX], bundle[PATH_MAX];
    if (!executable_path(executable)) {
        return CFDictionaryCreate(nullptr, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                                  &kCFTypeDictionaryValueCallBacks);
    }
    bool is_bundle = main_bundle_path(executable, bundle);
    CFURLRef url = host_url(is_bundle ? bundle : executable, is_bundle);
    CFDictionaryRef info = CFBundleCopyInfoDictionaryForURL(url);
    CFRelease(url);
    return info != nullptr ? info
                           : CFDictionaryCreate(nullptr, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);
}

static CFDictionaryRef main_info(void) {
    return (CFDictionaryRef)process_object(CFSTR("CFBundle.info"), create_main_info);
}

static bool is_main(CFBundleRef bundle) {
    return bundle != nullptr && bundle == main_bundle();
}

EXPORT CFBundleRef CFBundleGetMainBundle(void) {
    return main_bundle();
}

EXPORT CFBundleRef _CFBundleGetMainBundleIfLooksLikeBundle(void) {
    char executable[PATH_MAX], bundle[PATH_MAX];
    return executable_path(executable) && main_bundle_path(executable, bundle) ? main_bundle() : nullptr;
}

EXPORT CFDictionaryRef CFBundleGetInfoDictionary(CFBundleRef bundle) {
    return is_main(bundle) ? main_info() : HOST(CFBundleGetInfoDictionary)(bundle);
}

EXPORT CFDictionaryRef CFBundleGetLocalInfoDictionary(CFBundleRef bundle) {
    return is_main(bundle) ? main_info() : HOST(CFBundleGetLocalInfoDictionary)(bundle);
}

EXPORT CFTypeRef CFBundleGetValueForInfoDictionaryKey(CFBundleRef bundle, CFStringRef key) {
    return is_main(bundle) ? CFDictionaryGetValue(main_info(), key)
                           : HOST(CFBundleGetValueForInfoDictionaryKey)(bundle, key);
}

EXPORT CFStringRef CFBundleGetIdentifier(CFBundleRef bundle) {
    if (!is_main(bundle)) {
        return HOST(CFBundleGetIdentifier)(bundle);
    }
    CFTypeRef identifier = CFDictionaryGetValue(main_info(), kCFBundleIdentifierKey);
    return identifier != nullptr && CFGetTypeID(identifier) == CFStringGetTypeID() ? identifier : nullptr;
}

EXPORT CFURLRef CFBundleCopyExecutableURL(CFBundleRef bundle) {
    char executable[PATH_MAX];
    if (!is_main(bundle) || !executable_path(executable)) {
        return HOST(CFBundleCopyExecutableURL)(bundle);
    }
    return host_url(executable, false);
}

CFStringRef current_application(void) {
    CFStringRef identifier = CFBundleGetIdentifier(main_bundle());
    if (identifier != nullptr && CFStringGetLength(identifier) > 0) {
        return CFRetain(identifier);
    }
    return CFStringCreateWithFileSystemRepresentation(nullptr, getprogname());
}

// MARK: - Loading

// Handles of the bundles of the container that the process loaded, by the host paths of their executables.
static CFTypeRef create_loaded(void) {
    return CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, nullptr);
}

// The host path of the executable of a bundle that is not the main bundle, when it is a file of the container.
static bool container_executable(CFBundleRef bundle, char host[PATH_MAX]) {
    CFURLRef url = HOST(CFBundleCopyExecutableURL)(bundle);
    bool found = url != nullptr && HOST(CFURLGetFileSystemRepresentation)(url, true, (UInt8 *)host, PATH_MAX);
    if (url != nullptr) {
        CFRelease(url);
    }
    return found && in_container(host);
}

// The handle of the executable of a bundle of the container, loading it when `load` is set.
static void *container_handle(const char *host, bool load, CFErrorRef *error) {
    CFMutableDictionaryRef loaded = (CFMutableDictionaryRef)process_object(CFSTR("CFBundle.loaded"), create_loaded);
    CFStringRef key = CFStringCreateWithFileSystemRepresentation(nullptr, host);
    objects_lock();
    void *handle = loaded == nullptr ? nullptr : (void *)CFDictionaryGetValue(loaded, key);
    objects_unlock();
    if (handle == nullptr && load) {
        char guest[PATH_MAX];
        swipterm_path_to_guest(host, guest);
        handle = dlopen(guest, RTLD_LAZY | RTLD_GLOBAL);
        if (handle != nullptr && loaded != nullptr) {
            objects_lock();
            CFDictionarySetValue(loaded, key, handle);
            objects_unlock();
        } else if (handle == nullptr && error != nullptr) {
            const char *reason = dlerror();
            CFStringRef path = CFStringCreateWithFileSystemRepresentation(nullptr, guest);
            CFStringRef description = CFStringCreateWithCString(
                nullptr, reason != nullptr ? reason : "cannot load the executable", kCFStringEncodingUTF8);
            const void *keys[] = {CFSTR("NSFilePath"), kCFErrorLocalizedFailureReasonKey};
            const void *values[] = {path, description};
            CFDictionaryRef info = CFDictionaryCreate(nullptr, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                                      &kCFTypeDictionaryValueCallBacks);
            // NSExecutableLoadError.
            *error = CFErrorCreate(nullptr, kCFErrorDomainCocoa, 3587, info);
            CFRelease(info);
            CFRelease(description);
            CFRelease(path);
        }
    }
    CFRelease(key);
    return handle;
}

EXPORT Boolean CFBundleLoadExecutableAndReturnError(CFBundleRef bundle, CFErrorRef *error) {
    char host[PATH_MAX];
    if (is_main(bundle)) {
        return true;
    }
    if (!container_executable(bundle, host)) {
        return HOST(CFBundleLoadExecutableAndReturnError)(bundle, error);
    }
    return container_handle(host, true, error) != nullptr;
}

EXPORT Boolean CFBundleLoadExecutable(CFBundleRef bundle) {
    return CFBundleLoadExecutableAndReturnError(bundle, nullptr);
}

EXPORT Boolean CFBundleIsExecutableLoaded(CFBundleRef bundle) {
    char host[PATH_MAX];
    if (is_main(bundle)) {
        return true;
    }
    if (!container_executable(bundle, host)) {
        return HOST(CFBundleIsExecutableLoaded)(bundle);
    }
    return container_handle(host, false, nullptr) != nullptr;
}

// The handle that finds the symbols of a bundle of the container, NULL for a host bundle (in `*container`).
static void *symbols_handle(CFBundleRef bundle, bool *container) {
    char host[PATH_MAX];
    *container = true;
    if (is_main(bundle)) {
        return dlopen(nullptr, RTLD_LAZY);
    }
    if (!container_executable(bundle, host)) {
        *container = false;
        return nullptr;
    }
    return container_handle(host, true, nullptr);
}

static void *symbol(void *handle, CFStringRef name) {
    char buffer[512];
    return handle != nullptr && CFStringGetCString(name, buffer, sizeof(buffer), kCFStringEncodingUTF8)
               ? dlsym(handle, buffer)
               : nullptr;
}

EXPORT void *CFBundleGetFunctionPointerForName(CFBundleRef bundle, CFStringRef name) {
    bool container;
    void *handle = symbols_handle(bundle, &container);
    return container ? symbol(handle, name) : HOST(CFBundleGetFunctionPointerForName)(bundle, name);
}

EXPORT void *CFBundleGetDataPointerForName(CFBundleRef bundle, CFStringRef name) {
    bool container;
    void *handle = symbols_handle(bundle, &container);
    return container ? symbol(handle, name) : HOST(CFBundleGetDataPointerForName)(bundle, name);
}

EXPORT void CFBundleGetFunctionPointersForNames(CFBundleRef bundle, CFArrayRef names, void *pointers[]) {
    bool container;
    void *handle = symbols_handle(bundle, &container);
    if (!container) {
        HOST(CFBundleGetFunctionPointersForNames)(bundle, names, pointers);
        return;
    }
    for (CFIndex index = 0; index < CFArrayGetCount(names); ++index) {
        pointers[index] = symbol(handle, CFArrayGetValueAtIndex(names, index));
    }
}

EXPORT void CFBundleGetDataPointersForNames(CFBundleRef bundle, CFArrayRef names, void *pointers[]) {
    CFBundleGetFunctionPointersForNames(bundle, names, pointers);
}

// MARK: - Identifiers

static const char *const bundle_extensions[] = {
    ".framework", ".bundle", ".app", ".xpc", ".appex", ".plugin", ".xcplugin", ".ideplugin", ".dvtplugin",
    ".xctest", ".kext", ".spplugin", ".mdimporter", ".qlgenerator",
};

// The guest path of the innermost bundle that holds the image at the guest path `image`.
static bool image_bundle(const char *image, char bundle[PATH_MAX]) {
    strlcpy(bundle, image, PATH_MAX);
    for (char *slash = strrchr(bundle, '/'); slash != nullptr && slash != bundle; slash = strrchr(bundle, '/')) {
        *slash = '\0';
        size_t length = strlen(bundle);
        for (size_t index = 0; index < sizeof(bundle_extensions) / sizeof(bundle_extensions[0]); ++index) {
            size_t extension = strlen(bundle_extensions[index]);
            if (length > extension && strcmp(bundle + length - extension, bundle_extensions[index]) == 0) {
                return true;
            }
        }
    }
    return false;
}

static CFTypeRef create_identified(void) {
    return CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

// The host finds the bundles it knows of; those of the images the process loaded it does not know of until they exist.
EXPORT CFBundleRef CFBundleGetBundleWithIdentifier(CFStringRef identifier) {
    CFStringRef main = CFBundleGetIdentifier(main_bundle());
    if (identifier == nullptr || (main != nullptr && CFEqual(main, identifier))) {
        return identifier == nullptr ? nullptr : main_bundle();
    }
    CFBundleRef found = HOST(CFBundleGetBundleWithIdentifier)(identifier);
    CFMutableDictionaryRef identified =
        (CFMutableDictionaryRef)process_object(CFSTR("CFBundle.identified"), create_identified);
    if (found != nullptr || identified == nullptr) {
        return found;
    }
    objects_lock();
    found = (CFBundleRef)CFDictionaryGetValue(identified, identifier);
    objects_unlock();
    if (found != nullptr) {
        return found;
    }
    for (uint32_t index = 0, count = _dyld_image_count(); index < count && found == nullptr; ++index) {
        char bundle[PATH_MAX];
        const char *image = _dyld_get_image_name(index);
        if (image == nullptr || !image_bundle(image, bundle)) {
            continue;
        }
        CFURLRef url = host_url(bundle, true);
        CFBundleRef candidate = CFBundleCreate(nullptr, url);
        CFRelease(url);
        if (candidate == nullptr) {
            continue;
        }
        CFStringRef candidate_identifier = HOST(CFBundleGetIdentifier)(candidate);
        if (candidate_identifier != nullptr && CFEqual(candidate_identifier, identifier)) {
            objects_lock();
            CFDictionarySetValue(identified, identifier, candidate);
            found = (CFBundleRef)CFDictionaryGetValue(identified, identifier);
            objects_unlock();
        }
        CFRelease(candidate);
    }
    return found;
}
