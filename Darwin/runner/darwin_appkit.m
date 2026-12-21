#import <Foundation/Foundation.h>
#import <objc/runtime.h>

#include "darwin_appkit.h"
#include "darwin_internal.h"
#include "darwin_routes.h"
#include <dlfcn.h>

#if TARGET_OS_IOS

#define APPKIT "/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit"

@interface NSWorkspace : NSObject
@end

@implementation NSWorkspace
+ (instancetype)sharedWorkspace {
    static NSWorkspace *workspace;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        workspace = [self new];
    });
    return workspace;
}

static BOOL accessibility_setting(const char *name) {
    darwin_host_library *ui = darwin_host_library_open("/System/Library/Frameworks/UIKit.framework/UIKit");
    BOOL (*enabled)(void) = ui ? dlsym(darwin_host_library_handle(ui), name) : nullptr;
    return enabled && enabled();
}

- (BOOL)accessibilityDisplayShouldReduceMotion {
    return accessibility_setting("UIAccessibilityIsReduceMotionEnabled");
}

- (BOOL)isVoiceOverEnabled {
    return accessibility_setting("UIAccessibilityIsVoiceOverRunning");
}
@end

@interface NSResponder (AppKitBindings)
@end

@implementation NSResponder (AppKitBindings)
- (NSArray *)exposedBindings {
    return [objc_lookUpClass("NSArray") array];
}

- (void)bind:(NSString *)name toObject:(id)object withKeyPath:(NSString *)path options:(NSDictionary *)options {
    [objc_lookUpClass("NSException")
         raise:[objc_lookUpClass("NSString") stringWithUTF8String:"NSInvalidArgumentException"]
        format:[objc_lookUpClass("NSString") stringWithUTF8String:"%@ does not expose the binding %@"], self, name];
}

- (NSDictionary *)infoForBinding:(NSString *)name {
    return nil;
}

- (void)unbind:(NSString *)name {
}
@end

// DVTObjectBindingUtilities replaces NSObject's exposedBindings implementation during initialization.
static Method guest_instance_method(Class cls, SEL selector) {
    Method method = class_getInstanceMethod(cls, selector);
    if (!method && cls == NSObject.class &&
        (selector == @selector(exposedBindings) || selector == @selector(bind:toObject:withKeyPath:options:) ||
         selector == @selector(infoForBinding:) || selector == @selector(unbind:))) {
        return class_getInstanceMethod(NSResponder.class, selector);
    }
    return method;
}
DARWIN_OVERRIDE(DARWIN_LIBOBJC, "_class_getInstanceMethod", .address = guest_instance_method)

static Class view_superclass(Class cls, SEL) {
    Class parent = class_getSuperclass(cls);
    return parent == objc_lookUpClass("UIView") || parent == objc_lookUpClass("WAKView") ? NSView.class : parent;
}

bool darwin_appkit_resolve(const char *library, const char *symbol, uintptr_t *address) {
    static const char class_prefix[] = "_OBJC_CLASS_$_";
    static const char meta_prefix[] = "_OBJC_METACLASS_$_";
    bool meta = strncmp(symbol, meta_prefix, sizeof(meta_prefix) - 1) == 0;
    if (!meta && strncmp(symbol, class_prefix, sizeof(class_prefix) - 1) != 0) {
        return false;
    }
    const char *name = symbol + (meta ? sizeof(meta_prefix) : sizeof(class_prefix)) - 1;

    char flat[DARWIN_PATH_MAX];
    darwin_library_flat_name(library, flat, sizeof(flat));
    // IBIntegratorManager walks +superclass and requires an integrator for every ancestor up to NSView.
    if ((strcmp(flat, "/System/Library/Frameworks/WebKit.framework/WebKit") == 0 &&
         (strcmp(name, "WKWebView") == 0 || strcmp(name, "WebView") == 0)) ||
        (strcmp(flat, "/System/Library/Frameworks/PDFKit.framework/PDFKit") == 0 &&
         (strcmp(name, "PDFView") == 0 || strcmp(name, "PDFThumbnailView") == 0))) {
        Class cls = objc_lookUpClass(name);
        if (cls && !meta) {
            darwin_objc_route(object_getClass(cls), @selector(superclass), (IMP)view_superclass);
        }
        return false;
    }
    Class cls = darwin_appkit_class(flat, name);
    if (!cls) {
        return false;
    }
    *address = (uintptr_t)(meta ? object_getClass(cls) : cls);
    return true;
}

static const void *cocoa_framework(void) {
    static NSString *framework;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        framework = [objc_lookUpClass("NSString") stringWithUTF8String:"IBCocoaFramework"];
    });
    return &framework;
}
DARWIN_OVERRIDE(APPKIT, "_IBCocoaFramework", .resolve = cocoa_framework)

// A command-line guest has no application registration or connection to a window server.
static int32_t set_application_is_daemon(Boolean daemon) {
    return daemon ? 0 : -4;
}
DARWIN_OVERRIDE("/System/Library/Frameworks/ApplicationServices.framework/Versions/A/ApplicationServices",
                "_SetApplicationIsDaemon", .address = set_application_is_daemon)

#endif
