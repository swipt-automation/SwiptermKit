#import "foundation.h"

#include "bundle_path.h"
#include <crt_externs.h>
#import <objc/runtime.h>
#include <sys/sysctl.h>
#include <unistd.h>

// libSystem's check of the release the process runs as.
typedef struct {
    uint32_t platform;
    uint32_t version;
} build_version;
bool _availability_version_check(uint32_t count, const build_version *versions);

static bool os_version_at_least(NSInteger major, NSInteger minor, NSInteger patch) {
    build_version version = {PLATFORM_MACOS, (uint32_t)major << 16 | (uint32_t)minor << 8 | (uint32_t)patch};
    return _availability_version_check(1, &version);
}

static NSString *sysctl_string(const char *name) {
    char value[256];
    size_t size = sizeof(value);
    return sysctlbyname(name, value, &size, nullptr, 0) == 0 ? @(value) : @"";
}

static NSOperatingSystemVersion os_version(void) {
    static dispatch_once_t once;
    static NSOperatingSystemVersion version;
    dispatch_once(&once, ^{
        long major = 0, minor = 0, patch = 0;
        sscanf(sysctl_string("kern.osproductversion").UTF8String, "%ld.%ld.%ld", &major, &minor, &patch);
        version = (NSOperatingSystemVersion){major, minor, patch};
    });
    return version;
}

void process_init(void) {
    NSProcessInfo *process = NSProcessInfo.processInfo;
    process.processName = @(getprogname());
    int argc = *_NSGetArgc();
    char **argv = *_NSGetArgv();
    NSMutableArray<NSString *> *values = [NSMutableArray arrayWithCapacity:argc];
    for (int i = 0; i < argc; ++i) {
        [values addObject:@(argv[i]) ?: @""];
    }
    NSArray *arguments = [values copy];
    NSArray<Class> *classes = @[ NSProcessInfo.class, object_getClass(process) ];
    hook_cluster(classes, @selector(arguments), false, ^id(IMP original) {
        return ^NSArray *(id self) {
            return arguments;
        };
    });
    hook_cluster(classes, @selector(hostName), false, ^id(IMP original) {
        return ^NSString *(id self) {
            char name[256];
            return gethostname(name, sizeof(name)) == 0 ? @(name) : @"";
        };
    });
    hook_cluster(classes, @selector(operatingSystemVersion), false, ^id(IMP original) {
        return ^NSOperatingSystemVersion(id self) {
            return os_version();
        };
    });
    hook_cluster(classes, @selector(operatingSystemVersionString), false, ^id(IMP original) {
        return ^NSString *(id self) {
            NSOperatingSystemVersion version = os_version();
            return [NSString stringWithFormat:@"Version %ld.%ld.%ld (Build %@)", (long)version.majorVersion,
                                              (long)version.minorVersion, (long)version.patchVersion,
                                              sysctl_string("kern.osversion")];
        };
    });
    hook_cluster(classes, @selector(isOperatingSystemAtLeastVersion:), false, ^id(IMP original) {
        return ^BOOL(id self, NSOperatingSystemVersion version) {
            return os_version_at_least(version.majorVersion, version.minorVersion, version.patchVersion);
        };
    });
    for (NSString *name in @[ @"isMacCatalystApp", @"isiOSAppOnMac" ]) {
        hook_cluster(classes, NSSelectorFromString(name), false, ^id(IMP original) {
            return ^BOOL(id self) {
                return NO;
            };
        });
    }
    hook_cluster(classes, NSSelectorFromString(@"userName"), false, ^id(IMP original) {
        return ^NSString *(id self) {
            return guest_user_name();
        };
    });
    hook_cluster(classes, NSSelectorFromString(@"fullUserName"), false, ^id(IMP original) {
        return ^NSString *(id self) {
            return guest_full_user_name();
        };
    });
}

// MARK: - Bundles

static IMP bundle_executable_path;

static CFBundleRef cf_bundle(NSBundle *bundle);

// The executable of a bundle, as a host path.
static NSString *host_executable_of(NSBundle *bundle) {
    NSString *path = ((NSString * (*)(id, SEL)) bundle_executable_path)(bundle, @selector(executablePath));
    if (path != nil) {
        return path;
    }
    CFBundleRef ref = cf_bundle(bundle);
    NSURL *url = ref == nullptr ? nil : CFBridgingRelease(CFBundleCopyExecutableURL(ref));
    return host_path(url.path, true);
}

static bool in_container(NSString *host) {
    char guest[PATH_MAX];
    const char *path = host.UTF8String;
    return path != nullptr && swipterm_path_to_guest(path, guest);
}

// The CFBundle of a bundle, which loads and finds the code of container bundles.
static CFBundleRef cf_bundle(NSBundle *bundle) {
    CFBundleRef created = CFBundleCreate(nullptr, (__bridge CFURLRef)bundle.bundleURL);
    if (created != nullptr) {
        CFAutorelease(created);
    }
    return created;
}

static NSBundle *main_bundle(void) {
    static dispatch_once_t once;
    static NSBundle *bundle;
    dispatch_once(&once, ^{
        NSURL *url = CFBridgingRelease(CFBundleCopyBundleURL(CFBundleGetMainBundle()));
        bundle = [NSBundle bundleWithURL:url];
    });
    return bundle;
}

static bool is_main_bundle(id bundle) {
    return bundle == main_bundle();
}

// Accessors that return a path or an array of paths.
static void bundle_hook_path(SEL selector) {
    hook(NSBundle.class, selector, false, ^id(IMP original) {
        return ^id(id self) {
            id result = ((id(*)(id, SEL))original)(self, selector);
            return guest_path(result);
        };
    });
}

// NSBundle takes one initial snapshot for both lists. Subsequent lookups and explicit opens add entries to
// the host registry, including bundles whose executable has not yet loaded.
static void register_image_bundles(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        for (uint32_t index = 0, count = _dyld_image_count(); index < count; ++index) {
            char path[PATH_MAX];
            if (image_bundle(index, path)) {
                [NSBundle bundleWithPath:@(path)];
            }
        }
    });
}

void bundles_init(void) {
    Class bundle = NSBundle.class;
    bundle_executable_path = method_getImplementation(class_getInstanceMethod(bundle, @selector(executablePath)));
    for (NSString *name in @[ @"allFrameworks", @"allBundles" ]) {
        SEL selector = NSSelectorFromString(name);
        hook(bundle, selector, true, ^id(IMP original) {
            return ^NSArray *(id self) {
                register_image_bundles();
                return ((NSArray * (*)(id, SEL)) original)(self, selector);
            };
        });
    }
    hook(bundle, @selector(mainBundle), true, ^id(IMP original) {
        return ^NSBundle *(id self) {
            return main_bundle();
        };
    });
    hook(bundle, @selector(bundleWithIdentifier:), true, ^id(IMP original) {
        return ^NSBundle *(id self, NSString *identifier) {
            NSBundle *found = ((NSBundle * (*)(id, SEL, NSString *)) original)(self, @selector(bundleWithIdentifier:),
                                                                             identifier);
            if (found != nil) {
                return found;
            }
            CFBundleRef candidate = CFBundleGetBundleWithIdentifier((__bridge CFStringRef)identifier);
            if (candidate == nullptr) {
                return nil;
            }
            NSURL *url = CFBridgingRelease(CFBundleCopyBundleURL(candidate));
            return url == nil ? nil : [self bundleWithURL:url];
        };
    });
    hook(bundle, @selector(initWithURL:), false, ^id(IMP original) {
        return ^void *(void *self, NSURL *url) {
            if (!url.isFileURL) {
                return ((void *(*)(void *, SEL, NSURL *))original)(self, @selector(initWithURL:), url);
            }
            return (__bridge_retained void *)[(__bridge_transfer NSBundle *)self initWithPath:url.path];
        };
    });
    hook(bundle, @selector(pathForResource:ofType:inDirectory:), true, ^id(IMP original) {
        return ^NSString *(id self, NSString *name, NSString *type, NSString *directory) {
            NSString *host = host_path(directory, true);
            if (host == nil) {
                return nil;
            }
            NSString *result = ((NSString * (*)(id, SEL, NSString *, NSString *, NSString *)) original)(
                self, @selector(pathForResource:ofType:inDirectory:), name, type, host);
            return guest_path(result);
        };
    });
    hook(bundle, @selector(pathsForResourcesOfType:inDirectory:), true, ^id(IMP original) {
        return ^NSArray *(id self, NSString *type, NSString *directory) {
            NSString *host = host_path(directory, true);
            if (host == nil) {
                return @[];
            }
            NSArray *result = ((NSArray * (*)(id, SEL, NSString *, NSString *)) original)(
                self, @selector(pathsForResourcesOfType:inDirectory:), type, host);
            return guest_paths(result);
        };
    });
    for (NSString *name in @[
             @"bundlePath", @"resourcePath", @"privateFrameworksPath", @"sharedFrameworksPath", @"sharedSupportPath",
             @"builtInPlugInsPath"
         ]) {
        bundle_hook_path(NSSelectorFromString(name));
    }
    hook(bundle, @selector(executablePath), false, ^id(IMP original) {
        return ^NSString *(id self) {
            if (is_main_bundle(self)) {
                char path[PATH_MAX];
                uint32_t size = sizeof(path);
                return _NSGetExecutablePath(path, &size) == 0 ? @(path) : nil;
            }
            NSString *result = host_executable_of(self);
            return guest_path(result);
        };
    });
    hook(bundle, @selector(executableURL), false, ^id(IMP original) {
        return ^NSURL *(id self) {
            if (is_main_bundle(self)) {
                return CFBridgingRelease(CFBundleCopyExecutableURL(CFBundleGetMainBundle()));
            }
            NSURL *url = ((NSURL * (*)(id, SEL)) original)(self, @selector(executableURL));
            if (url == nil) {
                NSString *path = host_executable_of(self);
                return url_for_host_path(path, NO);
            }
            return url;
        };
    });
    hook(bundle, @selector(pathForAuxiliaryExecutable:), false, ^id(IMP original) {
        return ^NSString *(id self, NSString *name) {
            NSString *result = ((NSString * (*)(id, SEL, NSString *)) original)(
                self, @selector(pathForAuxiliaryExecutable:), name);
            return guest_path(result);
        };
    });
    for (NSString *name in @[ @"pathForResource:ofType:", @"pathsForResourcesOfType:inDirectory:" ]) {
        SEL selector = NSSelectorFromString(name);
        hook(bundle, selector, false, ^id(IMP original) {
            return ^id(id self, NSString *first, NSString *second) {
                id result = ((id(*)(id, SEL, NSString *, NSString *))original)(self, selector, first, second);
                return [result isKindOfClass:NSArray.class] ? guest_paths(result) : guest_path(result);
            };
        });
    }
    hook(bundle, @selector(pathForResource:ofType:inDirectory:), false, ^id(IMP original) {
        return ^NSString *(id self, NSString *name, NSString *type, NSString *directory) {
            NSString *result = ((NSString * (*)(id, SEL, NSString *, NSString *, NSString *)) original)(
                self, @selector(pathForResource:ofType:inDirectory:), name, type, directory);
            return guest_path(result);
        };
    });
    hook(bundle, @selector(pathForResource:ofType:inDirectory:forLocalization:), false, ^id(IMP original) {
        return ^NSString *(id self, NSString *name, NSString *type, NSString *directory, NSString *localization) {
            NSString *result = ((NSString * (*)(id, SEL, NSString *, NSString *, NSString *, NSString *)) original)(
                self, @selector(pathForResource:ofType:inDirectory:forLocalization:), name, type, directory,
                localization);
            return guest_path(result);
        };
    });
    hook(bundle, @selector(pathsForResourcesOfType:inDirectory:forLocalization:), false, ^id(IMP original) {
        return ^NSArray *(id self, NSString *type, NSString *directory, NSString *localization) {
            NSArray *result = ((NSArray * (*)(id, SEL, NSString *, NSString *, NSString *)) original)(
                self, @selector(pathsForResourcesOfType:inDirectory:forLocalization:), type, directory, localization);
            return guest_paths(result);
        };
    });

    // The main bundle of a guest describes its executable.
    for (NSString *name in @[ @"infoDictionary", @"localizedInfoDictionary" ]) {
        SEL selector = NSSelectorFromString(name);
        hook(bundle, selector, false, ^id(IMP original) {
            return ^NSDictionary *(id self) {
                return is_main_bundle(self) ? (__bridge NSDictionary *)CFBundleGetInfoDictionary(CFBundleGetMainBundle())
                                            : ((NSDictionary * (*)(id, SEL)) original)(self, selector);
            };
        });
    }
    hook(bundle, @selector(bundleIdentifier), false, ^id(IMP original) {
        return ^NSString *(id self) {
            return is_main_bundle(self) ? (__bridge NSString *)CFBundleGetIdentifier(CFBundleGetMainBundle())
                                        : ((NSString * (*)(id, SEL)) original)(self, @selector(bundleIdentifier));
        };
    });
    hook(bundle, @selector(objectForInfoDictionaryKey:), false, ^id(IMP original) {
        return ^id(id self, NSString *key) {
            return is_main_bundle(self)
                       ? (__bridge id)CFBundleGetValueForInfoDictionaryKey(CFBundleGetMainBundle(), (__bridge CFStringRef)key)
                       : ((id(*)(id, SEL, NSString *))original)(self, @selector(objectForInfoDictionaryKey:), key);
        };
    });

    hook(bundle, @selector(loadAndReturnError:), false, ^id(IMP original) {
        return ^BOOL(id self, NSError **error) {
            if (!in_container(host_executable_of(self))) {
                return ((BOOL(*)(id, SEL, NSError **))original)(self, @selector(loadAndReturnError:), error);
            }
            CFErrorRef failure = nullptr;
            BOOL loaded = CFBundleLoadExecutableAndReturnError(cf_bundle(self), &failure);
            if (error != nullptr) {
                *error = CFBridgingRelease(failure);
            } else if (failure != nullptr) {
                CFRelease(failure);
            }
            return loaded;
        };
    });
    hook(bundle, @selector(load), false, ^id(IMP original) {
        return ^BOOL(id self) {
            if (!in_container(host_executable_of(self))) {
                return ((BOOL(*)(id, SEL))original)(self, @selector(load));
            }
            return CFBundleLoadExecutable(cf_bundle(self));
        };
    });
    hook(bundle, @selector(isLoaded), false, ^id(IMP original) {
        return ^BOOL(id self) {
            if (is_main_bundle(self)) {
                return YES;
            }
            if (!in_container(host_executable_of(self))) {
                return ((BOOL(*)(id, SEL))original)(self, @selector(isLoaded));
            }
            return CFBundleIsExecutableLoaded(cf_bundle(self));
        };
    });
    hook(bundle, @selector(principalClass), false, ^id(IMP original) {
        return ^Class(id self) {
            if (!in_container(host_executable_of(self))) {
                return ((Class(*)(id, SEL))original)(self, @selector(principalClass));
            }
            if (!CFBundleLoadExecutable(cf_bundle(self))) {
                return Nil;
            }
            NSString *name = [self objectForInfoDictionaryKey:@"NSPrincipalClass"];
            return [name isKindOfClass:NSString.class] ? NSClassFromString(name) : Nil;
        };
    });
    hook(bundle, @selector(classNamed:), false, ^id(IMP original) {
        return ^Class(id self, NSString *name) {
            if (!in_container(host_executable_of(self))) {
                return ((Class(*)(id, SEL, NSString *))original)(self, @selector(classNamed:), name);
            }
            return CFBundleLoadExecutable(cf_bundle(self)) ? NSClassFromString(name) : Nil;
        };
    });
}
