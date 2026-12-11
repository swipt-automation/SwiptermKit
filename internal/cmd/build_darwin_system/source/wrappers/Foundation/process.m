// The process that NSProcessInfo and NSBundle describe to guests: the guest process, not the host app.
#import "foundation.h"

#include <crt_externs.h>
#include <mach-o/dyld.h>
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

// The release availability checks compare against, the highest that the check accepts.
static NSOperatingSystemVersion os_version(void) {
    NSInteger parts[3] = {0, 0, 0};
    for (int part = 0; part < 3; ++part) {
        NSInteger low = 0, high = 255;
        while (low < high) {
            NSInteger middle = (low + high + 1) / 2;
            parts[part] = middle;
            if (os_version_at_least(parts[0], parts[1], parts[2])) {
                low = middle;
            } else {
                high = middle - 1;
            }
        }
        parts[part] = low;
    }
    return (NSOperatingSystemVersion){parts[0], parts[1], parts[2]};
}

static NSString *sysctl_string(const char *name) {
    char value[256];
    size_t size = sizeof(value);
    return sysctlbyname(name, value, &size, nullptr, 0) == 0 ? @(value) : @"";
}

// The name of the process, which it may change, as the one element of a process object.
static NSMutableArray<NSString *> *process_name(void) {
    return process_object(@"NSProcessInfo.processName", ^id {
        return [NSMutableArray arrayWithObject:@(getprogname())];
    });
}

void process_init(void) {
    NSArray<Class> *classes = @[ NSProcessInfo.class, object_getClass(NSProcessInfo.processInfo) ];
    hook_cluster(classes, @selector(arguments), false, ^id(IMP original, bool guest) {
        return ^NSArray *(id self) {
            int count = *_NSGetArgc();
            char **values = *_NSGetArgv();
            NSMutableArray *arguments = [NSMutableArray arrayWithCapacity:(NSUInteger)count];
            for (int index = 0; index < count; ++index) {
                NSString *argument = values[index] == nullptr ? nil : @(values[index]);
                [arguments addObject:argument ?: @""];
            }
            return arguments;
        };
    });
    hook_cluster(classes, @selector(environment), false, ^id(IMP original, bool guest) {
        return ^NSDictionary *(id self) {
            NSMutableDictionary *environment = [NSMutableDictionary dictionary];
            for (char **entry = *_NSGetEnviron(); entry != nullptr && *entry != nullptr; ++entry) {
                const char *equals = strchr(*entry, '=');
                if (equals == nullptr) {
                    continue;
                }
                NSString *key = [[NSString alloc] initWithBytes:*entry
                                                         length:(NSUInteger)(equals - *entry)
                                                       encoding:NSUTF8StringEncoding];
                NSString *value = @(equals + 1);
                if (key != nil && value != nil && environment[key] == nil) {
                    environment[key] = value;
                }
            }
            return environment;
        };
    });
    hook_cluster(classes, @selector(processIdentifier), false, ^id(IMP original, bool guest) {
        return ^int(id self) {
            return getpid();
        };
    });
    hook_cluster(classes, @selector(processName), false, ^id(IMP original, bool guest) {
        return ^NSString *(id self) {
            NSMutableArray<NSString *> *name = process_name();
            @synchronized(name) {
                return name.firstObject;
            }
        };
    });
    hook_cluster(classes, @selector(setProcessName:), false, ^id(IMP original, bool guest) {
        return ^(id self, NSString *name) {
            if (name == nil) {
                return;
            }
            NSMutableArray<NSString *> *holder = process_name();
            @synchronized(holder) {
                holder[0] = [name copy];
            }
        };
    });
    hook_cluster(classes, @selector(hostName), false, ^id(IMP original, bool guest) {
        return ^NSString *(id self) {
            char name[256];
            return gethostname(name, sizeof(name)) == 0 ? @(name) : @"localhost";
        };
    });
    hook_cluster(classes, @selector(operatingSystemVersion), false, ^id(IMP original, bool guest) {
        return ^NSOperatingSystemVersion(id self) {
            return os_version();
        };
    });
    hook_cluster(classes, @selector(operatingSystemVersionString), false, ^id(IMP original, bool guest) {
        return ^NSString *(id self) {
            NSOperatingSystemVersion version = os_version();
            return [NSString stringWithFormat:@"Version %ld.%ld.%ld (Build %@)", (long)version.majorVersion,
                                              (long)version.minorVersion, (long)version.patchVersion,
                                              sysctl_string("kern.osversion")];
        };
    });
    hook_cluster(classes, @selector(isOperatingSystemAtLeastVersion:), false, ^id(IMP original, bool guest) {
        return ^BOOL(id self, NSOperatingSystemVersion version) {
            return os_version_at_least(version.majorVersion, version.minorVersion, version.patchVersion);
        };
    });
    for (NSString *name in @[ @"isMacCatalystApp", @"isiOSAppOnMac" ]) {
        hook_cluster(classes, NSSelectorFromString(name), false, ^id(IMP original, bool guest) {
            return ^BOOL(id self) {
                return NO;
            };
        });
    }
    hook_cluster(classes, NSSelectorFromString(@"userName"), false, ^id(IMP original, bool guest) {
        return ^NSString *(id self) {
            return guest_user_name();
        };
    });
    hook_cluster(classes, NSSelectorFromString(@"fullUserName"), false, ^id(IMP original, bool guest) {
        return ^NSString *(id self) {
            return guest_full_user_name();
        };
    });
}

// MARK: - Bundles

static IMP bundle_executable_path;

// The executable of a bundle, as a host path.
static NSString *host_executable_of(NSBundle *bundle) {
    return ((NSString * (*)(id, SEL)) bundle_executable_path)(bundle, @selector(executablePath));
}

// Whether a host path is a file of the container, which loads into the process rather than into the host.
static bool in_container(NSString *host) {
    return host != nil && guest_path(host) != host;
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
    return process_object(@"NSBundle.mainBundle", ^id {
        NSURL *url = CFBridgingRelease(CFBundleCopyBundleURL(CFBundleGetMainBundle()));
        return [NSBundle bundleWithURL:url];
    });
}

static bool is_main_bundle(id bundle) {
    return bundle == main_bundle();
}

// Accessors that return a path or an array of paths.
static void bundle_hook_path(SEL selector) {
    hook(NSBundle.class, selector, false, ^id(IMP original, bool guest) {
        return ^id(id self) {
            id result = ((id(*)(id, SEL))original)(self, selector);
            return guest ? guest_path(result) : result;
        };
    });
}

void bundles_init(void) {
    Class bundle = NSBundle.class;
    bundle_executable_path = method_getImplementation(class_getInstanceMethod(bundle, @selector(executablePath)));
    hook(bundle, @selector(mainBundle), true, ^id(IMP original, bool guest) {
        return ^NSBundle *(id self) {
            return main_bundle();
        };
    });
    hook(bundle, @selector(bundleWithPath:), true, ^id(IMP original, bool guest) {
        return ^NSBundle *(id self, NSString *path) {
            NSString *host = guest ? host_path(path, true) : path;
            return ((NSBundle * (*)(id, SEL, NSString *)) original)(self, @selector(bundleWithPath:), host);
        };
    });
    hook(bundle, @selector(initWithPath:), false, ^id(IMP original, bool guest) {
        return ^void *(void *self, NSString *path) {
            NSString *host = guest ? host_path(path, true) : path;
            return ((void *(*)(void *, SEL, NSString *))original)(self, @selector(initWithPath:), host);
        };
    });
    hook(bundle, @selector(pathForResource:ofType:inDirectory:), true, ^id(IMP original, bool guest) {
        return ^NSString *(id self, NSString *name, NSString *type, NSString *directory) {
            NSString *result = ((NSString * (*)(id, SEL, NSString *, NSString *, NSString *)) original)(
                self, @selector(pathForResource:ofType:inDirectory:), name, type,
                guest ? host_path(directory, true) : directory);
            return guest ? guest_path(result) : result;
        };
    });
    hook(bundle, @selector(pathsForResourcesOfType:inDirectory:), true, ^id(IMP original, bool guest) {
        return ^NSArray *(id self, NSString *type, NSString *directory) {
            NSArray *result = ((NSArray * (*)(id, SEL, NSString *, NSString *)) original)(
                self, @selector(pathsForResourcesOfType:inDirectory:), type,
                guest ? host_path(directory, true) : directory);
            return guest ? guest_paths(result) : result;
        };
    });
    for (NSString *name in @[
             @"bundlePath", @"resourcePath", @"privateFrameworksPath", @"sharedFrameworksPath", @"sharedSupportPath",
             @"builtInPlugInsPath"
         ]) {
        bundle_hook_path(NSSelectorFromString(name));
    }
    hook(bundle, @selector(executablePath), false, ^id(IMP original, bool guest) {
        return ^NSString *(id self) {
            if (is_main_bundle(self)) {
                char path[PATH_MAX];
                uint32_t size = sizeof(path);
                NSString *executable = _NSGetExecutablePath(path, &size) == 0 ? @(path) : nil;
                return guest ? executable : host_path(executable, true);
            }
            NSString *result = ((NSString * (*)(id, SEL)) original)(self, @selector(executablePath));
            return guest ? guest_path(result) : result;
        };
    });
    hook(bundle, @selector(executableURL), false, ^id(IMP original, bool guest) {
        return ^NSURL *(id self) {
            if (is_main_bundle(self)) {
                return CFBridgingRelease(CFBundleCopyExecutableURL(CFBundleGetMainBundle()));
            }
            return ((NSURL * (*)(id, SEL)) original)(self, @selector(executableURL));
        };
    });
    hook(bundle, @selector(pathForAuxiliaryExecutable:), false, ^id(IMP original, bool guest) {
        return ^NSString *(id self, NSString *name) {
            NSString *result = ((NSString * (*)(id, SEL, NSString *)) original)(
                self, @selector(pathForAuxiliaryExecutable:), name);
            return guest ? guest_path(result) : result;
        };
    });
    for (NSString *name in @[ @"pathForResource:ofType:", @"pathsForResourcesOfType:inDirectory:" ]) {
        SEL selector = NSSelectorFromString(name);
        hook(bundle, selector, false, ^id(IMP original, bool guest) {
            return ^id(id self, NSString *first, NSString *second) {
                id result = ((id(*)(id, SEL, NSString *, NSString *))original)(self, selector, first, second);
                if (!guest) {
                    return result;
                }
                return [result isKindOfClass:NSArray.class] ? guest_paths(result) : guest_path(result);
            };
        });
    }
    hook(bundle, @selector(pathForResource:ofType:inDirectory:), false, ^id(IMP original, bool guest) {
        return ^NSString *(id self, NSString *name, NSString *type, NSString *directory) {
            NSString *result = ((NSString * (*)(id, SEL, NSString *, NSString *, NSString *)) original)(
                self, @selector(pathForResource:ofType:inDirectory:), name, type, directory);
            return guest ? guest_path(result) : result;
        };
    });
    hook(bundle, @selector(pathForResource:ofType:inDirectory:forLocalization:), false, ^id(IMP original, bool guest) {
        return ^NSString *(id self, NSString *name, NSString *type, NSString *directory, NSString *localization) {
            NSString *result = ((NSString * (*)(id, SEL, NSString *, NSString *, NSString *, NSString *)) original)(
                self, @selector(pathForResource:ofType:inDirectory:forLocalization:), name, type, directory,
                localization);
            return guest ? guest_path(result) : result;
        };
    });
    hook(bundle, @selector(pathsForResourcesOfType:inDirectory:forLocalization:), false, ^id(IMP original, bool guest) {
        return ^NSArray *(id self, NSString *type, NSString *directory, NSString *localization) {
            NSArray *result = ((NSArray * (*)(id, SEL, NSString *, NSString *, NSString *)) original)(
                self, @selector(pathsForResourcesOfType:inDirectory:forLocalization:), type, directory, localization);
            return guest ? guest_paths(result) : result;
        };
    });

    // The main bundle of a guest describes its executable.
    for (NSString *name in @[ @"infoDictionary", @"localizedInfoDictionary" ]) {
        SEL selector = NSSelectorFromString(name);
        hook(bundle, selector, false, ^id(IMP original, bool guest) {
            return ^NSDictionary *(id self) {
                return is_main_bundle(self) ? (__bridge NSDictionary *)CFBundleGetInfoDictionary(CFBundleGetMainBundle())
                                            : ((NSDictionary * (*)(id, SEL)) original)(self, selector);
            };
        });
    }
    hook(bundle, @selector(bundleIdentifier), false, ^id(IMP original, bool guest) {
        return ^NSString *(id self) {
            return is_main_bundle(self) ? (__bridge NSString *)CFBundleGetIdentifier(CFBundleGetMainBundle())
                                        : ((NSString * (*)(id, SEL)) original)(self, @selector(bundleIdentifier));
        };
    });
    hook(bundle, @selector(objectForInfoDictionaryKey:), false, ^id(IMP original, bool guest) {
        return ^id(id self, NSString *key) {
            return is_main_bundle(self)
                       ? (__bridge id)CFBundleGetValueForInfoDictionaryKey(CFBundleGetMainBundle(), (__bridge CFStringRef)key)
                       : ((id(*)(id, SEL, NSString *))original)(self, @selector(objectForInfoDictionaryKey:), key);
        };
    });

    // Executables of the container load into the process, not into the host.
    hook(bundle, @selector(loadAndReturnError:), false, ^id(IMP original, bool guest) {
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
    hook(bundle, @selector(load), false, ^id(IMP original, bool guest) {
        return ^BOOL(id self) {
            if (!in_container(host_executable_of(self))) {
                return ((BOOL(*)(id, SEL))original)(self, @selector(load));
            }
            return CFBundleLoadExecutable(cf_bundle(self));
        };
    });
    hook(bundle, @selector(isLoaded), false, ^id(IMP original, bool guest) {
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
    hook(bundle, @selector(principalClass), false, ^id(IMP original, bool guest) {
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
    hook(bundle, @selector(classNamed:), false, ^id(IMP original, bool guest) {
        return ^Class(id self, NSString *name) {
            if (!in_container(host_executable_of(self))) {
                return ((Class(*)(id, SEL, NSString *))original)(self, @selector(classNamed:), name);
            }
            return CFBundleLoadExecutable(cf_bundle(self)) ? NSClassFromString(name) : Nil;
        };
    });
}
