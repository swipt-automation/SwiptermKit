#import "darwin_foundation.h"

#include "darwin_libc.h"

#import <dispatch/dispatch.h>
#import <dlfcn.h>
#import <mach-o/dyld.h>
#import <mach-o/getsect.h>
#import <objc/runtime.h>

pid_t shim_getpid(void);
uid_t shim_geteuid(void);
struct passwd *shim_getpwuid(uid_t uid);
struct passwd *shim_getpwnam(const char *name);

// MARK: - Callers

// The Swift overlay of Foundation on hosts where Foundation itself is not written in Swift.
static uintptr_t overlay_start, overlay_end;

static void overlay_find(void) {
    for (uint32_t index = 0; index < _dyld_image_count(); ++index) {
        const char *name = _dyld_get_image_name(index);
        const char *leaf = strrchr(name, '/');
        if (leaf == nullptr || strcmp(leaf + 1, "libswiftFoundation.dylib") != 0) {
            continue;
        }
        unsigned long size = 0;
        const struct mach_header_64 *header = (const void *)_dyld_get_image_header(index);
        uint8_t *text = getsegmentdata(header, "__TEXT", &size);
        overlay_start = (uintptr_t)text;
        overlay_end = (uintptr_t)text + size;
        return;
    }
}

bool darwin_objc_guest_code(const void *address) {
    uintptr_t value = (uintptr_t)address;
    return darwin_exec_contains(value) || (value >= overlay_start && value < overlay_end) ||
           darwin_interp_return_address(value);
}

// MARK: - Hooks

void darwin_hook(Class cls, SEL selector, bool class_method, darwin_hook_factory factory) {
    Class target = class_method ? object_getClass(cls) : cls;
    if (target == Nil) {
        return;
    }
    Method method = class_getInstanceMethod(target, selector);
    Class superclass = class_getSuperclass(target);
    if (method == nullptr || (superclass != Nil && class_getInstanceMethod(superclass, selector) == method)) {
        return;
    }
    IMP original = method_getImplementation(method);
    method_setImplementation(method, imp_implementationWithBlock(factory(original)));
}

void darwin_hook_cluster(NSArray<Class> *classes, SEL selector, bool class_method, darwin_hook_factory factory) {
    for (Class cls in classes) {
        darwin_hook(cls, selector, class_method, factory);
    }
}

NSArray<Class> *darwin_cluster(Class cls, Class mutable_class) {
    NSMutableArray<Class> *classes = [NSMutableArray array];
    for (Class root in @[ cls, mutable_class ?: cls ]) {
        if (![classes containsObject:root]) {
            [classes addObject:root];
        }
        Class placeholder = object_getClass([root alloc]);
        if (placeholder != Nil && ![classes containsObject:placeholder]) {
            [classes addObject:placeholder];
        }
    }
    return classes;
}

void darwin_hook_alloc(Class cls, Class replacement) {
    Class meta = object_getClass(cls);
    SEL selector = @selector(allocWithZone:);
    Method method = class_getInstanceMethod(meta, selector);
    IMP original = method_getImplementation(method);
    IMP hook = imp_implementationWithBlock(^void *(Class self, NSZone *zone) {
        Class target = self == cls && DARWIN_GUEST_THREAD() ? replacement : self;
        return ((void *(*)(Class, SEL, NSZone *))original)(target, selector, zone);
    });
    if (!class_addMethod(meta, selector, hook, method_getTypeEncoding(method))) {
        method_setImplementation(method, hook);
    }
}

// MARK: - Paths

const char *darwin_host_cpath(const char *path, bool follow, char host[PATH_MAX]) {
    if (path == nullptr || path[0] == '\0') {
        return path;
    }
    bool translated = follow ? darwin_path_to_host(path, host) : darwin_path_to_host_nofollow(path, host);
    return translated ? host : path;
}

NSString *darwin_host_path(NSString *path, bool follow) {
    if (![path isKindOfClass:NSString.class] || path.length == 0) {
        return path;
    }
    const char *guest = path.UTF8String;
    char host[PATH_MAX];
    const char *translated = darwin_host_cpath(guest, follow, host);
    return translated == guest || strcmp(translated, guest) == 0 ? path : @(translated);
}

NSString *darwin_guest_path(NSString *host) {
    if (![host isKindOfClass:NSString.class] || ![host hasPrefix:@"/"]) {
        return host;
    }
    char guest[DARWIN_PATH_MAX];
    darwin_path_to_guest(host.UTF8String, guest);
    return strcmp(guest, host.UTF8String) == 0 ? host : @(guest);
}

NSArray *darwin_guest_paths(NSArray *hosts) {
    if (![hosts isKindOfClass:NSArray.class]) {
        return hosts;
    }
    NSMutableArray *guests = [NSMutableArray arrayWithCapacity:hosts.count];
    for (id host in hosts) {
        [guests addObject:darwin_guest_path(host)];
    }
    return guests;
}

NSURL *darwin_host_url(NSString *path, BOOL directory) {
    return [NSURL fileURLWithPath:darwin_host_path(path, true) isDirectory:directory];
}

// MARK: - Process state

@implementation DarwinProcessState

- (void)dealloc {
    if (_mainCFBundle != nullptr) {
        CFRelease(_mainCFBundle);
    }
}

@end

static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;

static NSString *bundle_path_of_executable(NSString *executable) {
    NSArray<NSString *> *components = executable.pathComponents;
    NSUInteger count = components.count;
    // X.app/Contents/MacOS/X and the like.
    if (count >= 4 && [components[count - 2] isEqualToString:@"MacOS"] &&
        [components[count - 3] isEqualToString:@"Contents"]) {
        return [NSString pathWithComponents:[components subarrayWithRange:NSMakeRange(0, count - 3)]];
    }
    return executable.stringByDeletingLastPathComponent;
}

static void state_prepare(DarwinProcessState *state, darwin_domain *domain) {
    NSString *executable = domain->main_image == nullptr ? @"/" : @(domain->main_image->path);
    state.executablePath = executable;
    state.bundlePath = bundle_path_of_executable(executable);
    NSString *host_bundle = darwin_host_path(state.bundlePath, true);
    NSURL *bundle_url = [NSURL fileURLWithPath:host_bundle isDirectory:YES];
    NSURL *executable_url = [NSURL fileURLWithPath:darwin_host_path(executable, true) isDirectory:NO];
    state.mainBundle = [NSBundle bundleWithPath:host_bundle];
    state.mainCFBundle = CFBundleCreate(nullptr, (__bridge CFURLRef)bundle_url);
    BOOL bundle = ![state.bundlePath isEqualToString:executable.stringByDeletingLastPathComponent];
    CFDictionaryRef info =
        CFBundleCopyInfoDictionaryForURL((__bridge CFURLRef)(bundle ? bundle_url : executable_url));
    state.infoDictionary = info == nullptr ? @{} : CFBridgingRelease(info);
    state.processName = executable.lastPathComponent;
    state.loadedBundles = [NSMutableDictionary dictionary];
}

DarwinProcessState *darwin_objc_state(void) {
    darwin_process *process = darwin_process_current();
    if (process == nullptr) {
        return nil;
    }
    pthread_mutex_lock(&state_lock);
    DarwinProcessState *state = (__bridge DarwinProcessState *)(void *)process->foundation;
    bool created = state == nil;
    if (created) {
        state = [DarwinProcessState new];
        state.process = darwin_context_current();
        process->foundation = (__bridge_retained void *)state;
    }
    pthread_mutex_unlock(&state_lock);
    if (created) {
        state_prepare(state, process->domain);
    }
    return state;
}

void darwin_foundation_process_exit(darwin_process *process) {
    darwin_foundation_defaults_flush();
    pthread_mutex_lock(&state_lock);
    void *state = process->foundation;
    process->foundation = nullptr;
    pthread_mutex_unlock(&state_lock);
    if (state != nullptr) {
        CFBridgingRelease(state);
    }
}

// MARK: - Users and directories

static struct passwd *current_passwd(void) {
    return shim_getpwuid(shim_geteuid());
}

NSString *darwin_guest_home(void) {
    const char *fixed = darwin_getenv("CFFIXED_USER_HOME");
    if (fixed != nullptr && fixed[0] == '/') {
        return @(fixed);
    }
    struct passwd *entry = current_passwd();
    if (entry != nullptr && entry->pw_dir != nullptr) {
        return @(entry->pw_dir);
    }
    const char *home = darwin_getenv("HOME");
    return home != nullptr ? @(home) : @"/var/root";
}

NSString *darwin_guest_user_name(void) {
    struct passwd *entry = current_passwd();
    return entry != nullptr && entry->pw_name != nullptr ? @(entry->pw_name) : @"root";
}

static NSString *guest_full_user_name(void) {
    struct passwd *entry = current_passwd();
    return entry != nullptr && entry->pw_gecos != nullptr && entry->pw_gecos[0] != '\0' ? @(entry->pw_gecos)
                                                                                         : darwin_guest_user_name();
}

NSString *darwin_guest_temporary_directory(void) {
    char path[DARWIN_PATH_MAX];
    if (darwin_confstr_user(_CS_DARWIN_USER_TEMP_DIR, path, sizeof(path)) != 0) {
        return @(path);
    }
    return @"/tmp/";
}

typedef struct {
    NSSearchPathDirectory directory;
    // Paths in the user, local, network and system domains, nullptr where the domain has none.
    const char *paths[4];
} search_path;

static const search_path search_paths[] = {
    {NSApplicationDirectory, {"~/Applications", "/Applications", "/Network/Applications", "/System/Applications"}},
    {NSDemoApplicationDirectory,
     {"~/Applications/Demos", "/Applications/Demos", "/Network/Applications/Demos", "/System/Applications/Demos"}},
    {NSDeveloperApplicationDirectory,
     {"~/Developer/Applications", "/Developer/Applications", "/Network/Developer/Applications",
      "/Developer/Applications"}},
    {NSAdminApplicationDirectory,
     {"~/Applications/Utilities", "/Applications/Utilities", "/Network/Applications/Utilities",
      "/System/Applications/Utilities"}},
    {NSLibraryDirectory, {"~/Library", "/Library", "/Network/Library", "/System/Library"}},
    {NSDeveloperDirectory, {"~/Developer", "/Developer", "/Network/Developer", "/Developer"}},
    {NSUserDirectory, {nullptr, "/Users", "/Network/Users", nullptr}},
    {NSDocumentationDirectory,
     {"~/Library/Documentation", "/Library/Documentation", "/Network/Library/Documentation",
      "/System/Library/Documentation"}},
    {NSDocumentDirectory, {"~/Documents", nullptr, nullptr, nullptr}},
    {NSCoreServiceDirectory, {nullptr, nullptr, nullptr, "/System/Library/CoreServices"}},
    {NSAutosavedInformationDirectory, {"~/Library/Autosave Information", nullptr, nullptr, nullptr}},
    {NSDesktopDirectory, {"~/Desktop", nullptr, nullptr, nullptr}},
    {NSCachesDirectory, {"~/Library/Caches", "/Library/Caches", nullptr, "/System/Library/Caches"}},
    {NSApplicationSupportDirectory,
     {"~/Library/Application Support", "/Library/Application Support", "/Network/Library/Application Support",
      nullptr}},
    {NSDownloadsDirectory, {"~/Downloads", nullptr, nullptr, nullptr}},
    {NSInputMethodsDirectory,
     {"~/Library/Input Methods", "/Library/Input Methods", "/Network/Library/Input Methods",
      "/System/Library/Input Methods"}},
    {NSMoviesDirectory, {"~/Movies", nullptr, nullptr, nullptr}},
    {NSMusicDirectory, {"~/Music", nullptr, nullptr, nullptr}},
    {NSPicturesDirectory, {"~/Pictures", nullptr, nullptr, nullptr}},
    {NSPrinterDescriptionDirectory, {nullptr, nullptr, nullptr, "/System/Library/Printers/PPDs"}},
    {NSSharedPublicDirectory, {"~/Public", nullptr, nullptr, nullptr}},
    {NSPreferencePanesDirectory,
     {"~/Library/PreferencePanes", "/Library/PreferencePanes", nullptr, "/System/Library/PreferencePanes"}},
    {NSTrashDirectory, {"~/.Trash", nullptr, nullptr, nullptr}},
};

static void search_paths_append(NSMutableArray<NSString *> *result, NSSearchPathDirectory directory,
                                NSUInteger domains, BOOL expand_tilde) {
    if (directory == NSAllApplicationsDirectory) {
        for (NSSearchPathDirectory each = NSApplicationDirectory; each <= NSAdminApplicationDirectory; ++each) {
            search_paths_append(result, each, domains, expand_tilde);
        }
        return;
    }
    if (directory == NSAllLibrariesDirectory) {
        search_paths_append(result, NSLibraryDirectory, domains, expand_tilde);
        search_paths_append(result, NSDeveloperDirectory, domains, expand_tilde);
        return;
    }
    NSString *home = nil;
    for (size_t index = 0; index < sizeof(search_paths) / sizeof(search_paths[0]); ++index) {
        if (search_paths[index].directory != directory) {
            continue;
        }
        for (int domain = 0; domain < 4; ++domain) {
            const char *path = search_paths[index].paths[domain];
            if ((domains & (1U << domain)) == 0 || path == nullptr) {
                continue;
            }
            NSString *string = @(path);
            if (path[0] == '~' && expand_tilde) {
                home = home ?: darwin_guest_home();
                string = [home stringByAppendingString:[string substringFromIndex:1]];
            }
            if (![result containsObject:string]) {
                [result addObject:string];
            }
        }
    }
}

NSArray<NSString *> *darwin_guest_search_paths(NSUInteger directory, NSUInteger domains, BOOL expand_tilde) {
    NSMutableArray<NSString *> *result = [NSMutableArray array];
    search_paths_append(result, directory, domains, expand_tilde);
    return result;
}

static NSString *ns_home_directory(void) {
    return darwin_guest_home();
}
DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_NSHomeDirectory", ns_home_directory)

static NSString *ns_home_directory_for_user(NSString *name) {
    if (name == nil || [name isEqualToString:darwin_guest_user_name()]) {
        return darwin_guest_home();
    }
    struct passwd *entry = shim_getpwnam(name.UTF8String);
    return entry != nullptr && entry->pw_dir != nullptr ? @(entry->pw_dir) : nil;
}
DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_NSHomeDirectoryForUser", ns_home_directory_for_user)

static NSString *ns_temporary_directory(void) {
    return darwin_guest_temporary_directory();
}
DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_NSTemporaryDirectory", ns_temporary_directory)

static NSString *ns_user_name(void) {
    return darwin_guest_user_name();
}
DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_NSUserName", ns_user_name)

static NSString *ns_full_user_name(void) {
    return guest_full_user_name();
}
DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_NSFullUserName", ns_full_user_name)

static NSString *ns_open_step_root_directory(void) {
    return @"/";
}
DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_NSOpenStepRootDirectory", ns_open_step_root_directory)

static NSArray<NSString *> *ns_search_path(NSSearchPathDirectory directory, NSSearchPathDomainMask domains,
                                           BOOL expand_tilde) {
    return darwin_guest_search_paths(directory, domains, expand_tilde);
}
DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_NSSearchPathForDirectoriesInDomains", ns_search_path)

static CFURLRef cf_copy_home_directory_url(void) {
    return (__bridge_retained CFURLRef)darwin_host_url(darwin_guest_home(), YES);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFCopyHomeDirectoryURL", cf_copy_home_directory_url)

static CFURLRef cf_copy_home_directory_url_for_user(CFStringRef name) {
    NSString *home = ns_home_directory_for_user((__bridge NSString *)name);
    return home == nil ? nullptr : (__bridge_retained CFURLRef)darwin_host_url(home, YES);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFCopyHomeDirectoryURLForUser", cf_copy_home_directory_url_for_user)

// MARK: - Availability

// Swift availability checks compare against the release whose interfaces the host libraries provide.
static bool swift_os_version_at_least(intptr_t major, intptr_t minor, intptr_t patch) {
    uint32_t version = darwin_identity_current()->abi_version;
    return version >= ((uint32_t)major << 16 | (uint32_t)minor << 8 | (uint32_t)patch);
}
DARWIN_OVERRIDE(DARWIN_LIBSWIFT_CORE, "_$ss26_stdlib_isOSVersionAtLeastyBi1_Bw_BwBwtF", swift_os_version_at_least)

static bool swift_os_or_variant_version_at_least(intptr_t major, intptr_t minor, intptr_t patch,
                                                 intptr_t variant_major, intptr_t variant_minor,
                                                 intptr_t variant_patch) {
    (void)variant_major, (void)variant_minor, (void)variant_patch;
    return swift_os_version_at_least(major, minor, patch);
}
DARWIN_OVERRIDE(DARWIN_LIBSWIFT_CORE, "_$ss042_stdlib_isOSVersionAtLeastOrVariantVersiondE0yBi1_Bw_BwBwBwBwBwtF",
                swift_os_or_variant_version_at_least)

// MARK: - Process info

static NSOperatingSystemVersion abi_version(void) {
    uint32_t version = darwin_identity_current()->abi_version;
    return (NSOperatingSystemVersion){version >> 16, (version >> 8) & 0xFF, version & 0xFF};
}

static void process_info_init(void) {
    NSArray<Class> *classes = @[ NSProcessInfo.class, object_getClass(NSProcessInfo.processInfo) ];
    darwin_hook_cluster(classes, @selector(arguments), false, ^id(IMP original) {
        return ^NSArray *(id self) {
            if (!DARWIN_GUEST_THREAD()) {
                return ((NSArray * (*)(id, SEL)) original)(self, @selector(arguments));
            }
            darwin_libc *libc = darwin_libc_current();
            NSMutableArray *arguments = [NSMutableArray arrayWithCapacity:(NSUInteger)libc->argc];
            for (int index = 0; index < libc->argc; ++index) {
                NSString *argument = libc->argv[index] == nullptr ? nil : @(libc->argv[index]);
                [arguments addObject:argument ?: @""];
            }
            return arguments;
        };
    });
    darwin_hook_cluster(classes, @selector(environment), false, ^id(IMP original) {
        return ^NSDictionary *(id self) {
            if (!DARWIN_GUEST_THREAD()) {
                return ((NSDictionary * (*)(id, SEL)) original)(self, @selector(environment));
            }
            NSMutableDictionary *environment = [NSMutableDictionary dictionary];
            for (char **entry = darwin_libc_current()->environ; entry != nullptr && *entry != nullptr; ++entry) {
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
    darwin_hook_cluster(classes, @selector(processIdentifier), false, ^id(IMP original) {
        return ^int(id self) {
            return DARWIN_GUEST_THREAD() ? shim_getpid()
                                         : ((int (*)(id, SEL))original)(self, @selector(processIdentifier));
        };
    });
    darwin_hook_cluster(classes, @selector(processName), false, ^id(IMP original) {
        return ^NSString *(id self) {
            DarwinProcessState *state = darwin_objc_state();
            return state != nil ? state.processName
                                : ((NSString * (*)(id, SEL)) original)(self, @selector(processName));
        };
    });
    darwin_hook_cluster(classes, @selector(setProcessName:), false, ^id(IMP original) {
        return ^(id self, NSString *name) {
            DarwinProcessState *state = darwin_objc_state();
            if (state != nil) {
                state.processName = name;
            } else {
                ((void (*)(id, SEL, NSString *))original)(self, @selector(setProcessName:), name);
            }
        };
    });
    darwin_hook_cluster(classes, @selector(hostName), false, ^id(IMP original) {
        return ^NSString *(id self) {
            darwin_process *process = darwin_process_current();
            return process != nullptr ? @(process->container->hostname)
                                      : ((NSString * (*)(id, SEL)) original)(self, @selector(hostName));
        };
    });
    darwin_hook_cluster(classes, @selector(operatingSystemVersion), false, ^id(IMP original) {
        return ^NSOperatingSystemVersion(id self) {
            return DARWIN_GUEST_THREAD() ? abi_version()
                                         : ((NSOperatingSystemVersion(*)(id, SEL))original)(
                                               self, @selector(operatingSystemVersion));
        };
    });
    darwin_hook_cluster(classes, @selector(operatingSystemVersionString), false, ^id(IMP original) {
        return ^NSString *(id self) {
            if (!DARWIN_GUEST_THREAD()) {
                return ((NSString * (*)(id, SEL)) original)(self, @selector(operatingSystemVersionString));
            }
            NSOperatingSystemVersion version = abi_version();
            return [NSString stringWithFormat:@"Version %ld.%ld.%ld (Build %s)", (long)version.majorVersion,
                                              (long)version.minorVersion, (long)version.patchVersion,
                                              darwin_identity_current()->build_version];
        };
    });
    darwin_hook_cluster(classes, @selector(isOperatingSystemAtLeastVersion:), false, ^id(IMP original) {
        return ^BOOL(id self, NSOperatingSystemVersion version) {
            if (!DARWIN_GUEST_THREAD()) {
                return ((BOOL(*)(id, SEL, NSOperatingSystemVersion))original)(
                    self, @selector(isOperatingSystemAtLeastVersion:), version);
            }
            return swift_os_version_at_least(version.majorVersion, version.minorVersion, version.patchVersion);
        };
    });
    for (NSString *name in @[ @"isMacCatalystApp", @"isiOSAppOnMac" ]) {
        SEL selector = NSSelectorFromString(name);
        darwin_hook_cluster(classes, selector, false, ^id(IMP original) {
            return ^BOOL(id self) {
                return DARWIN_GUEST_THREAD() ? NO : ((BOOL(*)(id, SEL))original)(self, selector);
            };
        });
    }
    darwin_hook_cluster(classes, NSSelectorFromString(@"userName"), false, ^id(IMP original) {
        return ^NSString *(id self) {
            return DARWIN_GUEST_THREAD() ? darwin_guest_user_name()
                                         : ((NSString * (*)(id, SEL)) original)(self, NSSelectorFromString(@"userName"));
        };
    });
    darwin_hook_cluster(classes, NSSelectorFromString(@"fullUserName"), false, ^id(IMP original) {
        return ^NSString *(id self) {
            return DARWIN_GUEST_THREAD()
                       ? guest_full_user_name()
                       : ((NSString * (*)(id, SEL)) original)(self, NSSelectorFromString(@"fullUserName"));
        };
    });
}

// MARK: - Loading

darwin_image *darwin_objc_load_image(NSString *guest_path, NSError **error) {
    char *message = nullptr;
    darwin_image *image = darwin_load_library(darwin_domain_current(), guest_path.UTF8String, &message);
    if (image == nullptr && error != nullptr) {
        NSString *reason = message != nullptr ? @(message) : @"cannot load the executable";
        *error = [NSError errorWithDomain:NSCocoaErrorDomain
                                     code:NSExecutableLoadError
                                 userInfo:@{NSFilePathErrorKey : guest_path, NSLocalizedFailureReasonErrorKey : reason}];
    }
    free(message);
    return image;
}

// The guest path of a host executable that a container shows, or nil for a host library.
static NSString *container_executable(NSString *host) {
    if (host == nil) {
        return nil;
    }
    NSString *guest = darwin_guest_path(host);
    return [guest isEqualToString:host] ? nil : guest;
}

static darwin_image *loaded_image(DarwinProcessState *state, NSString *bundle_path) {
    @synchronized(state) {
        return (darwin_image *)state.loadedBundles[bundle_path].pointerValue;
    }
}

static darwin_image *load_bundle(DarwinProcessState *state, NSString *bundle_path, NSString *host_executable,
                                 NSError **error) {
    darwin_image *image = loaded_image(state, bundle_path);
    if (image != nullptr) {
        return image;
    }
    NSString *guest = container_executable(host_executable);
    image = guest == nil ? nullptr : darwin_objc_load_image(guest, error);
    if (image != nullptr) {
        @synchronized(state) {
            state.loadedBundles[bundle_path] = [NSValue valueWithPointer:image];
        }
    }
    return image;
}

// MARK: - Bundles

static IMP bundle_executable_path;
static IMP bundle_bundle_path;

static NSString *host_executable_of(NSBundle *bundle) {
    return ((NSString * (*)(id, SEL)) bundle_executable_path)(bundle, @selector(executablePath));
}

static NSString *host_bundle_path_of(NSBundle *bundle) {
    return ((NSString * (*)(id, SEL)) bundle_bundle_path)(bundle, @selector(bundlePath));
}

static bool is_main_bundle(DarwinProcessState *state, id bundle) {
    return state != nil && bundle == state.mainBundle;
}

// Accessors that return a path or an array of paths.
static void bundle_hook_path(SEL selector) {
    darwin_hook(NSBundle.class, selector, false, ^id(IMP original) {
        return ^id(id self) {
            id result = ((id(*)(id, SEL))original)(self, selector);
            return DARWIN_GUEST_CALLER() ? darwin_guest_path(result) : result;
        };
    });
}

static void bundles_init(void) {
    Class bundle = NSBundle.class;
    bundle_executable_path = method_getImplementation(class_getInstanceMethod(bundle, @selector(executablePath)));
    bundle_bundle_path = method_getImplementation(class_getInstanceMethod(bundle, @selector(bundlePath)));
    darwin_hook(bundle, @selector(mainBundle), true, ^id(IMP original) {
        return ^NSBundle *(id self) {
            DarwinProcessState *state = darwin_objc_state();
            return state != nil ? state.mainBundle : ((NSBundle * (*)(id, SEL)) original)(self, @selector(mainBundle));
        };
    });
    darwin_hook(bundle, @selector(bundleWithPath:), true, ^id(IMP original) {
        return ^NSBundle *(id self, NSString *path) {
            NSString *host = DARWIN_GUEST_CALLER() ? darwin_host_path(path, true) : path;
            return ((NSBundle * (*)(id, SEL, NSString *)) original)(self, @selector(bundleWithPath:), host);
        };
    });
    darwin_hook(bundle, @selector(initWithPath:), false, ^id(IMP original) {
        return ^void *(void *self, NSString *path) {
            NSString *host = DARWIN_GUEST_CALLER() ? darwin_host_path(path, true) : path;
            return ((void *(*)(void *, SEL, NSString *))original)(self, @selector(initWithPath:), host);
        };
    });
    darwin_hook(bundle, @selector(pathForResource:ofType:inDirectory:), true, ^id(IMP original) {
        return ^NSString *(id self, NSString *name, NSString *type, NSString *directory) {
            bool guest = DARWIN_GUEST_CALLER();
            NSString *result = ((NSString * (*)(id, SEL, NSString *, NSString *, NSString *)) original)(
                self, @selector(pathForResource:ofType:inDirectory:), name, type,
                guest ? darwin_host_path(directory, true) : directory);
            return guest ? darwin_guest_path(result) : result;
        };
    });
    darwin_hook(bundle, @selector(pathsForResourcesOfType:inDirectory:), true, ^id(IMP original) {
        return ^NSArray *(id self, NSString *type, NSString *directory) {
            bool guest = DARWIN_GUEST_CALLER();
            NSArray *result = ((NSArray * (*)(id, SEL, NSString *, NSString *)) original)(
                self, @selector(pathsForResourcesOfType:inDirectory:), type,
                guest ? darwin_host_path(directory, true) : directory);
            return guest ? darwin_guest_paths(result) : result;
        };
    });
    for (NSString *name in @[
             @"bundlePath", @"resourcePath", @"privateFrameworksPath", @"sharedFrameworksPath", @"sharedSupportPath",
             @"builtInPlugInsPath"
         ]) {
        bundle_hook_path(NSSelectorFromString(name));
    }
    darwin_hook(bundle, @selector(executablePath), false, ^id(IMP original) {
        return ^NSString *(id self) {
            DarwinProcessState *state = DARWIN_GUEST_THREAD() ? darwin_objc_state() : nil;
            bool guest = DARWIN_GUEST_CALLER();
            if (is_main_bundle(state, self)) {
                return guest ? state.executablePath : darwin_host_path(state.executablePath, true);
            }
            NSString *result = ((NSString * (*)(id, SEL)) original)(self, @selector(executablePath));
            return guest ? darwin_guest_path(result) : result;
        };
    });
    darwin_hook(bundle, @selector(executableURL), false, ^id(IMP original) {
        return ^NSURL *(id self) {
            DarwinProcessState *state = DARWIN_GUEST_THREAD() ? darwin_objc_state() : nil;
            if (is_main_bundle(state, self)) {
                return darwin_host_url(state.executablePath, NO);
            }
            return ((NSURL * (*)(id, SEL)) original)(self, @selector(executableURL));
        };
    });
    darwin_hook(bundle, @selector(pathForAuxiliaryExecutable:), false, ^id(IMP original) {
        return ^NSString *(id self, NSString *name) {
            NSString *result = ((NSString * (*)(id, SEL, NSString *)) original)(
                self, @selector(pathForAuxiliaryExecutable:), name);
            return DARWIN_GUEST_CALLER() ? darwin_guest_path(result) : result;
        };
    });
    for (NSString *name in @[ @"pathForResource:ofType:", @"pathsForResourcesOfType:inDirectory:" ]) {
        SEL selector = NSSelectorFromString(name);
        darwin_hook(bundle, selector, false, ^id(IMP original) {
            return ^id(id self, NSString *first, NSString *second) {
                id result = ((id(*)(id, SEL, NSString *, NSString *))original)(self, selector, first, second);
                if (!DARWIN_GUEST_CALLER()) {
                    return result;
                }
                return [result isKindOfClass:NSArray.class] ? darwin_guest_paths(result) : darwin_guest_path(result);
            };
        });
    }
    darwin_hook(bundle, @selector(pathForResource:ofType:inDirectory:), false, ^id(IMP original) {
        return ^NSString *(id self, NSString *name, NSString *type, NSString *directory) {
            NSString *result = ((NSString * (*)(id, SEL, NSString *, NSString *, NSString *)) original)(
                self, @selector(pathForResource:ofType:inDirectory:), name, type, directory);
            return DARWIN_GUEST_CALLER() ? darwin_guest_path(result) : result;
        };
    });
    darwin_hook(bundle, @selector(pathForResource:ofType:inDirectory:forLocalization:), false, ^id(IMP original) {
        return ^NSString *(id self, NSString *name, NSString *type, NSString *directory, NSString *localization) {
            NSString *result = ((NSString * (*)(id, SEL, NSString *, NSString *, NSString *, NSString *)) original)(
                self, @selector(pathForResource:ofType:inDirectory:forLocalization:), name, type, directory,
                localization);
            return DARWIN_GUEST_CALLER() ? darwin_guest_path(result) : result;
        };
    });
    darwin_hook(bundle, @selector(pathsForResourcesOfType:inDirectory:forLocalization:), false, ^id(IMP original) {
        return ^NSArray *(id self, NSString *type, NSString *directory, NSString *localization) {
            NSArray *result = ((NSArray * (*)(id, SEL, NSString *, NSString *, NSString *)) original)(
                self, @selector(pathsForResourcesOfType:inDirectory:forLocalization:), type, directory, localization);
            return DARWIN_GUEST_CALLER() ? darwin_guest_paths(result) : result;
        };
    });

    // The main bundle of a guest describes its executable.
    darwin_hook(bundle, @selector(infoDictionary), false, ^id(IMP original) {
        return ^NSDictionary *(id self) {
            DarwinProcessState *state = DARWIN_GUEST_THREAD() ? darwin_objc_state() : nil;
            return is_main_bundle(state, self) ? state.infoDictionary
                                               : ((NSDictionary * (*)(id, SEL)) original)(self, @selector(infoDictionary));
        };
    });
    darwin_hook(bundle, @selector(localizedInfoDictionary), false, ^id(IMP original) {
        return ^NSDictionary *(id self) {
            DarwinProcessState *state = DARWIN_GUEST_THREAD() ? darwin_objc_state() : nil;
            return is_main_bundle(state, self)
                       ? state.infoDictionary
                       : ((NSDictionary * (*)(id, SEL)) original)(self, @selector(localizedInfoDictionary));
        };
    });
    darwin_hook(bundle, @selector(bundleIdentifier), false, ^id(IMP original) {
        return ^NSString *(id self) {
            DarwinProcessState *state = DARWIN_GUEST_THREAD() ? darwin_objc_state() : nil;
            return is_main_bundle(state, self) ? state.infoDictionary[(NSString *)kCFBundleIdentifierKey]
                                               : ((NSString * (*)(id, SEL)) original)(self, @selector(bundleIdentifier));
        };
    });
    darwin_hook(bundle, @selector(objectForInfoDictionaryKey:), false, ^id(IMP original) {
        return ^id(id self, NSString *key) {
            DarwinProcessState *state = DARWIN_GUEST_THREAD() ? darwin_objc_state() : nil;
            return is_main_bundle(state, self)
                       ? state.infoDictionary[key]
                       : ((id(*)(id, SEL, NSString *))original)(self, @selector(objectForInfoDictionaryKey:), key);
        };
    });

    // Executables of the container load into the process, not into the host.
    darwin_hook(bundle, @selector(loadAndReturnError:), false, ^id(IMP original) {
        return ^BOOL(id self, NSError **error) {
            DarwinProcessState *state = DARWIN_GUEST_THREAD() ? darwin_objc_state() : nil;
            NSString *executable = state == nil ? nil : host_executable_of(self);
            if (container_executable(executable) == nil) {
                return ((BOOL(*)(id, SEL, NSError **))original)(self, @selector(loadAndReturnError:), error);
            }
            return load_bundle(state, host_bundle_path_of(self), executable, error) != nullptr;
        };
    });
    darwin_hook(bundle, @selector(load), false, ^id(IMP original) {
        return ^BOOL(id self) {
            DarwinProcessState *state = DARWIN_GUEST_THREAD() ? darwin_objc_state() : nil;
            NSString *executable = state == nil ? nil : host_executable_of(self);
            if (container_executable(executable) == nil) {
                return ((BOOL(*)(id, SEL))original)(self, @selector(load));
            }
            return load_bundle(state, host_bundle_path_of(self), executable, nullptr) != nullptr;
        };
    });
    darwin_hook(bundle, @selector(isLoaded), false, ^id(IMP original) {
        return ^BOOL(id self) {
            DarwinProcessState *state = DARWIN_GUEST_THREAD() ? darwin_objc_state() : nil;
            if (state != nil && (is_main_bundle(state, self) || loaded_image(state, host_bundle_path_of(self)))) {
                return YES;
            }
            return ((BOOL(*)(id, SEL))original)(self, @selector(isLoaded));
        };
    });
    darwin_hook(bundle, @selector(principalClass), false, ^id(IMP original) {
        return ^Class(id self) {
            DarwinProcessState *state = DARWIN_GUEST_THREAD() ? darwin_objc_state() : nil;
            NSString *executable = state == nil ? nil : host_executable_of(self);
            if (container_executable(executable) == nil) {
                return ((Class(*)(id, SEL))original)(self, @selector(principalClass));
            }
            if (load_bundle(state, host_bundle_path_of(self), executable, nullptr) == nullptr) {
                return Nil;
            }
            NSString *name = [self objectForInfoDictionaryKey:@"NSPrincipalClass"];
            return [name isKindOfClass:NSString.class] ? NSClassFromString(name) : Nil;
        };
    });
    darwin_hook(bundle, @selector(classNamed:), false, ^id(IMP original) {
        return ^Class(id self, NSString *name) {
            DarwinProcessState *state = DARWIN_GUEST_THREAD() ? darwin_objc_state() : nil;
            NSString *executable = state == nil ? nil : host_executable_of(self);
            if (container_executable(executable) == nil) {
                return ((Class(*)(id, SEL, NSString *))original)(self, @selector(classNamed:), name);
            }
            return load_bundle(state, host_bundle_path_of(self), executable, nullptr) == nullptr
                       ? Nil
                       : NSClassFromString(name);
        };
    });
}

// MARK: - CFBundle

static DarwinProcessState *guest_state(void) {
    return DARWIN_GUEST_THREAD() ? darwin_objc_state() : nil;
}

static CFBundleRef cf_bundle_get_main_bundle(void) {
    DarwinProcessState *state = guest_state();
    return state != nil ? state.mainCFBundle : CFBundleGetMainBundle();
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFBundleGetMainBundle", cf_bundle_get_main_bundle)

static CFBundleRef cf_bundle_get_main_bundle_if_looks_like_bundle(void) {
    DarwinProcessState *state = guest_state();
    if (state == nil) {
        return nullptr;
    }
    return [state.bundlePath isEqualToString:state.executablePath.stringByDeletingLastPathComponent]
               ? nullptr
               : state.mainCFBundle;
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "__CFBundleGetMainBundleIfLooksLikeBundle", cf_bundle_get_main_bundle_if_looks_like_bundle)

static CFDictionaryRef cf_bundle_get_info_dictionary(CFBundleRef bundle) {
    DarwinProcessState *state = guest_state();
    return state != nil && bundle == state.mainCFBundle ? (__bridge CFDictionaryRef)state.infoDictionary
                                                         : CFBundleGetInfoDictionary(bundle);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFBundleGetInfoDictionary", cf_bundle_get_info_dictionary)

static CFTypeRef cf_bundle_get_value_for_info_dictionary_key(CFBundleRef bundle, CFStringRef key) {
    DarwinProcessState *state = guest_state();
    return state != nil && bundle == state.mainCFBundle
               ? (__bridge CFTypeRef)state.infoDictionary[(__bridge NSString *)key]
               : CFBundleGetValueForInfoDictionaryKey(bundle, key);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFBundleGetValueForInfoDictionaryKey", cf_bundle_get_value_for_info_dictionary_key)

static CFStringRef cf_bundle_get_identifier(CFBundleRef bundle) {
    DarwinProcessState *state = guest_state();
    return state != nil && bundle == state.mainCFBundle
               ? (__bridge CFStringRef)state.infoDictionary[(NSString *)kCFBundleIdentifierKey]
               : CFBundleGetIdentifier(bundle);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFBundleGetIdentifier", cf_bundle_get_identifier)

static CFURLRef cf_bundle_copy_executable_url(CFBundleRef bundle) {
    DarwinProcessState *state = guest_state();
    return state != nil && bundle == state.mainCFBundle
               ? (__bridge_retained CFURLRef)darwin_host_url(state.executablePath, NO)
               : CFBundleCopyExecutableURL(bundle);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFBundleCopyExecutableURL", cf_bundle_copy_executable_url)

static NSString *cf_bundle_path(CFBundleRef bundle) {
    CFURLRef url = CFBundleCopyBundleURL(bundle);
    NSString *path = url == nullptr ? nil : ((__bridge NSURL *)url).path;
    if (url != nullptr) {
        CFRelease(url);
    }
    return path;
}

static NSString *cf_bundle_executable(CFBundleRef bundle) {
    CFURLRef url = CFBundleCopyExecutableURL(bundle);
    NSString *path = url == nullptr ? nil : ((__bridge NSURL *)url).path;
    if (url != nullptr) {
        CFRelease(url);
    }
    return path;
}

// The guest image of a bundle of the container, loading it when `load` is set; nullptr for host bundles.
static darwin_image *cf_bundle_image(CFBundleRef bundle, bool load, bool *container, CFErrorRef *error) {
    DarwinProcessState *state = guest_state();
    *container = false;
    if (state == nil) {
        return nullptr;
    }
    if (bundle == state.mainCFBundle) {
        *container = true;
        return darwin_domain_current()->main_image;
    }
    NSString *executable = cf_bundle_executable(bundle);
    if (container_executable(executable) == nil) {
        return nullptr;
    }
    *container = true;
    NSString *path = cf_bundle_path(bundle);
    if (!load) {
        return loaded_image(state, path);
    }
    NSError *failure = nil;
    darwin_image *image = load_bundle(state, path, executable, &failure);
    if (image == nullptr && error != nullptr) {
        *error = (__bridge_retained CFErrorRef)failure;
    }
    return image;
}

static Boolean cf_bundle_load_executable_and_return_error(CFBundleRef bundle, CFErrorRef *error) {
    bool container;
    darwin_image *image = cf_bundle_image(bundle, true, &container, error);
    return container ? image != nullptr : CFBundleLoadExecutableAndReturnError(bundle, error);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFBundleLoadExecutableAndReturnError", cf_bundle_load_executable_and_return_error)

static Boolean cf_bundle_load_executable(CFBundleRef bundle) {
    bool container;
    darwin_image *image = cf_bundle_image(bundle, true, &container, nullptr);
    return container ? image != nullptr : CFBundleLoadExecutable(bundle);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFBundleLoadExecutable", cf_bundle_load_executable)

static Boolean cf_bundle_is_executable_loaded(CFBundleRef bundle) {
    bool container;
    darwin_image *image = cf_bundle_image(bundle, false, &container, nullptr);
    return container ? image != nullptr : CFBundleIsExecutableLoaded(bundle);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFBundleIsExecutableLoaded", cf_bundle_is_executable_loaded)

static void *image_symbol(darwin_image *image, CFStringRef name) {
    char symbol[512];
    symbol[0] = '_';
    if (!CFStringGetCString(name, symbol + 1, sizeof(symbol) - 1, kCFStringEncodingUTF8)) {
        return nullptr;
    }
    uintptr_t address;
    return darwin_image_lookup(image, symbol, &address) ? (void *)address : nullptr;
}

static void *cf_bundle_get_function_pointer_for_name(CFBundleRef bundle, CFStringRef name) {
    bool container;
    darwin_image *image = cf_bundle_image(bundle, true, &container, nullptr);
    if (!container) {
        return CFBundleGetFunctionPointerForName(bundle, name);
    }
    return image == nullptr ? nullptr : image_symbol(image, name);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFBundleGetFunctionPointerForName", cf_bundle_get_function_pointer_for_name)

static void *cf_bundle_get_data_pointer_for_name(CFBundleRef bundle, CFStringRef name) {
    bool container;
    darwin_image *image = cf_bundle_image(bundle, true, &container, nullptr);
    if (!container) {
        return CFBundleGetDataPointerForName(bundle, name);
    }
    return image == nullptr ? nullptr : image_symbol(image, name);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFBundleGetDataPointerForName", cf_bundle_get_data_pointer_for_name)

static void cf_bundle_get_function_pointers_for_names(CFBundleRef bundle, CFArrayRef names, void *pointers[]) {
    bool container;
    darwin_image *image = cf_bundle_image(bundle, true, &container, nullptr);
    if (!container) {
        CFBundleGetFunctionPointersForNames(bundle, names, pointers);
        return;
    }
    for (CFIndex index = 0; index < CFArrayGetCount(names); ++index) {
        pointers[index] = image == nullptr ? nullptr : image_symbol(image, CFArrayGetValueAtIndex(names, index));
    }
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFBundleGetFunctionPointersForNames", cf_bundle_get_function_pointers_for_names)

// MARK: - Images

static const char *const bundle_extensions[] = {
    ".framework", ".bundle", ".app", ".xpc", ".appex", ".plugin", ".xcplugin", ".ideplugin", ".dvtplugin",
    ".xctest", ".xcframework", ".kext", ".spplugin", ".mdimporter", ".qlgenerator",
};

// The guest path of the bundle whose executable `path` is, or nil.
static NSString *bundle_of_image(NSString *path) {
    NSArray<NSString *> *components = path.pathComponents;
    for (NSUInteger index = components.count - 1; index > 0; --index) {
        NSString *component = components[index - 1];
        for (size_t extension = 0; extension < sizeof(bundle_extensions) / sizeof(bundle_extensions[0]); ++extension) {
            if ([component hasSuffix:@(bundle_extensions[extension])]) {
                return [NSString pathWithComponents:[components subarrayWithRange:NSMakeRange(0, index)]];
            }
        }
    }
    return nil;
}

// Bundles of loaded guest images, which CFBundle and NSBundle find by identifier and by class.
static NSMutableSet<NSString *> *registered_bundles;
static NSMutableArray *bundle_objects;

void darwin_foundation_images_loaded(darwin_domain *domain, darwin_image *const *images, size_t count) {
    (void)domain;
    if (!DARWIN_GUEST_THREAD()) {
        return;
    }
    DarwinProcessState *state = darwin_objc_state();
    if (state.mainThread == nil && darwin_dispatch_is_main_thread()) {
        state.mainThread = NSThread.currentThread;
        state.mainRunLoop = NSRunLoop.currentRunLoop;
    }
    for (size_t index = 0; index < count; ++index) {
        NSString *bundle = bundle_of_image(@(images[index]->path));
        if (bundle == nil) {
            continue;
        }
        NSString *host = darwin_host_path(bundle, true);
        @synchronized(registered_bundles) {
            if ([registered_bundles containsObject:host]) {
                continue;
            }
            [registered_bundles addObject:host];
        }
        CFBundleRef created = CFBundleCreate(nullptr, (__bridge CFURLRef)[NSURL fileURLWithPath:host isDirectory:YES]);
        if (created != nullptr) {
            @synchronized(registered_bundles) {
                [bundle_objects addObject:CFBridgingRelease(created)];
            }
        }
    }
}

// MARK: - Global

void darwin_foundation_global_init(void) {
    overlay_find();
    registered_bundles = [NSMutableSet set];
    bundle_objects = [NSMutableArray array];
    process_info_init();
    bundles_init();
    darwin_foundation_paths_init();
    darwin_foundation_defaults_init();
    darwin_foundation_task_init();
    darwin_foundation_threads_init();
}
