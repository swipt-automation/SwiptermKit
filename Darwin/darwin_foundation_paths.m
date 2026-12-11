#import "darwin_foundation.h"

#import <objc/runtime.h>
#include <pwd.h>

char *shim_getcwd(char *buffer, size_t size);
int shim_chdir(const char *path);
struct passwd *shim_getpwnam(const char *name);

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
    NSString *path = error.userInfo[NSFilePathErrorKey];
    if (![path isKindOfClass:NSString.class]) {
        return;
    }
    NSString *guest = darwin_guest_path(path);
    if (guest == path) {
        return;
    }
    NSMutableDictionary *info = [error.userInfo mutableCopy];
    info[NSFilePathErrorKey] = guest;
    *(void **)slot = autoreleased([NSError errorWithDomain:error.domain code:error.code userInfo:info]);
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
} path_hook;

#define ERR(index) .error = index
#define NO_ERR .error = -1

static const path_hook path_hooks[] = {
    // NSFileManager.
    {"NSFileManager", "fileExistsAtPath:", false, 1, 0, NO_ERR},
    {"NSFileManager", "fileExistsAtPath:isDirectory:", false, 1, 0, NO_ERR},
    {"NSFileManager", "isReadableFileAtPath:", false, 1, 0, NO_ERR},
    {"NSFileManager", "isWritableFileAtPath:", false, 1, 0, NO_ERR},
    {"NSFileManager", "isExecutableFileAtPath:", false, 1, 0, NO_ERR},
    {"NSFileManager", "isDeletableFileAtPath:", false, 0, 1, NO_ERR},
    {"NSFileManager", "attributesOfItemAtPath:error:", false, 0, 1, ERR(1)},
    {"NSFileManager", "fileAttributesAtPath:traverseLink:", false, 0, 1, NO_ERR},
    {"NSFileManager", "attributesOfFileSystemForPath:error:", false, 1, 0, ERR(1)},
    {"NSFileManager", "setAttributes:ofItemAtPath:error:", false, 0, 2, ERR(2)},
    {"NSFileManager", "contentsOfDirectoryAtPath:error:", false, 1, 0, ERR(1)},
    {"NSFileManager", "directoryContentsAtPath:", false, 1, 0, NO_ERR},
    {"NSFileManager", "subpathsOfDirectoryAtPath:error:", false, 1, 0, ERR(1)},
    {"NSFileManager", "subpathsAtPath:", false, 1, 0, NO_ERR},
    {"NSFileManager", "enumeratorAtPath:", false, 1, 0, NO_ERR},
    {"NSFileManager", "createDirectoryAtPath:withIntermediateDirectories:attributes:error:", false, 1, 0, ERR(3)},
    {"NSFileManager", "createDirectoryAtPath:attributes:", false, 1, 0, NO_ERR},
    {"NSFileManager", "createFileAtPath:contents:attributes:", false, 1, 0, NO_ERR},
    {"NSFileManager", "removeItemAtPath:error:", false, 0, 1, ERR(1)},
    {"NSFileManager", "moveItemAtPath:toPath:error:", false, 0, 3, ERR(2)},
    {"NSFileManager", "copyItemAtPath:toPath:error:", false, 0, 3, ERR(2)},
    {"NSFileManager", "linkItemAtPath:toPath:error:", false, 0, 3, ERR(2)},
    {"NSFileManager", "createSymbolicLinkAtPath:withDestinationPath:error:", false, 0, 1, ERR(2)},
    {"NSFileManager", "createSymbolicLinkAtPath:pathContent:", false, 0, 1, NO_ERR},
    {"NSFileManager", "destinationOfSymbolicLinkAtPath:error:", false, 0, 1, ERR(1)},
    {"NSFileManager", "pathContentOfSymbolicLinkAtPath:", false, 0, 1, NO_ERR},
    {"NSFileManager", "contentsAtPath:", false, 1, 0, NO_ERR},
    {"NSFileManager", "contentsEqualAtPath:andPath:", false, 3, 0, NO_ERR},
    {"NSFileManager", "displayNameAtPath:", false, 1, 0, NO_ERR},
    {"NSFileManager", "componentsToDisplayForPath:", false, 1, 0, NO_ERR},
    // Strings.
    {"NSString", "stringWithContentsOfFile:", true, 1, 0, NO_ERR},
    {"NSString", "stringWithContentsOfFile:encoding:error:", true, 1, 0, ERR(2)},
    {"NSString", "stringWithContentsOfFile:usedEncoding:error:", true, 1, 0, ERR(2)},
    {"NSString", "initWithContentsOfFile:", false, 1, 0, NO_ERR},
    {"NSString", "initWithContentsOfFile:encoding:error:", false, 1, 0, ERR(2)},
    {"NSString", "initWithContentsOfFile:usedEncoding:error:", false, 1, 0, ERR(2)},
    {"NSString", "writeToFile:atomically:", false, 1, 0, NO_ERR},
    {"NSString", "writeToFile:atomically:encoding:error:", false, 1, 0, ERR(3)},
    {"NSString", "stringByResolvingSymlinksInPath", false, 0, 0, NO_ERR, true, true},
    {"NSString", "stringByStandardizingPath", false, 0, 0, NO_ERR, true, true},
    // Data.
    {"NSData", "dataWithContentsOfFile:", true, 1, 0, NO_ERR},
    {"NSData", "dataWithContentsOfFile:options:error:", true, 1, 0, ERR(2)},
    {"NSData", "dataWithContentsOfMappedFile:", true, 1, 0, NO_ERR},
    {"NSData", "initWithContentsOfFile:", false, 1, 0, NO_ERR},
    {"NSData", "initWithContentsOfFile:options:error:", false, 1, 0, ERR(2)},
    {"NSData", "initWithContentsOfMappedFile:", false, 1, 0, NO_ERR},
    {"NSData", "writeToFile:atomically:", false, 1, 0, NO_ERR},
    {"NSData", "writeToFile:options:error:", false, 1, 0, ERR(2)},
    // Property lists.
    {"NSDictionary", "dictionaryWithContentsOfFile:", true, 1, 0, NO_ERR},
    {"NSDictionary", "initWithContentsOfFile:", false, 1, 0, NO_ERR},
    {"NSDictionary", "writeToFile:atomically:", false, 1, 0, NO_ERR},
    {"NSArray", "arrayWithContentsOfFile:", true, 1, 0, NO_ERR},
    {"NSArray", "initWithContentsOfFile:", false, 1, 0, NO_ERR},
    {"NSArray", "writeToFile:atomically:", false, 1, 0, NO_ERR},
};

static id path_forwarder(IMP original, SEL selector, path_hook hook) {
    forward call = (forward)original;
    return ^void *(void *self, void *a0, void *a1, void *a2, void *a3, void *a4, void *a5) {
        if (!DARWIN_GUEST_CALLER()) {
            return call(self, selector, a0, a1, a2, a3, a4, a5);
        }
        void *arguments[6] = {a0, a1, a2, a3, a4, a5};
        NSString *holders[6];
        for (int index = 0; index < 6; ++index) {
            uint8_t bit = (uint8_t)(1U << index);
            if (((hook.follow | hook.nofollow) & bit) != 0) {
                holders[index] = darwin_host_path((__bridge NSString *)arguments[index], (hook.follow & bit) != 0);
                arguments[index] = (__bridge void *)holders[index];
            }
        }
        NSString *host_self = nil;
        if (hook.self_path && [(__bridge NSString *)self isAbsolutePath]) {
            host_self = darwin_host_path((__bridge NSString *)self, true);
            self = (__bridge void *)host_self;
        }
        void *result = call(self, selector, arguments[0], arguments[1], arguments[2], arguments[3], arguments[4],
                            arguments[5]);
        if (hook.error >= 0) {
            guest_error(arguments[hook.error]);
        }
        if (hook.result_path && result != nullptr && host_self != nil) {
            NSString *guest = darwin_guest_path((__bridge NSString *)result);
            if (guest != (__bridge NSString *)result) {
                result = autoreleased(guest);
            }
        }
        return result;
    };
}

static NSArray<Class> *hook_classes(Class cls) {
    if (cls == NSString.class) {
        return darwin_cluster(NSString.class, NSMutableString.class);
    }
    if (cls == NSData.class) {
        return darwin_cluster(NSData.class, NSMutableData.class);
    }
    if (cls == NSDictionary.class) {
        return darwin_cluster(NSDictionary.class, NSMutableDictionary.class);
    }
    if (cls == NSArray.class) {
        return darwin_cluster(NSArray.class, NSMutableArray.class);
    }
    return @[ cls ];
}

static void table_init(void) {
    for (size_t index = 0; index < sizeof(path_hooks) / sizeof(path_hooks[0]); ++index) {
        path_hook hook = path_hooks[index];
        SEL selector = sel_registerName(hook.selector);
        darwin_hook_cluster(hook_classes(objc_getClass(hook.cls)), selector, hook.class_method, ^id(IMP original) {
            return path_forwarder(original, selector, hook);
        });
    }
}

// MARK: - Strings

static NSString *expand_tilde(NSString *path) {
    if (![path hasPrefix:@"~"]) {
        return path;
    }
    NSRange slash = [path rangeOfString:@"/"];
    NSUInteger end = slash.location == NSNotFound ? path.length : slash.location;
    NSString *user = [path substringWithRange:NSMakeRange(1, end - 1)];
    NSString *home = darwin_guest_home();
    if (user.length > 0 && ![user isEqualToString:darwin_guest_user_name()]) {
        struct passwd *entry = shim_getpwnam(user.UTF8String);
        if (entry == nullptr || entry->pw_dir == nullptr) {
            return path;
        }
        home = @(entry->pw_dir);
    }
    return [home stringByAppendingString:[path substringFromIndex:end]];
}

static void strings_init(void) {
    NSArray<Class> *strings = darwin_cluster(NSString.class, NSMutableString.class);
    darwin_hook_cluster(strings, @selector(stringByExpandingTildeInPath), false, ^id(IMP original) {
        return ^NSString *(id self) {
            return DARWIN_GUEST_THREAD() ? expand_tilde(self)
                                         : ((NSString * (*)(id, SEL)) original)(self, @selector(stringByExpandingTildeInPath));
        };
    });
    darwin_hook_cluster(strings, @selector(stringByAbbreviatingWithTildeInPath), false, ^id(IMP original) {
        return ^NSString *(id self) {
            if (!DARWIN_GUEST_THREAD()) {
                return ((NSString * (*)(id, SEL)) original)(self, @selector(stringByAbbreviatingWithTildeInPath));
            }
            NSString *home = darwin_guest_home();
            NSString *standard = [self stringByStandardizingPath];
            if ([standard isEqualToString:home]) {
                return @"~";
            }
            if ([standard hasPrefix:[home stringByAppendingString:@"/"]]) {
                return [@"~" stringByAppendingString:[standard substringFromIndex:home.length]];
            }
            return standard;
        };
    });
}

// MARK: - File manager

static void file_manager_init(void) {
    Class manager = NSFileManager.class;
    darwin_hook(manager, @selector(currentDirectoryPath), false, ^id(IMP original) {
        return ^NSString *(id self) {
            if (!DARWIN_GUEST_CALLER()) {
                return ((NSString * (*)(id, SEL)) original)(self, @selector(currentDirectoryPath));
            }
            char path[DARWIN_PATH_MAX];
            return shim_getcwd(path, sizeof(path)) == nullptr ? nil : @(path);
        };
    });
    darwin_hook(manager, @selector(changeCurrentDirectoryPath:), false, ^id(IMP original) {
        return ^BOOL(id self, NSString *path) {
            if (!DARWIN_GUEST_CALLER()) {
                return ((BOOL(*)(id, SEL, NSString *))original)(self, @selector(changeCurrentDirectoryPath:), path);
            }
            return shim_chdir(path.fileSystemRepresentation) == 0;
        };
    });
    darwin_hook(manager, @selector(URLsForDirectory:inDomains:), false, ^id(IMP original) {
        return ^NSArray *(id self, NSSearchPathDirectory directory, NSSearchPathDomainMask domains) {
            if (!DARWIN_GUEST_THREAD()) {
                return ((NSArray * (*)(id, SEL, NSSearchPathDirectory, NSSearchPathDomainMask)) original)(
                    self, @selector(URLsForDirectory:inDomains:), directory, domains);
            }
            NSMutableArray<NSURL *> *urls = [NSMutableArray array];
            for (NSString *path in darwin_guest_search_paths(directory, domains, YES)) {
                [urls addObject:darwin_host_url(path, YES)];
            }
            return urls;
        };
    });
    darwin_hook(manager, @selector(URLForDirectory:inDomain:appropriateForURL:create:error:), false, ^id(IMP original) {
        typedef NSURL *(*method)(id, SEL, NSSearchPathDirectory, NSSearchPathDomainMask, NSURL *, BOOL, NSError **);
        return ^NSURL *(id self, NSSearchPathDirectory directory, NSSearchPathDomainMask domain, NSURL *near,
                        BOOL create, NSError **error) {
            if (!DARWIN_GUEST_THREAD() || directory == NSItemReplacementDirectory) {
                return ((method)original)(self, @selector(URLForDirectory:inDomain:appropriateForURL:create:error:),
                                          directory, domain, near, create, error);
            }
            NSString *path = darwin_guest_search_paths(directory, domain, YES).firstObject;
            if (path == nil) {
                if (error != nullptr) {
                    *error = [NSError errorWithDomain:NSCocoaErrorDomain code:NSFileNoSuchFileError userInfo:nil];
                }
                return nil;
            }
            NSURL *url = darwin_host_url(path, YES);
            if (create && ![self createDirectoryAtURL:url withIntermediateDirectories:YES attributes:nil error:error]) {
                return nil;
            }
            return url;
        };
    });
    darwin_hook(manager, @selector(homeDirectoryForCurrentUser), false, ^id(IMP original) {
        return ^NSURL *(id self) {
            return DARWIN_GUEST_THREAD() ? darwin_host_url(darwin_guest_home(), YES)
                                         : ((NSURL * (*)(id, SEL)) original)(self, @selector(homeDirectoryForCurrentUser));
        };
    });
    darwin_hook(manager, @selector(temporaryDirectory), false, ^id(IMP original) {
        return ^NSURL *(id self) {
            return DARWIN_GUEST_THREAD() ? darwin_host_url(darwin_guest_temporary_directory(), YES)
                                         : ((NSURL * (*)(id, SEL)) original)(self, @selector(temporaryDirectory));
        };
    });
    darwin_hook(manager, @selector(homeDirectoryForUser:), false, ^id(IMP original) {
        return ^NSURL *(id self, NSString *user) {
            if (!DARWIN_GUEST_THREAD()) {
                return ((NSURL * (*)(id, SEL, NSString *)) original)(self, @selector(homeDirectoryForUser:), user);
            }
            NSString *home = expand_tilde([@"~" stringByAppendingString:user]);
            return [home hasPrefix:@"~"] ? nil : darwin_host_url(home, YES);
        };
    });
}

// MARK: - URLs

// The guest path of a file URL, which holds a host path.
static NSString *url_guest_path(NSURL *url, IMP path) {
    NSString *host = ((NSString * (*)(id, SEL)) path)(url, @selector(path));
    return darwin_guest_path(host);
}

static NSString *url_guest_string(NSURL *url, NSString *guest) {
    NSURLComponents *components = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:YES];
    components.path = guest;
    return components.string;
}

// Paths relative to a base URL stay relative to it; others name files of the process.
static NSString *url_host_path(NSString *path, bool based) {
    return based && ![path isAbsolutePath] ? path : darwin_host_path(path, true);
}

static void urls_file_init(Class url) {
    darwin_hook(url, @selector(fileURLWithPath:), true, ^id(IMP original) {
        return ^NSURL *(id self, NSString *path) {
            NSString *host = DARWIN_GUEST_CALLER() ? darwin_host_path(path, true) : path;
            return ((NSURL * (*)(id, SEL, NSString *)) original)(self, @selector(fileURLWithPath:), host);
        };
    });
    darwin_hook(url, @selector(fileURLWithPath:isDirectory:), true, ^id(IMP original) {
        return ^NSURL *(id self, NSString *path, BOOL directory) {
            NSString *host = DARWIN_GUEST_CALLER() ? darwin_host_path(path, true) : path;
            return ((NSURL * (*)(id, SEL, NSString *, BOOL)) original)(self, @selector(fileURLWithPath:isDirectory:),
                                                                      host, directory);
        };
    });
    darwin_hook(url, @selector(fileURLWithPath:relativeToURL:), true, ^id(IMP original) {
        return ^NSURL *(id self, NSString *path, NSURL *base) {
            NSString *host = DARWIN_GUEST_CALLER() ? url_host_path(path, base != nil) : path;
            return ((NSURL * (*)(id, SEL, NSString *, NSURL *)) original)(self, @selector(fileURLWithPath:relativeToURL:),
                                                                         host, base);
        };
    });
    darwin_hook(url, @selector(fileURLWithPath:isDirectory:relativeToURL:), true, ^id(IMP original) {
        return ^NSURL *(id self, NSString *path, BOOL directory, NSURL *base) {
            NSString *host = DARWIN_GUEST_CALLER() ? url_host_path(path, base != nil) : path;
            return ((NSURL * (*)(id, SEL, NSString *, BOOL, NSURL *)) original)(
                self, @selector(fileURLWithPath:isDirectory:relativeToURL:), host, directory, base);
        };
    });
    darwin_hook(url, @selector(fileURLWithFileSystemRepresentation:isDirectory:relativeToURL:), true, ^id(IMP original) {
        return ^NSURL *(id self, const char *path, BOOL directory, NSURL *base) {
            char host[PATH_MAX];
            const char *translated = path;
            if (DARWIN_GUEST_CALLER() && (base == nil || path[0] == '/')) {
                translated = darwin_host_cpath(path, true, host);
            }
            return ((NSURL * (*)(id, SEL, const char *, BOOL, NSURL *)) original)(
                self, @selector(fileURLWithFileSystemRepresentation:isDirectory:relativeToURL:), translated, directory,
                base);
        };
    });
    darwin_hook(url, @selector(initFileURLWithPath:), false, ^id(IMP original) {
        return ^void *(void *self, NSString *path) {
            NSString *host = DARWIN_GUEST_CALLER() ? darwin_host_path(path, true) : path;
            return ((void *(*)(void *, SEL, NSString *))original)(self, @selector(initFileURLWithPath:), host);
        };
    });
    darwin_hook(url, @selector(initFileURLWithPath:isDirectory:), false, ^id(IMP original) {
        return ^void *(void *self, NSString *path, BOOL directory) {
            NSString *host = DARWIN_GUEST_CALLER() ? darwin_host_path(path, true) : path;
            return ((void *(*)(void *, SEL, NSString *, BOOL))original)(self, @selector(initFileURLWithPath:isDirectory:),
                                                                       host, directory);
        };
    });
    darwin_hook(url, @selector(initFileURLWithPath:relativeToURL:), false, ^id(IMP original) {
        return ^void *(void *self, NSString *path, NSURL *base) {
            NSString *host = DARWIN_GUEST_CALLER() ? url_host_path(path, base != nil) : path;
            return ((void *(*)(void *, SEL, NSString *, NSURL *))original)(
                self, @selector(initFileURLWithPath:relativeToURL:), host, base);
        };
    });
    darwin_hook(url, @selector(initFileURLWithPath:isDirectory:relativeToURL:), false, ^id(IMP original) {
        return ^void *(void *self, NSString *path, BOOL directory, NSURL *base) {
            NSString *host = DARWIN_GUEST_CALLER() ? url_host_path(path, base != nil) : path;
            return ((void *(*)(void *, SEL, NSString *, BOOL, NSURL *))original)(
                self, @selector(initFileURLWithPath:isDirectory:relativeToURL:), host, directory, base);
        };
    });
    darwin_hook(url, @selector(initFileURLWithFileSystemRepresentation:isDirectory:relativeToURL:), false,
                ^id(IMP original) {
                    return ^void *(void *self, const char *path, BOOL directory, NSURL *base) {
                        char host[PATH_MAX];
                        const char *translated = path;
                        if (DARWIN_GUEST_CALLER() && (base == nil || path[0] == '/')) {
                            translated = darwin_host_cpath(path, true, host);
                        }
                        return ((void *(*)(void *, SEL, const char *, BOOL, NSURL *))original)(
                            self, @selector(initFileURLWithFileSystemRepresentation:isDirectory:relativeToURL:),
                            translated, directory, base);
                    };
                });
    // file: URLs a guest writes out name guest paths.
    darwin_hook(url, @selector(initWithString:relativeToURL:), false, ^id(IMP original) {
        return ^void *(void *self, NSString *string, NSURL *base) {
            void *result = ((void *(*)(void *, SEL, NSString *, NSURL *))original)(
                self, @selector(initWithString:relativeToURL:), string, base);
            if (result == nullptr || !DARWIN_GUEST_CALLER()) {
                return result;
            }
            NSURL *parsed = (__bridge NSURL *)result;
            if (!parsed.isFileURL || parsed.path.length == 0) {
                return result;
            }
            NSString *host = darwin_host_path(parsed.path, true);
            if ([host isEqualToString:parsed.path]) {
                return result;
            }
            NSURLComponents *components = [NSURLComponents componentsWithURL:parsed resolvingAgainstBaseURL:YES];
            components.path = host;
            NSURL *translated = components.URL;
            if (translated == nil) {
                return result;
            }
            CFRelease(result);
            return (__bridge_retained void *)translated;
        };
    });
}

static void urls_init(void) {
    Class url = NSURL.class;
    urls_file_init(url);
    IMP path = method_getImplementation(class_getInstanceMethod(url, @selector(path)));
    darwin_hook(url, @selector(path), false, ^id(IMP original) {
        return ^NSString *(NSURL *self) {
            NSString *result = ((NSString * (*)(id, SEL)) original)(self, @selector(path));
            return DARWIN_GUEST_CALLER() && self.isFileURL ? darwin_guest_path(result) : result;
        };
    });
    darwin_hook(url, @selector(relativePath), false, ^id(IMP original) {
        return ^NSString *(NSURL *self) {
            NSString *result = ((NSString * (*)(id, SEL)) original)(self, @selector(relativePath));
            return DARWIN_GUEST_CALLER() && self.isFileURL ? darwin_guest_path(result) : result;
        };
    });
    darwin_hook(url, @selector(pathComponents), false, ^id(IMP original) {
        return ^NSArray *(NSURL *self) {
            if (!DARWIN_GUEST_CALLER() || !self.isFileURL || self.baseURL != nil) {
                return ((NSArray * (*)(id, SEL)) original)(self, @selector(pathComponents));
            }
            return url_guest_path(self, path).pathComponents;
        };
    });
    darwin_hook(url, @selector(lastPathComponent), false, ^id(IMP original) {
        return ^NSString *(NSURL *self) {
            if (!DARWIN_GUEST_CALLER() || !self.isFileURL) {
                return ((NSString * (*)(id, SEL)) original)(self, @selector(lastPathComponent));
            }
            return url_guest_path(self, path).lastPathComponent;
        };
    });
    for (NSString *name in @[ @"absoluteString", @"description" ]) {
        SEL selector = NSSelectorFromString(name);
        darwin_hook(url, selector, false, ^id(IMP original) {
            return ^NSString *(NSURL *self) {
                NSString *result = ((NSString * (*)(id, SEL)) original)(self, selector);
                if (!DARWIN_GUEST_CALLER() || !self.isFileURL) {
                    return result;
                }
                NSString *host = ((NSString * (*)(id, SEL)) path)(self, @selector(path));
                NSString *guest = darwin_guest_path(host);
                return guest == host ? result : url_guest_string(self, guest);
            };
        });
    }
    darwin_hook(url, @selector(fileSystemRepresentation), false, ^id(IMP original) {
        return ^const char *(NSURL *self) {
            const char *result = ((const char *(*)(id, SEL))original)(self, @selector(fileSystemRepresentation));
            if (result == nullptr || result[0] != '/' || !DARWIN_GUEST_CALLER()) {
                return result;
            }
            char guest[DARWIN_PATH_MAX];
            darwin_path_to_guest(result, guest);
            return strcmp(guest, result) == 0 ? result : @(guest).fileSystemRepresentation;
        };
    });
    darwin_hook(url, @selector(getFileSystemRepresentation:maxLength:), false, ^id(IMP original) {
        return ^BOOL(NSURL *self, char *buffer, NSUInteger length) {
            if (!DARWIN_GUEST_CALLER()) {
                return ((BOOL(*)(id, SEL, char *, NSUInteger))original)(
                    self, @selector(getFileSystemRepresentation:maxLength:), buffer, length);
            }
            char host[PATH_MAX];
            if (!((BOOL(*)(id, SEL, char *, NSUInteger))original)(self, @selector(getFileSystemRepresentation:maxLength:),
                                                                  host, sizeof(host))) {
                return NO;
            }
            char guest[DARWIN_PATH_MAX];
            if (host[0] == '/') {
                darwin_path_to_guest(host, guest);
            } else {
                strlcpy(guest, host, sizeof(guest));
            }
            return strlcpy(buffer, guest, length) < length;
        };
    });
}

// MARK: - CFURL

static bool guest_import(void) {
    return DARWIN_GUEST_THREAD();
}

static CFURLRef cf_url_create_with_file_system_path(CFAllocatorRef allocator, CFStringRef path,
                                                    CFURLPathStyle style, Boolean directory) {
    NSString *host = guest_import() && style == kCFURLPOSIXPathStyle ? darwin_host_path((__bridge NSString *)path, true)
                                                                     : (__bridge NSString *)path;
    return CFURLCreateWithFileSystemPath(allocator, (__bridge CFStringRef)host, style, directory);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFURLCreateWithFileSystemPath", cf_url_create_with_file_system_path)

static CFURLRef cf_url_create_with_file_system_path_relative_to_base(CFAllocatorRef allocator, CFStringRef path,
                                                                     CFURLPathStyle style, Boolean directory,
                                                                     CFURLRef base) {
    NSString *host = (__bridge NSString *)path;
    if (guest_import() && style == kCFURLPOSIXPathStyle) {
        host = url_host_path(host, base != nullptr);
    }
    return CFURLCreateWithFileSystemPathRelativeToBase(allocator, (__bridge CFStringRef)host, style, directory, base);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFURLCreateWithFileSystemPathRelativeToBase",
                cf_url_create_with_file_system_path_relative_to_base)

static const UInt8 *host_representation(const UInt8 *buffer, CFIndex length, bool based, char host[PATH_MAX],
                                        CFIndex *host_length) {
    *host_length = length;
    if (!guest_import() || length <= 0 || length >= PATH_MAX || (based && buffer[0] != '/')) {
        return buffer;
    }
    char path[PATH_MAX];
    memcpy(path, buffer, (size_t)length);
    path[length] = '\0';
    if (!darwin_path_to_host(path, host)) {
        return buffer;
    }
    *host_length = (CFIndex)strlen(host);
    return (const UInt8 *)host;
}

static CFURLRef cf_url_create_from_file_system_representation(CFAllocatorRef allocator, const UInt8 *buffer,
                                                              CFIndex length, Boolean directory) {
    char host[PATH_MAX];
    CFIndex host_length;
    const UInt8 *translated = host_representation(buffer, length, false, host, &host_length);
    return CFURLCreateFromFileSystemRepresentation(allocator, translated, host_length, directory);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFURLCreateFromFileSystemRepresentation", cf_url_create_from_file_system_representation)

static CFURLRef cf_url_create_from_file_system_representation_relative_to_base(CFAllocatorRef allocator,
                                                                               const UInt8 *buffer, CFIndex length,
                                                                               Boolean directory, CFURLRef base) {
    char host[PATH_MAX];
    CFIndex host_length;
    const UInt8 *translated = host_representation(buffer, length, base != nullptr, host, &host_length);
    return CFURLCreateFromFileSystemRepresentationRelativeToBase(allocator, translated, host_length, directory, base);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFURLCreateFromFileSystemRepresentationRelativeToBase",
                cf_url_create_from_file_system_representation_relative_to_base)

static CFStringRef cf_url_copy_file_system_path(CFURLRef url, CFURLPathStyle style) {
    CFStringRef host = CFURLCopyFileSystemPath(url, style);
    if (host == nullptr || !guest_import() || style != kCFURLPOSIXPathStyle) {
        return host;
    }
    NSString *guest = darwin_guest_path((__bridge NSString *)host);
    if (guest == (__bridge NSString *)host) {
        return host;
    }
    CFRelease(host);
    return (__bridge_retained CFStringRef)guest;
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFURLCopyFileSystemPath", cf_url_copy_file_system_path)

static Boolean cf_url_get_file_system_representation(CFURLRef url, Boolean resolve, UInt8 *buffer, CFIndex length) {
    if (!guest_import()) {
        return CFURLGetFileSystemRepresentation(url, resolve, buffer, length);
    }
    char host[PATH_MAX];
    if (!CFURLGetFileSystemRepresentation(url, resolve, (UInt8 *)host, sizeof(host))) {
        return false;
    }
    char guest[DARWIN_PATH_MAX];
    if (host[0] == '/') {
        darwin_path_to_guest(host, guest);
    } else {
        strlcpy(guest, host, sizeof(guest));
    }
    return length > 0 && strlcpy((char *)buffer, guest, (size_t)length) < (size_t)length;
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFURLGetFileSystemRepresentation", cf_url_get_file_system_representation)

static CFURLRef cf_url_create_with_string(CFAllocatorRef allocator, CFStringRef string, CFURLRef base) {
    CFURLRef url = CFURLCreateWithString(allocator, string, base);
    if (url == nullptr || !guest_import()) {
        return url;
    }
    NSURL *parsed = (__bridge NSURL *)url;
    if (!parsed.isFileURL || parsed.path.length == 0) {
        return url;
    }
    NSString *host = darwin_host_path(parsed.path, true);
    if ([host isEqualToString:parsed.path]) {
        return url;
    }
    NSURLComponents *components = [NSURLComponents componentsWithURL:parsed resolvingAgainstBaseURL:YES];
    components.path = host;
    NSURL *translated = components.URL;
    if (translated == nil) {
        return url;
    }
    CFRelease(url);
    return (__bridge_retained CFURLRef)translated;
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFURLCreateWithString", cf_url_create_with_string)

// MARK: - Init

void darwin_foundation_paths_init(void) {
    table_init();
    strings_init();
    file_manager_init();
    urls_init();
}
