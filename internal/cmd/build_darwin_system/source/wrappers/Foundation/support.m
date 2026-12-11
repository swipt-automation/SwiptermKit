#import "foundation.h"

#import <objc/runtime.h>
#include <pthread.h>
#include <pwd.h>
#include <unistd.h>

// MARK: - Hooks

void hook(Class cls, SEL selector, bool class_method, hook_factory factory) {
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
    id guest_caller = factory(original, true);
    id guest_thread = factory(original, false);
    swipterm_objc_route(target, selector, guest_caller == nil ? nullptr : imp_implementationWithBlock(guest_caller),
                        guest_thread == nil ? nullptr : imp_implementationWithBlock(guest_thread));
}

void hook_cluster(NSArray<Class> *classes, SEL selector, bool class_method, hook_factory factory) {
    for (Class cls in classes) {
        hook(cls, selector, class_method, factory);
    }
}

NSArray<Class> *cluster_classes(Class cls, Class mutable_class) {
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

void hook_alloc(Class cls, Class replacement) {
    Class meta = object_getClass(cls);
    SEL selector = @selector(allocWithZone:);
    IMP original = method_getImplementation(class_getInstanceMethod(meta, selector));
    IMP replaced = imp_implementationWithBlock(^void *(Class self, NSZone *zone) {
        return ((void *(*)(Class, SEL, NSZone *))original)(self == cls ? replacement : self, selector, zone);
    });
    swipterm_objc_route(meta, selector, replaced, replaced);
}

void redirect_class_methods(Class cls, Class replacement, NSArray<NSString *> *names) {
    for (NSString *name in names) {
        SEL selector = NSSelectorFromString(name);
        IMP target = class_getMethodImplementation(object_getClass(replacement), selector);
        hook(cls, selector, true, ^id(IMP original, bool guest) {
            (void)guest;
            return ^void *(Class self, void *a0, void *a1, void *a2, void *a3) {
                if (self == cls) {
                    return ((void *(*)(Class, SEL, void *, void *, void *, void *))target)(replacement, selector, a0,
                                                                                         a1, a2, a3);
                }
                return ((void *(*)(Class, SEL, void *, void *, void *, void *))original)(self, selector, a0, a1, a2,
                                                                                       a3);
            };
        });
    }
}

// MARK: - Paths

const char *host_cpath(const char *path, bool follow, char host[PATH_MAX]) {
    if (path == nullptr || path[0] == '\0') {
        return path;
    }
    return swipterm_path_to_host(path, host, follow) ? host : path;
}

NSString *host_path(NSString *path, bool follow) {
    if (![path isKindOfClass:NSString.class] || path.length == 0) {
        return path;
    }
    const char *guest = path.UTF8String;
    char host[PATH_MAX];
    const char *translated = host_cpath(guest, follow, host);
    return translated == guest || strcmp(translated, guest) == 0 ? path : @(translated);
}

NSString *guest_path(NSString *host) {
    if (![host isKindOfClass:NSString.class] || ![host hasPrefix:@"/"]) {
        return host;
    }
    char guest[PATH_MAX];
    swipterm_path_to_guest(host.UTF8String, guest);
    return strcmp(guest, host.UTF8String) == 0 ? host : @(guest);
}

NSArray *guest_paths(NSArray *hosts) {
    if (![hosts isKindOfClass:NSArray.class]) {
        return hosts;
    }
    NSMutableArray *guests = [NSMutableArray arrayWithCapacity:hosts.count];
    for (id host in hosts) {
        [guests addObject:guest_path(host)];
    }
    return guests;
}

NSURL *host_url(NSString *path, BOOL directory) {
    return [NSURL fileURLWithPath:host_path(path, true) isDirectory:directory];
}

// MARK: - Process objects

id process_object(NSString *key, id (^create)(void)) {
    id object = (__bridge id)swipterm_process_object((__bridge const void *)key, nullptr);
    if (object == nil) {
        id candidate = create();
        object = (__bridge id)swipterm_process_object((__bridge const void *)key, (__bridge const void *)candidate);
    }
    return object;
}

// MARK: - Users and directories

static struct passwd *current_passwd(void) {
    return getpwuid(geteuid());
}

NSString *guest_home(void) {
    const char *fixed = getenv("CFFIXED_USER_HOME");
    if (fixed != nullptr && fixed[0] == '/') {
        return @(fixed);
    }
    struct passwd *entry = current_passwd();
    if (entry != nullptr && entry->pw_dir != nullptr) {
        return @(entry->pw_dir);
    }
    const char *home = getenv("HOME");
    return home != nullptr ? @(home) : @"/var/root";
}

NSString *guest_user_name(void) {
    struct passwd *entry = current_passwd();
    return entry != nullptr && entry->pw_name != nullptr ? @(entry->pw_name) : @"root";
}

NSString *guest_full_user_name(void) {
    struct passwd *entry = current_passwd();
    return entry != nullptr && entry->pw_gecos != nullptr && entry->pw_gecos[0] != '\0' ? @(entry->pw_gecos)
                                                                                         : guest_user_name();
}

NSString *guest_temporary_directory(void) {
    char path[PATH_MAX];
    if (confstr(_CS_DARWIN_USER_TEMP_DIR, path, sizeof(path)) != 0) {
        return @(path);
    }
    return @"/tmp/";
}

NSString *expand_tilde(NSString *path) {
    if (![path hasPrefix:@"~"]) {
        return path;
    }
    NSRange slash = [path rangeOfString:@"/"];
    NSUInteger end = slash.location == NSNotFound ? path.length : slash.location;
    NSString *user = [path substringWithRange:NSMakeRange(1, end - 1)];
    NSString *home = guest_home();
    if (user.length > 0 && ![user isEqualToString:guest_user_name()]) {
        struct passwd *entry = getpwnam(user.UTF8String);
        if (entry == nullptr || entry->pw_dir == nullptr) {
            return path;
        }
        home = @(entry->pw_dir);
    }
    return [home stringByAppendingString:[path substringFromIndex:end]];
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
                                NSUInteger domains, BOOL expand) {
    if (directory == NSAllApplicationsDirectory) {
        for (NSSearchPathDirectory each = NSApplicationDirectory; each <= NSAdminApplicationDirectory; ++each) {
            search_paths_append(result, each, domains, expand);
        }
        return;
    }
    if (directory == NSAllLibrariesDirectory) {
        search_paths_append(result, NSLibraryDirectory, domains, expand);
        search_paths_append(result, NSDeveloperDirectory, domains, expand);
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
            if (path[0] == '~' && expand) {
                home = home ?: guest_home();
                string = [home stringByAppendingString:[string substringFromIndex:1]];
            }
            if (![result containsObject:string]) {
                [result addObject:string];
            }
        }
    }
}

NSArray<NSString *> *guest_search_paths(NSUInteger directory, NSUInteger domains, BOOL expand) {
    NSMutableArray<NSString *> *result = [NSMutableArray array];
    search_paths_append(result, directory, domains, expand);
    return result;
}

SWIPTERM_EXPORT NSString *NSHomeDirectory(void) {
    return guest_home();
}

SWIPTERM_EXPORT NSString *NSHomeDirectoryForUser(NSString *name) {
    if (name == nil || [name isEqualToString:guest_user_name()]) {
        return guest_home();
    }
    struct passwd *entry = getpwnam(name.UTF8String);
    return entry != nullptr && entry->pw_dir != nullptr ? @(entry->pw_dir) : nil;
}

SWIPTERM_EXPORT NSString *NSTemporaryDirectory(void) {
    return guest_temporary_directory();
}

SWIPTERM_EXPORT NSString *NSUserName(void) {
    return guest_user_name();
}

SWIPTERM_EXPORT NSString *NSFullUserName(void) {
    return guest_full_user_name();
}

SWIPTERM_EXPORT NSString *NSOpenStepRootDirectory(void) {
    return @"/";
}

SWIPTERM_EXPORT NSArray<NSString *> *NSSearchPathForDirectoriesInDomains(NSSearchPathDirectory directory,
                                                                         NSSearchPathDomainMask domains,
                                                                         BOOL expand) {
    return guest_search_paths(directory, domains, expand);
}

// MARK: - Load

__attribute__((constructor)) static void foundation_init(void) {
    paths_init();
    process_init();
    bundles_init();
    defaults_init();
    task_init();
}
