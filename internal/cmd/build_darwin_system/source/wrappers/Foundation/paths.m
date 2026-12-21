#import "foundation.h"

#import <objc/runtime.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

// MARK: - Results

static void *autoreleased(id object) {
    return object == nil ? nullptr : (void *)CFAutorelease((__bridge_retained CFTypeRef)object);
}

// Shows the guest path in an error a guest receives through `slot` (an NSError **).
static void guest_error(void *slot) {
    if (slot == nullptr) {
        return;
    }
    NSError *error = (__bridge NSError *)*(void **)slot;
    if (error == nil) {
        return;
    }
    NSMutableDictionary *info = nil;
    for (NSString *key in @[ NSFilePathErrorKey, @"NSSourceFilePathErrorKey", @"NSDestinationFilePath" ]) {
        NSString *path = error.userInfo[key];
        if (![path isKindOfClass:NSString.class]) {
            continue;
        }
        NSString *guest = guest_path(path);
        if (guest != path) {
            info = info ?: [error.userInfo mutableCopy];
            info[key] = guest;
        }
    }
    if (info != nil) {
        *(void **)slot = autoreleased([NSError errorWithDomain:error.domain code:error.code userInfo:info]);
    }
}

static NSString *(*physical_path)(NSURL *, SEL);
static NSURL *(*file_url)(id, SEL, NSString *, BOOL);

NSURL *url_for_host_path(NSString *host, BOOL directory) {
    return host == nil ? nil : file_url(NSURL.class, @selector(fileURLWithPath:isDirectory:), host, directory);
}

static void path_error(void *slot) {
    if (slot != nullptr) {
        *(void **)slot = autoreleased([NSError errorWithDomain:NSPOSIXErrorDomain code:errno userInfo:nil]);
    }
}

static NSURL *resource_url(NSURL *url, bool follow) {
    if (!url.isFileURL) {
        return url;
    }
    NSString *source = url.path;
    NSString *host = host_path(source, follow);
    return source == host ? url : url_for_host_path(host, url.hasDirectoryPath);
}

// MARK: - Table

typedef void *(*forward)(void *, SEL, void *, void *, void *, void *, void *, void *);

typedef struct {
    const char *cls;
    const char *selector;
    bool class_method;
    // Bit n set: argument n (after the selector) is a path that the method follows, or acts on itself.
    uint8_t follow;
    uint8_t nofollow;
    // The NSError ** argument, or -1.
    int8_t error;
    // The receiver is an absolute path (NSString), and so is the result.
    bool self_path;
    bool result_path;
    // writeToFile:atomically: and writeToFile:options: replace the final
    // component when the low bit of the second argument is set.
    bool atomic_write;
} path_hook;

#define ERR(index) .error = index
#define NO_ERR .error = -1

static const path_hook path_hooks[] = {
#include "file_paths.inc"
    {"NSBundle", "bundleWithURL:", true, 1, 0, NO_ERR},
    {"NSFileManager", "contentsOfDirectoryAtURL:includingPropertiesForKeys:options:error:", false, 1, 0, ERR(3)},
    {"NSFileManager", "enumeratorAtURL:includingPropertiesForKeys:options:errorHandler:", false, 1, 0, NO_ERR},
    {"NSFileManager", "createDirectoryAtURL:withIntermediateDirectories:attributes:error:", false, 1, 0, ERR(3)},
    {"NSFileManager", "removeItemAtURL:error:", false, 0, 1, ERR(1)},
    {"NSFileManager", "moveItemAtURL:toURL:error:", false, 0, 3, ERR(2)},
    {"NSFileManager", "copyItemAtURL:toURL:error:", false, 0, 3, ERR(2)},
    {"NSFileWrapper", "writeToURL:options:originalContentsURL:error:", false, 0, 5, ERR(3)},
    {"NSFileCoordinator", "coordinateReadingItemAtURL:options:error:byAccessor:", false, 1, 0, ERR(2)},
    {"NSFileCoordinator", "coordinateWritingItemAtURL:options:error:byAccessor:", false, 1, 0, ERR(2)},
    {"NSFileHandle", "fileHandleForReadingFromURL:error:", true, 1, 0, ERR(1)},
    {"NSFileHandle", "fileHandleForWritingToURL:error:", true, 1, 0, ERR(1)},
    {"NSFileHandle", "fileHandleForUpdatingURL:error:", true, 1, 0, ERR(1)},
    {"NSString", "stringWithContentsOfURL:encoding:error:", true, 1, 0, ERR(2)},
    {"NSString", "stringWithContentsOfURL:usedEncoding:error:", true, 1, 0, ERR(2)},
    {"NSString", "initWithContentsOfURL:encoding:error:", false, 1, 0, ERR(2)},
    {"NSString", "initWithContentsOfURL:usedEncoding:error:", false, 1, 0, ERR(2)},
    {"NSString", "writeToURL:atomically:encoding:error:", false, 1, 0, ERR(3)},
    {"NSString", "stringByResolvingSymlinksInPath", false, 0, 0, NO_ERR, true, true},
    {"NSString", "stringByStandardizingPath", false, 0, 0, NO_ERR, true, true},
    {"NSData", "dataWithContentsOfURL:", true, 1, 0, NO_ERR},
    {"NSData", "dataWithContentsOfURL:options:error:", true, 1, 0, ERR(2)},
    {"NSData", "initWithContentsOfURL:", false, 1, 0, NO_ERR},
    {"NSData", "initWithContentsOfURL:options:error:", false, 1, 0, ERR(2)},
    {"NSData", "writeToURL:atomically:", false, 1, 0, NO_ERR},
    {"NSData", "writeToURL:options:error:", false, 1, 0, ERR(2)},
    {"NSDictionary", "dictionaryWithContentsOfURL:", true, 1, 0, NO_ERR},
    {"NSDictionary", "dictionaryWithContentsOfURL:error:", true, 1, 0, ERR(1)},
    {"NSDictionary", "initWithContentsOfURL:", false, 1, 0, NO_ERR},
    {"NSDictionary", "initWithContentsOfURL:error:", false, 1, 0, ERR(1)},
    {"NSDictionary", "writeToURL:atomically:", false, 1, 0, NO_ERR},
    {"NSDictionary", "writeToURL:error:", false, 1, 0, ERR(1)},
    {"NSArray", "arrayWithContentsOfURL:", true, 1, 0, NO_ERR},
    {"NSArray", "arrayWithContentsOfURL:error:", true, 1, 0, ERR(1)},
    {"NSArray", "initWithContentsOfURL:", false, 1, 0, NO_ERR},
    {"NSArray", "initWithContentsOfURL:error:", false, 1, 0, ERR(1)},
    {"NSArray", "writeToURL:atomically:", false, 1, 0, NO_ERR},
    {"NSArray", "writeToURL:error:", false, 1, 0, ERR(1)},
};

// A host implementation can tail-call another routed method with the guest's
// return address. A URL method may also pass the physical path of its URL
// to a path method. Recognize that path only within this forwarding call.
static thread_local id __strong *forwarded_paths;

static bool already_forwarded(id value) {
    if (forwarded_paths != nullptr && value != nil) {
        for (int index = 0; index < 6; ++index) {
            id mapped = forwarded_paths[index];
            if (value == mapped || ([mapped isKindOfClass:NSURL.class] && [value isKindOfClass:NSString.class] &&
                                    [value isEqualToString:physical_path(mapped, @selector(path))])) {
                return true;
            }
        }
    }
    return false;
}

static id path_forwarder(IMP original, SEL selector, path_hook hook) {
    forward call = (forward)original;
    return ^void *(void *self, void *a0, void *a1, void *a2, void *a3, void *a4, void *a5) {
        void *arguments[6] = {a0, a1, a2, a3, a4, a5};
        id holders[6];
        for (int index = 0; index < 6; ++index) {
            uint8_t bit = (uint8_t)(1U << index);
            if (((hook.follow | hook.nofollow) & bit) != 0) {
                id value = (__bridge id)arguments[index];
                if (already_forwarded(value)) {
                    holders[index] = value;
                    continue;
                }
                bool follow = (hook.follow & bit) != 0;
                if (hook.atomic_write && ((uintptr_t)a1 & NSDataWritingAtomic) != 0) {
                    follow = false;
                }
                holders[index] = [value isKindOfClass:NSURL.class] ? resource_url(value, follow) : host_path(value, follow);
                if (holders[index] == nil && value != nil) {
                    if (hook.error >= 0) {
                        path_error(arguments[hook.error]);
                    }
                    if (strncmp(hook.selector, "init", 4) == 0) {
                        CFRelease(self);
                    }
                    return nullptr;
                }
                arguments[index] = (__bridge void *)holders[index];
                if (holders[index] == value) {
                    holders[index] = nil;
                }
            }
        }
        NSString *host_self = nil;
        if (hook.self_path && [(__bridge NSString *)self isAbsolutePath]) {
            host_self = host_path((__bridge NSString *)self, true);
            if (host_self == nil) {
                return self;
            }
            self = (__bridge void *)host_self;
        }
        id __strong *previous = forwarded_paths;
        forwarded_paths = holders;
        void *result;
        @try {
            result = call(self, selector, arguments[0], arguments[1], arguments[2], arguments[3], arguments[4],
                          arguments[5]);
        } @finally {
            forwarded_paths = previous;
        }
        if (hook.error >= 0) {
            guest_error(arguments[hook.error]);
        }
        if (hook.result_path && result != nullptr && host_self != nil) {
            NSString *guest = guest_path((__bridge NSString *)result);
            if (guest != (__bridge NSString *)result) {
                result = autoreleased(guest);
            }
        }
        return result;
    };
}

static NSArray<Class> *hook_classes(Class cls) {
    if (cls == NSString.class) {
        return cluster_classes(NSString.class, NSMutableString.class);
    }
    if (cls == NSData.class) {
        return cluster_classes(NSData.class, NSMutableData.class);
    }
    if (cls == NSDictionary.class) {
        return cluster_classes(NSDictionary.class, NSMutableDictionary.class);
    }
    if (cls == NSArray.class) {
        return cluster_classes(NSArray.class, NSMutableArray.class);
    }
    if (cls == NSInputStream.class || cls == NSOutputStream.class || cls == NSFileHandle.class) {
        return cluster_classes(cls, Nil);
    }
    return @[ cls ];
}

static void table_init(void) {
    for (size_t index = 0; index < sizeof(path_hooks) / sizeof(path_hooks[0]); ++index) {
        path_hook hook = path_hooks[index];
        Class cls = objc_getClass(hook.cls);
        if (cls == Nil) {
            continue;
        }
        SEL selector = sel_registerName(hook.selector);
        hook_cluster(hook_classes(cls), selector, hook.class_method, ^id(IMP original) {
            return path_forwarder(original, selector, hook);
        });
    }
}

// MARK: - Strings

// The implementation of stringByStandardizingPath that host code reaches, which takes the path as it is.
static IMP standardize_path;

static void strings_init(void) {
    standardize_path = [NSString instanceMethodForSelector:@selector(stringByStandardizingPath)];
    NSArray<Class> *strings = cluster_classes(NSString.class, NSMutableString.class);
    hook_cluster(strings, @selector(stringByExpandingTildeInPath), false, ^id(IMP original) {
        return ^NSString *(id self) {
            return expand_tilde(self);
        };
    });
    hook_cluster(strings, @selector(stringByAbbreviatingWithTildeInPath), false, ^id(IMP original) {
        return ^NSString *(id self) {
            NSString *home = guest_home();
            NSString *standard = ((NSString * (*)(id, SEL)) standardize_path)(self, @selector(stringByStandardizingPath));
            if (home.length > 0) {
                if ([standard isEqualToString:home]) {
                    return @"~";
                }
                if ([standard hasPrefix:[home stringByAppendingString:@"/"]]) {
                    return [@"~" stringByAppendingString:[standard substringFromIndex:home.length]];
                }
            }
            return standard;
        };
    });
}

// MARK: - Legacy file functions

SWIPTERM_EXPORT long _NXAccessFile(NSString *path, long mode) {
    return access(path.fileSystemRepresentation, (int)mode);
}

SWIPTERM_EXPORT long _NXStatFile(NSString *path, struct stat *info) {
    return stat(path.fileSystemRepresentation, info);
}

SWIPTERM_EXPORT long _NXRenameFile(NSString *source, NSString *destination) {
    return [NSFileManager.defaultManager moveItemAtPath:source toPath:destination error:nullptr] ? 0 : -1;
}

SWIPTERM_EXPORT long _NXMakeDirs(NSString *path, long mode) {
    NSFileManager *manager = NSFileManager.defaultManager;
    if ([manager fileExistsAtPath:path]) {
        return 0;
    }
    return [manager createDirectoryAtPath:path
              withIntermediateDirectories:YES
                               attributes:@{NSFilePosixPermissions : @(mode)}
                                    error:nullptr] ? 0 : -1;
}

// MARK: - File manager

static void file_manager_init(void) {
    Class manager = NSFileManager.class;
    // A file the guest can execute may live on a host volume that disallows execution.
    hook(manager, @selector(isExecutableFileAtPath:), false, ^id(IMP original) {
        return ^BOOL(id self, NSString *path) {
            return access(path.fileSystemRepresentation, X_OK) == 0;
        };
    });
    hook(manager, @selector(currentDirectoryPath), false, ^id(IMP original) {
        return ^NSString *(id self) {
            char path[PATH_MAX];
            return getcwd(path, sizeof(path)) == nullptr ? nil : @(path);
        };
    });
    hook(manager, @selector(changeCurrentDirectoryPath:), false, ^id(IMP original) {
        return ^BOOL(id self, NSString *path) {
            return chdir(path.fileSystemRepresentation) == 0;
        };
    });
    hook(manager, @selector(URLsForDirectory:inDomains:), false, ^id(IMP original) {
        return ^NSArray *(id self, NSSearchPathDirectory directory, NSSearchPathDomainMask domains) {
            NSMutableArray<NSURL *> *urls = [NSMutableArray array];
            for (NSString *path in guest_search_paths(directory, domains, YES)) {
                [urls addObject:[NSURL fileURLWithPath:path isDirectory:YES]];
            }
            return urls;
        };
    });
    hook(manager, @selector(URLForDirectory:inDomain:appropriateForURL:create:error:), false, ^id(IMP original) {
        typedef NSURL *(*method)(id, SEL, NSSearchPathDirectory, NSSearchPathDomainMask, NSURL *, BOOL, NSError **);
        return ^NSURL *(id self, NSSearchPathDirectory directory, NSSearchPathDomainMask domain, NSURL *near,
                        BOOL create, NSError **error) {
            if (directory == NSItemReplacementDirectory) {
                return ((method)original)(self, @selector(URLForDirectory:inDomain:appropriateForURL:create:error:),
                                          directory, domain, near, create, error);
            }
            NSString *path = guest_search_paths(directory, domain, YES).firstObject;
            if (path == nil) {
                if (error != nullptr) {
                    *error = [NSError errorWithDomain:NSCocoaErrorDomain code:NSFileNoSuchFileError userInfo:nil];
                }
                return nil;
            }
            NSURL *url = [NSURL fileURLWithPath:path isDirectory:YES];
            if (create && ![self createDirectoryAtURL:url withIntermediateDirectories:YES attributes:nil error:error]) {
                return nil;
            }
            return url;
        };
    });
    hook(manager, @selector(temporaryDirectory), false, ^id(IMP original) {
        return ^NSURL *(id self) {
            return [NSURL fileURLWithPath:guest_temporary_directory() isDirectory:YES];
        };
    });
}

// MARK: - URLs

// The guest path of a file URL, which holds a host path.
static NSString *url_guest_path(NSURL *url, IMP path) {
    NSString *host = ((NSString * (*)(id, SEL)) path)(url, @selector(path));
    return guest_path(host);
}

static NSString *url_string_with_path(NSURLComponents *components, NSString *path) {
    if ([components.path hasSuffix:@"/"] && ![path hasSuffix:@"/"]) {
        path = [path stringByAppendingString:@"/"];
    }
    components.path = path;
    return components.string;
}

// Paths relative to a base URL stay relative to it; others name files of the process.
static NSString *url_host_path(NSString *path, bool based) {
    if (already_forwarded(path)) {
        return path;
    }
    return based && ![path isAbsolutePath] ? path : (host_path(path, true) ?: path);
}

static void urls_file_init(Class url) {
    hook(url, @selector(fileURLWithPath:), true, ^id(IMP original) {
        return ^NSURL *(id self, NSString *path) {
            NSString *host = url_host_path(path, false);
            return ((NSURL * (*)(id, SEL, NSString *)) original)(self, @selector(fileURLWithPath:), host);
        };
    });
    hook(url, @selector(fileURLWithPath:isDirectory:), true, ^id(IMP original) {
        file_url = (typeof(file_url))original;
        return ^NSURL *(id self, NSString *path, BOOL directory) {
            NSString *host = url_host_path(path, false);
            return ((NSURL * (*)(id, SEL, NSString *, BOOL)) original)(self, @selector(fileURLWithPath:isDirectory:),
                                                                      host, directory);
        };
    });
    hook(url, @selector(fileURLWithPath:relativeToURL:), true, ^id(IMP original) {
        return ^NSURL *(id self, NSString *path, NSURL *base) {
            NSString *host = url_host_path(path, base != nil);
            return ((NSURL * (*)(id, SEL, NSString *, NSURL *)) original)(self, @selector(fileURLWithPath:relativeToURL:),
                                                                         host, base);
        };
    });
    hook(url, @selector(fileURLWithPath:isDirectory:relativeToURL:), true, ^id(IMP original) {
        return ^NSURL *(id self, NSString *path, BOOL directory, NSURL *base) {
            NSString *host = url_host_path(path, base != nil);
            return ((NSURL * (*)(id, SEL, NSString *, BOOL, NSURL *)) original)(
                self, @selector(fileURLWithPath:isDirectory:relativeToURL:), host, directory, base);
        };
    });
    hook(url, @selector(fileURLWithFileSystemRepresentation:isDirectory:relativeToURL:), true, ^id(IMP original) {
        return ^NSURL *(id self, const char *path, BOOL directory, NSURL *base) {
            char host[PATH_MAX];
            const char *translated = path;
            if (path != nullptr && (base == nil || path[0] == '/')) {
                translated = host_cpath(path, true, host) ?: path;
            }
            return ((NSURL * (*)(id, SEL, const char *, BOOL, NSURL *)) original)(
                self, @selector(fileURLWithFileSystemRepresentation:isDirectory:relativeToURL:), translated, directory,
                base);
        };
    });
    hook(url, @selector(initFileURLWithPath:), false, ^id(IMP original) {
        return ^void *(void *self, NSString *path) {
            NSString *host = url_host_path(path, false);
            return ((void *(*)(void *, SEL, NSString *))original)(self, @selector(initFileURLWithPath:), host);
        };
    });
    hook(url, @selector(initFileURLWithPath:isDirectory:), false, ^id(IMP original) {
        return ^void *(void *self, NSString *path, BOOL directory) {
            NSString *host = url_host_path(path, false);
            return ((void *(*)(void *, SEL, NSString *, BOOL))original)(self, @selector(initFileURLWithPath:isDirectory:),
                                                                       host, directory);
        };
    });
    hook(url, @selector(initFileURLWithPath:relativeToURL:), false, ^id(IMP original) {
        return ^void *(void *self, NSString *path, NSURL *base) {
            NSString *host = url_host_path(path, base != nil);
            return ((void *(*)(void *, SEL, NSString *, NSURL *))original)(
                self, @selector(initFileURLWithPath:relativeToURL:), host, base);
        };
    });
    hook(url, @selector(initFileURLWithPath:isDirectory:relativeToURL:), false, ^id(IMP original) {
        return ^void *(void *self, NSString *path, BOOL directory, NSURL *base) {
            NSString *host = url_host_path(path, base != nil);
            return ((void *(*)(void *, SEL, NSString *, BOOL, NSURL *))original)(
                self, @selector(initFileURLWithPath:isDirectory:relativeToURL:), host, directory, base);
        };
    });
    hook(url, @selector(initFileURLWithFileSystemRepresentation:isDirectory:relativeToURL:), false,
                ^id(IMP original) {
                    return ^void *(void *self, const char *path, BOOL directory, NSURL *base) {
                        char host[PATH_MAX];
                        const char *translated = path;
                        if (path != nullptr && (base == nil || path[0] == '/')) {
                            translated = host_cpath(path, true, host) ?: path;
                        }
                        return ((void *(*)(void *, SEL, const char *, BOOL, NSURL *))original)(
                            self, @selector(initFileURLWithFileSystemRepresentation:isDirectory:relativeToURL:),
                            translated, directory, base);
                    };
                });
    hook(url, @selector(initWithString:relativeToURL:), false, ^id(IMP original) {
        return ^void *(void *self, NSString *string, NSURL *base) {
            if ([string rangeOfString:@"file:" options:NSAnchoredSearch | NSCaseInsensitiveSearch].length) {
                NSURLComponents *components = [NSURLComponents componentsWithString:string];
                NSString *guest = components.path;
                NSString *host = host_path(guest, true);
                if (host != guest) {
                    if (host == nil) {
                        CFRelease(self);
                        return nullptr;
                    }
                    string = url_string_with_path(components, host);
                }
            }
            return ((void *(*)(void *, SEL, NSString *, NSURL *))original)(
                self, @selector(initWithString:relativeToURL:), string, base);
        };
    });
}

static id guest_resource_value(NSURL *url, NSString *key, id value) {
    if (([key isEqual:NSURLPathKey] || [key isEqual:NSURLCanonicalPathKey]) && [value isKindOfClass:NSString.class]) {
        return guest_path(value);
    }
    if ([key isEqual:NSURLTypeIdentifierKey] && url.isFileURL &&
        ([value isEqual:@"public.folder"] || [value isEqual:@"public.directory"] || [value isEqual:@"com.apple.package"])) {
        NSDictionary *types = objc_getAssociatedObject(NSURL.class, SWIPTERM_PACKAGE_TYPES);
        return types[url.pathExtension.lowercaseString] ?: value;
    }
    return value;
}

static void urls_init(void) {
    Class url = NSURL.class;
    urls_file_init(url);
    IMP path = method_getImplementation(class_getInstanceMethod(url, @selector(path)));
    physical_path = (typeof(physical_path))path;
    hook(url, @selector(getResourceValue:forKey:error:), false, ^id(IMP original) {
        return ^BOOL(NSURL *self, void *value, NSString *key, void *error) {
            NSURL *resource = resource_url(self, true);
            if (resource == nil) {
                path_error(error);
                return NO;
            }
            if ([key isEqualToString:@"NSURLQuarantinePropertiesKey"]) {
                CFTypeRef copied = nullptr;
                CFErrorRef cf_error = nullptr;
                Boolean ok = CFURLCopyResourcePropertyForKey((__bridge CFURLRef)resource, (__bridge CFStringRef)key,
                                                             &copied, error == nullptr ? nullptr : &cf_error);
                if (ok && value != nullptr) {
                    *(void **)value = autoreleased(CFBridgingRelease(copied));
                } else if (copied != nullptr) {
                    CFRelease(copied);
                }
                if (!ok && error != nullptr) {
                    *(void **)error = autoreleased(CFBridgingRelease(cf_error));
                } else if (cf_error != nullptr) {
                    CFRelease(cf_error);
                }
                return ok;
            }
            BOOL ok = ((BOOL (*)(NSURL *, SEL, void *, NSString *, void *))original)(
                resource, @selector(getResourceValue:forKey:error:), value, key, error);
            if (ok && value != nullptr) {
                id host = (__bridge id)*(void **)value;
                id guest = guest_resource_value(self, key, host);
                if (guest != host) {
                    *(void **)value = autoreleased(guest);
                }
            }
            return ok;
        };
    });
    hook(url, @selector(setResourceValue:forKey:error:), false, ^id(IMP original) {
        return ^BOOL(NSURL *self, id value, NSString *key, void *error) {
            NSURL *resource = resource_url(self, true);
            if (resource == nil) {
                path_error(error);
                return NO;
            }
            if ([key isEqualToString:@"NSURLQuarantinePropertiesKey"]) {
                CFErrorRef cf_error = nullptr;
                Boolean ok = CFURLSetResourcePropertyForKey((__bridge CFURLRef)resource, (__bridge CFStringRef)key,
                                                            value == nil ? kCFNull : (__bridge CFTypeRef)value,
                                                            error == nullptr ? nullptr : &cf_error);
                if (!ok && error != nullptr) {
                    *(void **)error = autoreleased(CFBridgingRelease(cf_error));
                } else if (cf_error != nullptr) {
                    CFRelease(cf_error);
                }
                return ok;
            }
            return ((BOOL (*)(NSURL *, SEL, id, NSString *, void *))original)(
                resource, @selector(setResourceValue:forKey:error:), value, key, error);
        };
    });
    hook(url, @selector(resourceValuesForKeys:error:), false, ^id(IMP original) {
        return ^NSDictionary *(NSURL *self, NSArray *keys, void *error) {
            NSURL *resource = resource_url(self, true);
            if (resource == nil) {
                path_error(error);
                return nil;
            }
            NSDictionary *values = ((NSDictionary *(*)(NSURL *, SEL, NSArray *, void *))original)(
                resource, @selector(resourceValuesForKeys:error:), keys, error);
            if (values == nil) {
                return nil;
            }
            NSMutableDictionary *result = nil;
            for (NSString *key in values) {
                id host = values[key];
                id guest = guest_resource_value(self, key, host);
                if (guest != host) {
                    result = result ?: [values mutableCopy];
                    result[key] = guest;
                }
            }
            if ([keys containsObject:@"NSURLQuarantinePropertiesKey"]) {
                CFTypeRef copied = nullptr;
                if (CFURLCopyResourcePropertyForKey((__bridge CFURLRef)resource, CFSTR("NSURLQuarantinePropertiesKey"),
                                                    &copied, nullptr) &&
                    copied != nullptr) {
                    result = result ?: [values mutableCopy];
                    result[@"NSURLQuarantinePropertiesKey"] = CFBridgingRelease(copied);
                }
            }
            return result ?: values;
        };
    });
    hook(url, @selector(path), false, ^id(IMP original) {
        return ^NSString *(NSURL *self) {
            NSString *result = ((NSString * (*)(id, SEL)) original)(self, @selector(path));
            return self.isFileURL ? guest_path(result) : result;
        };
    });
    hook(url, @selector(relativePath), false, ^id(IMP original) {
        return ^NSString *(NSURL *self) {
            NSString *result = ((NSString * (*)(id, SEL)) original)(self, @selector(relativePath));
            return self.isFileURL ? guest_path(result) : result;
        };
    });
    hook(url, @selector(pathComponents), false, ^id(IMP original) {
        return ^NSArray *(NSURL *self) {
            if (!self.isFileURL || self.baseURL != nil) {
                return ((NSArray * (*)(id, SEL)) original)(self, @selector(pathComponents));
            }
            return url_guest_path(self, path).pathComponents;
        };
    });
    hook(url, @selector(lastPathComponent), false, ^id(IMP original) {
        return ^NSString *(NSURL *self) {
            if (!self.isFileURL) {
                return ((NSString * (*)(id, SEL)) original)(self, @selector(lastPathComponent));
            }
            return url_guest_path(self, path).lastPathComponent;
        };
    });
    for (NSString *name in @[ @"absoluteString", @"description" ]) {
        SEL selector = NSSelectorFromString(name);
        hook(url, selector, false, ^id(IMP original) {
            return ^NSString *(NSURL *self) {
                NSString *result = ((NSString * (*)(id, SEL)) original)(self, selector);
                if (!self.isFileURL) {
                    return result;
                }
                NSString *host = ((NSString * (*)(id, SEL)) path)(self, @selector(path));
                NSString *guest = guest_path(host);
                if (guest == host) {
                    return result;
                }
                return url_string_with_path([NSURLComponents componentsWithURL:self resolvingAgainstBaseURL:YES], guest);
            };
        });
    }
    hook(url, @selector(fileSystemRepresentation), false, ^id(IMP original) {
        return ^const char *(NSURL *self) {
            const char *result = ((const char *(*)(id, SEL))original)(self, @selector(fileSystemRepresentation));
            if (result == nullptr || result[0] != '/') {
                return result;
            }
            char guest[PATH_MAX];
            swipterm_path_to_guest(result, guest);
            return strcmp(guest, result) == 0 ? result : @(guest).fileSystemRepresentation;
        };
    });
    hook(url, @selector(getFileSystemRepresentation:maxLength:), false, ^id(IMP original) {
        return ^BOOL(NSURL *self, char *buffer, NSUInteger length) {
            char host[PATH_MAX];
            if (!((BOOL(*)(id, SEL, char *, NSUInteger))original)(self, @selector(getFileSystemRepresentation:maxLength:),
                                                                  host, sizeof(host))) {
                return NO;
            }
            char guest[PATH_MAX];
            if (host[0] == '/') {
                swipterm_path_to_guest(host, guest);
            } else {
                strlcpy(guest, host, sizeof(guest));
            }
            return strlcpy(buffer, guest, length) < length;
        };
    });
}

// MARK: - Downloads

@interface NSURLSessionConfiguration (SwiptermDownloads)
@property(nonatomic, copy) NSURL *_directoryForDownloadedFiles;
@end

static NSURLSessionConfiguration *download_configuration(NSURLSessionConfiguration *configuration, id delegate) {
    if (configuration.identifier != nil || ![configuration respondsToSelector:@selector(_directoryForDownloadedFiles)] ||
        ![configuration respondsToSelector:@selector(set_directoryForDownloadedFiles:)] ||
        configuration._directoryForDownloadedFiles != nil ||
        [delegate respondsToSelector:sel_registerName("_URLSession:downloadTaskNeedsDownloadDirectory:")]) {
        return configuration;
    }
    // CFNetwork creates the file in the host namespace before handing its URL to the guest.
    NSString *host = host_path(guest_temporary_directory(), true);
    if (host == nil) {
        return configuration;
    }
    NSURLSessionConfiguration *copy = [configuration copy];
    copy._directoryForDownloadedFiles = url_for_host_path(host, YES);
    return copy;
}

static void downloads_init(void) {
    hook(NSURLSession.class, @selector(sessionWithConfiguration:), true, ^id(IMP original) {
        return ^NSURLSession *(id self, NSURLSessionConfiguration *configuration) {
            return ((NSURLSession *(*)(id, SEL, NSURLSessionConfiguration *))original)(
                self, @selector(sessionWithConfiguration:), download_configuration(configuration, nil));
        };
    });
    hook(NSURLSession.class, @selector(sessionWithConfiguration:delegate:delegateQueue:), true, ^id(IMP original) {
        typedef NSURLSession *(*method)(id, SEL, NSURLSessionConfiguration *, id, NSOperationQueue *);
        return ^NSURLSession *(id self, NSURLSessionConfiguration *configuration, id delegate, NSOperationQueue *queue) {
            return ((method)original)(self, @selector(sessionWithConfiguration:delegate:delegateQueue:),
                                      download_configuration(configuration, delegate), delegate, queue);
        };
    });
}

// MARK: - Init

void paths_init(void) {
    strings_init();
    table_init();
    file_manager_init();
    urls_init();
    downloads_init();
}
