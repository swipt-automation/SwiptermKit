#include "corefoundation.h"

#include <dispatch/dispatch.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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

static CFBundleRef create_main_bundle(void) {
    char executable[PATH_MAX], bundle[PATH_MAX];
    if (!executable_path(executable)) {
        return nullptr;
    }
    main_bundle_path(executable, bundle);
    CFURLRef url = host_url(bundle, true);
    if (url == nullptr) {
        return nullptr;
    }
    CFBundleRef created = CFBundleCreate(nullptr, url);
    CFRelease(url);
    return created;
}

static CFBundleRef main_bundle(void) {
    static dispatch_once_t once;
    static CFBundleRef main;
    dispatch_once(&once, ^{
        main = create_main_bundle();
    });
    return main;
}

// The Info.plist of the bundle, or the one the executable embeds when it is no bundle.
static CFDictionaryRef create_main_info(void) {
    char executable[PATH_MAX], bundle[PATH_MAX];
    if (executable_path(executable)) {
        bool is_bundle = main_bundle_path(executable, bundle);
        CFURLRef url = host_url(is_bundle ? bundle : executable, is_bundle);
        if (url != nullptr) {
            CFDictionaryRef info = CFBundleCopyInfoDictionaryForURL(url);
            CFRelease(url);
            if (info != nullptr) {
                return info;
            }
        }
    }
    return CFDictionaryCreate(nullptr, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                              &kCFTypeDictionaryValueCallBacks);
}

static CFDictionaryRef main_info(void) {
    static dispatch_once_t once;
    static CFDictionaryRef info;
    dispatch_once(&once, ^{
        info = create_main_info();
    });
    return info;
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

// iOS looks for its own executable layout. macOS plug-ins put CFBundleExecutable in Contents/MacOS.
static CFURLRef bundle_executable(CFBundleRef bundle) {
    CFURLRef executable = HOST(CFBundleCopyExecutableURL)(bundle);
    if (executable != nullptr) {
        return executable;
    }
    CFStringRef name = HOST(CFBundleGetValueForInfoDictionaryKey)(bundle, kCFBundleExecutableKey);
    char leaf[NAME_MAX + 1];
    if (name == nullptr || CFGetTypeID(name) != CFStringGetTypeID() ||
        !CFStringGetFileSystemRepresentation(name, leaf, sizeof(leaf)) || leaf[0] == '\0' || strchr(leaf, '/') != nullptr) {
        return nullptr;
    }
    CFURLRef url = HOST(CFBundleCopyBundleURL)(bundle);
    if (url == nullptr) {
        return nullptr;
    }
    char host[PATH_MAX], path[PATH_MAX];
    bool found = HOST(CFURLGetFileSystemRepresentation)(url, true, (UInt8 *)host, sizeof(host));
    CFRelease(url);
    if (!found || !swipterm_path_to_guest(host, path) ||
        strlcat(path, "/Contents/MacOS/", sizeof(path)) >= sizeof(path) ||
        strlcat(path, leaf, sizeof(path)) >= sizeof(path)) {
        return nullptr;
    }
    struct stat info;
    return stat(path, &info) == 0 && S_ISREG(info.st_mode) ? host_url(path, false) : nullptr;
}

EXPORT CFURLRef CFBundleCopyExecutableURL(CFBundleRef bundle) {
    char executable[PATH_MAX];
    if (!is_main(bundle) || !executable_path(executable)) {
        return bundle_executable(bundle);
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

static pthread_mutex_t bundles_lock = PTHREAD_MUTEX_INITIALIZER;

// The host path of the executable of a bundle that is not the main bundle, when it is a file of the container.
static bool container_executable(CFBundleRef bundle, char host[PATH_MAX]) {
    CFURLRef url = bundle_executable(bundle);
    bool found = url != nullptr && HOST(CFURLGetFileSystemRepresentation)(url, true, (UInt8 *)host, PATH_MAX);
    if (url != nullptr) {
        CFRelease(url);
    }
    return found && in_container(host);
}

// Load a container bundle once per process.
static void *container_handle(const char *host, CFErrorRef *error) {
    static CFMutableDictionaryRef loaded;
    CFStringRef key = CFStringCreateWithFileSystemRepresentation(nullptr, host);
    pthread_mutex_lock(&bundles_lock);
    if (loaded == nullptr) {
        loaded = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, nullptr);
    }
    void *handle = (void *)CFDictionaryGetValue(loaded, key);
    pthread_mutex_unlock(&bundles_lock);
    if (handle == nullptr) {
        char guest[PATH_MAX];
        swipterm_path_to_guest(host, guest);
        handle = dlopen(guest, RTLD_LAZY | RTLD_GLOBAL);
        if (handle != nullptr) {
            pthread_mutex_lock(&bundles_lock);
            CFDictionarySetValue(loaded, key, handle);
            pthread_mutex_unlock(&bundles_lock);
        } else if (error != nullptr) {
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
    return container_handle(host, error) != nullptr;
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
    char guest[PATH_MAX];
    swipterm_path_to_guest(host, guest);
    void *handle = dlopen(guest, RTLD_LAZY | RTLD_NOLOAD);
    if (handle == nullptr) {
        return false;
    }
    dlclose(handle);
    return true;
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
    return container_handle(host, nullptr);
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

// The host finds the bundles it knows of; those of the images the process loaded it does not know of until they exist.
EXPORT CFBundleRef CFBundleGetBundleWithIdentifier(CFStringRef identifier) {
    CFStringRef main = CFBundleGetIdentifier(main_bundle());
    if (identifier == nullptr || (main != nullptr && CFEqual(main, identifier))) {
        return identifier == nullptr ? nullptr : main_bundle();
    }
    CFBundleRef found = HOST(CFBundleGetBundleWithIdentifier)(identifier);
    if (found != nullptr) {
        return found;
    }
    static CFMutableDictionaryRef identified;
    pthread_mutex_lock(&bundles_lock);
    if (identified == nullptr) {
        identified = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }
    found = (CFBundleRef)CFDictionaryGetValue(identified, identifier);
    pthread_mutex_unlock(&bundles_lock);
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
        if (url == nullptr) {
            continue;
        }
        CFBundleRef candidate = CFBundleCreate(nullptr, url);
        CFRelease(url);
        if (candidate == nullptr) {
            continue;
        }
        CFStringRef candidate_identifier = HOST(CFBundleGetIdentifier)(candidate);
        if (candidate_identifier != nullptr && CFEqual(candidate_identifier, identifier)) {
            pthread_mutex_lock(&bundles_lock);
            CFDictionarySetValue(identified, identifier, candidate);
            found = (CFBundleRef)CFDictionaryGetValue(identified, identifier);
            pthread_mutex_unlock(&bundles_lock);
        }
        CFRelease(candidate);
    }
    return found;
}
