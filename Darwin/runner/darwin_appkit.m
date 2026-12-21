#import <Foundation/Foundation.h>
#import <objc/runtime.h>

#include "darwin_internal.h"

#if TARGET_OS_IOS

#define APPKIT "/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit"

// Command-line tools load plug-ins with view controller subclasses. Their Swift metadata
// needs a registered superclass even when the tool never instantiates a view.
@interface SwiptermResponder : NSObject
@end

@implementation SwiptermResponder
@end

@interface SwiptermViewController : SwiptermResponder
@end

@implementation SwiptermViewController
@end

static NSArray *exposed_bindings(id, SEL) {
    return [objc_lookUpClass("NSArray") array];
}

static void bind(id self, SEL, NSString *name, id, NSString *, NSDictionary *) {
    [objc_lookUpClass("NSException")
         raise:[objc_lookUpClass("NSString") stringWithUTF8String:"NSInvalidArgumentException"]
        format:[objc_lookUpClass("NSString") stringWithUTF8String:"%@ does not expose the binding %@"], self, name];
}

static NSDictionary *binding_info(id, SEL, NSString *) {
    return nil;
}

static void unbind(id, SEL, NSString *) {
}

static pthread_once_t bindings_once = PTHREAD_ONCE_INIT;

static void install_bindings(void) {
    Class root = NSObject.class;
    class_addMethod(root, sel_registerName("exposedBindings"), (IMP)exposed_bindings, "@@:");
    class_addMethod(root, sel_registerName("bind:toObject:withKeyPath:options:"), (IMP)bind, "v@:@@@@");
    class_addMethod(root, sel_registerName("infoForBinding:"), (IMP)binding_info, "@@:@");
    class_addMethod(root, sel_registerName("unbind:"), (IMP)unbind, "v@:@");
}

#define APPKIT_OVERRIDE(symbol, cls) \
    static const void *resolve_##symbol(void) { \
        pthread_once(&bindings_once, install_bindings); \
        return (__bridge const void *)(cls); \
    } \
    DARWIN_OVERRIDE(APPKIT, "_OBJC_" #symbol, .resolve = resolve_##symbol)

APPKIT_OVERRIDE(CLASS_$_NSResponder, SwiptermResponder.class)
APPKIT_OVERRIDE(METACLASS_$_NSResponder, object_getClass(SwiptermResponder.class))
APPKIT_OVERRIDE(CLASS_$_NSViewController, SwiptermViewController.class)
APPKIT_OVERRIDE(METACLASS_$_NSViewController, object_getClass(SwiptermViewController.class))

// A command-line guest has no application registration or connection to a window server.
static int32_t set_application_is_daemon(Boolean daemon) {
    return daemon ? 0 : -4;
}
DARWIN_OVERRIDE("/System/Library/Frameworks/ApplicationServices.framework/Versions/A/ApplicationServices",
                "_SetApplicationIsDaemon", .address = set_application_is_daemon)

#endif
