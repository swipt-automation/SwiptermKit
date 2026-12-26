#include "runner/loader/objc.h"
#include "runner/filesystem/nodes.h"

#include "runner/loader/classes.h"
#include "runner/loader/image.h"
#include "runner/loader/symbols.h"
#include "runner/runtime.h"
#include "shared/namespace.h"

#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <TargetConditionals.h>
#include <dlfcn.h>
#include <errno.h>
#include <libgen.h>
#include <removefile.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static objc_hook_getImageName previous_image_name;

static BOOL image_name(Class cls, const char **name) {
    darwin_image *image = darwin_image_containing((uintptr_t)cls);
    if (image != nullptr) {
        *name = image->host_path;
        return YES;
    }
    return previous_image_name != nullptr && previous_image_name(cls, name);
}

typedef NSURL *(*replacement_imp)(id, SEL, NSURL *, NSError *__autoreleasing *);
static replacement_imp original_replacement;

typedef struct replacement {
    struct replacement *next;
    pid_t owner;
    dev_t device;
    ino_t inode;
    char path[];
} replacement;

static pthread_mutex_t replacement_lock = PTHREAD_MUTEX_INITIALIZER;
static replacement *replacements;

static bool replacement_exists(const replacement *item) {
    struct stat info;
    return lstat(item->path, &info) == 0 && info.st_dev == item->device && info.st_ino == item->inode;
}

void darwin_objc_discard_replacements(void) {
    if (pthread_mutex_trylock(&replacement_lock) != 0) {
        return;
    }
    replacement *item = replacements;
    replacements = nullptr;
    pthread_mutex_unlock(&replacement_lock);
    while (item) {
        replacement *next = item->next;
        if (item->owner == getpid() && replacement_exists(item)) {
            removefile(item->path, nullptr, REMOVEFILE_RECURSIVE);
        }
        free(item);
        item = next;
    }
}

static void track_replacement(const char *path) {
    struct stat info;
    if (lstat(path, &info) != 0) {
        return;
    }
    replacement *item = malloc(sizeof(*item) + strlen(path) + 1);
    if (!item) {
        return;
    }
    item->owner = getpid();
    item->device = info.st_dev;
    item->inode = info.st_ino;
    strcpy(item->path, path);

    pthread_mutex_lock(&replacement_lock);
    for (replacement **link = &replacements; *link;) {
        replacement *previous = *link;
        if (replacement_exists(previous)) {
            link = &previous->next;
        } else {
            *link = previous->next;
            free(previous);
        }
    }
    item->next = replacements;
    replacements = item;
    pthread_mutex_unlock(&replacement_lock);
}

// Foundation normally stages replacements in the host volume's .TemporaryItems or the host user's temporary directory.
static int make_replacement_directory(const char *directory, char path[PATH_MAX]) {
    char resolved[PATH_MAX];
    if (realpath(directory, resolved) == nullptr) {
        return errno;
    }
    char guest[DARWIN_PATH_MAX];
    darwin_mounts *mounts = darwin_mounts_acquire(&darwin_runtime);
    const darwin_mount *mount = darwin_mount_of_host(mounts, resolved, guest);
    int error = 0;
    if (!mount) {
        error = EACCES;
    } else if (mount->options.flags & MNT_RDONLY) {
        error = EROFS;
    }
    darwin_mounts_release(mounts);
    if (error) {
        return error;
    }
    if (snprintf(path, PATH_MAX, "%s/.swipterm-replace.XXXXXX", resolved) >= PATH_MAX) {
        return ENAMETOOLONG;
    }
    if ((mkdtemp)(path) == nullptr) {
        return errno;
    }
    darwin_host_created(path);
    return 0;
}

static NSString *foundation_constant(const char *name) {
    return *(NSString * __unsafe_unretained *)dlsym(RTLD_DEFAULT, name);
}

static NSError *replacement_error(int error) {
    NSInteger code = NSFileWriteUnknownError;
    switch (error) {
    case EACCES:
    case EPERM:
        code = NSFileWriteNoPermissionError;
        break;
    case EROFS:
        code = NSFileWriteVolumeReadOnlyError;
        break;
    case ENOSPC:
        code = NSFileWriteOutOfSpaceError;
        break;
    case ENOENT:
        code = NSFileNoSuchFileError;
        break;
    case ENAMETOOLONG:
        code = NSFileWriteInvalidFileNameError;
        break;
    }
    Class errors = objc_lookUpClass("NSError");
    NSError *cause = [errors errorWithDomain:foundation_constant("NSPOSIXErrorDomain") code:error userInfo:nil];
    NSString *key = foundation_constant("NSUnderlyingErrorKey");
    NSDictionary *info = [objc_lookUpClass("NSDictionary") dictionaryWithObject:cause forKey:key];
    return [errors errorWithDomain:foundation_constant("NSCocoaErrorDomain") code:code userInfo:info];
}

static NSURL *replacement_url(id self, SEL selector, NSURL *url, NSError *__autoreleasing *error) {
    if (atomic_load(&darwin_runtime.vfs.mounts) == nullptr) {
        return original_replacement(self, selector, url, error);
    }
    char path[PATH_MAX], directory[PATH_MAX];
    if (url == nil) {
        DARWIN_NODE(node);
        if (!darwin_namespace_resolve(&darwin_runtime, "/tmp", true, &node) ||
            darwin_node_host_path(&node, directory) != 0 || make_replacement_directory(directory, path) != 0) {
            return original_replacement(self, selector, url, error);
        }
    } else {
        const char *host = url.isFileURL ? url.fileSystemRepresentation : nullptr;
        char guest[DARWIN_PATH_MAX];
        if (!host || !darwin_guest_path_from_host(&darwin_runtime, host, guest)) {
            return original_replacement(self, selector, url, error);
        }
        int result = dirname_r(host, directory) ? make_replacement_directory(directory, path) : errno;
        if (result == EACCES || result == EROFS || result == EPERM) {
            struct stat info;
            if ((stat)(host, &info) == 0 && S_ISDIR(info.st_mode)) {
                result = make_replacement_directory(host, path);
            }
        }
        if (result) {
            if (error) {
                *error = replacement_error(result);
            }
            return nil;
        }
    }
    track_replacement(path);
    return [objc_lookUpClass("NSURL") fileURLWithFileSystemRepresentation:path isDirectory:YES relativeToURL:nil];
}

#define FOUNDATION "/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation"

static const void *file_manager_class(void) {
    Class manager = objc_lookUpClass("NSFileManager");
    if (manager != Nil) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            Method method = class_getInstanceMethod(manager, sel_registerName("_URLForReplacingItemAtURL:error:"));
            if (method) {
#ifndef DARWIN_WORKER
                atexit(darwin_objc_discard_replacements);
#endif
                original_replacement = (replacement_imp)method_getImplementation(method);
                method_setImplementation(method, (IMP)replacement_url);
            }
        });
    }
    return (__bridge const void *)manager;
}
DARWIN_OVERRIDE(FOUNDATION, "_OBJC_CLASS_$_NSFileManager", .resolve = file_manager_class)

void darwin_objc_init(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{ objc_setHook_getImageName(image_name, &previous_image_name); });
    file_manager_class();
}

static const char *guest_class_getImageName(Class cls) {
    darwin_image *image = darwin_image_containing((uintptr_t)cls);
    return image == nullptr ? class_getImageName(cls) : image->path;
}
DARWIN_OVERRIDE(DARWIN_LIBOBJC, "_class_getImageName", .address = guest_class_getImageName)

static const char **guest_objc_copyClassNamesForImage(const char *path, unsigned int *count) {
    darwin_loader_lock();
    darwin_image *image = darwin_image_named(path, darwin_images_published);
    const char **names = objc_copyClassNamesForImage(image != nullptr ? image->host_path : path, count);
    darwin_loader_unlock();
    return names;
}
DARWIN_OVERRIDE(DARWIN_LIBOBJC, "_objc_copyClassNamesForImage", .address = guest_objc_copyClassNamesForImage)

// MARK: - Lookups that must not find placeholders

static Class guest_objc_getClass(const char *name) {
    return darwin_provided_class(objc_getClass(name));
}
DARWIN_OVERRIDE(DARWIN_LIBOBJC, "_objc_getClass", .address = guest_objc_getClass)

static Class guest_objc_lookUpClass(const char *name) {
    return darwin_provided_class(objc_lookUpClass(name));
}
DARWIN_OVERRIDE(DARWIN_LIBOBJC, "_objc_lookUpClass", .address = guest_objc_lookUpClass)

static Class guest_objc_getMetaClass(const char *name) {
    return object_getClass(guest_objc_getClass(name));
}
DARWIN_OVERRIDE(DARWIN_LIBOBJC, "_objc_getMetaClass", .address = guest_objc_getMetaClass)

static Class guest_NSClassFromString(NSString *name) {
    Class (*lookup)(NSString *) = dlsym(RTLD_DEFAULT, "NSClassFromString");
    return darwin_provided_class(lookup(name));
}
DARWIN_OVERRIDE(FOUNDATION, "_NSClassFromString", .address = guest_NSClassFromString)

#if TARGET_OS_IOS
// MARK: - NSColor

// UIKit has an NSColor since iOS 17. AppKit of the container adds its methods to either class, so that it has to exist
// before AppKit is bound.
static const void *color_class(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (objc_lookUpClass("NSColor") == Nil) {
            objc_registerClassPair(objc_allocateClassPair(objc_lookUpClass("UIColor"), "NSColor", 0));
        }
    });
    return (__bridge const void *)objc_lookUpClass("NSColor");
}

static const void *color_metaclass(void) {
    return (__bridge const void *)object_getClass((__bridge Class)color_class());
}

#define UIKIT "/System/Library/Frameworks/UIKit.framework/UIKit"
DARWIN_OVERRIDE(UIKIT, "_OBJC_CLASS_$_NSColor", .resolve = color_class)
DARWIN_OVERRIDE(UIKIT, "_OBJC_METACLASS_$_NSColor", .resolve = color_metaclass)
#endif
