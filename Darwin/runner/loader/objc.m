#include "runner/loader/objc.h"

#include "runner/loader/classes.h"
#include "runner/loader/image.h"
#include "runner/loader/symbols.h"

#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <TargetConditionals.h>
#include <dlfcn.h>

static objc_hook_getImageName previous_image_name;

static BOOL image_name(Class cls, const char **name) {
    darwin_image *image = darwin_image_containing((uintptr_t)cls);
    if (image != nullptr) {
        *name = image->host_path;
        return YES;
    }
    return previous_image_name != nullptr && previous_image_name(cls, name);
}

void darwin_objc_init(void) {
    objc_setHook_getImageName(image_name, &previous_image_name);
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
DARWIN_OVERRIDE("/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation", "_NSClassFromString",
                .address = guest_NSClassFromString)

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
