// macOS interfaces that the host's Foundation lacks.
#import "foundation.h"
#import <objc/runtime.h>

#include <dlfcn.h>

@implementation NSFileManager (SwiptermMacOS)

// The host's home directory of the user; guests reach their own through the hook of paths.m.
- (NSURL *)homeDirectoryForUser:(NSString *)user {
    static NSString *(*home_for_user)(NSString *);
    if (home_for_user == nullptr) {
        home_for_user = dlsym(dlopen("@host/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation",
                                     RTLD_LAZY),
                              "NSHomeDirectoryForUser");
    }
    NSString *home = home_for_user == nullptr ? nil : home_for_user(user);
    return url_for_host_path(home, YES);
}

@end

// DVTFoundation installs its DVTAssertionOverrides category and exchanges the raw dispatch method
// even in command-line tools that never receive Apple events.
@interface SwiptermAppleEventManager : NSObject
@end

@implementation SwiptermAppleEventManager

+ (instancetype)sharedAppleEventManager {
    static dispatch_once_t once;
    static SwiptermAppleEventManager *manager;
    dispatch_once(&once, ^{
        manager = [SwiptermAppleEventManager new];
    });
    return manager;
}

- (NSAppleEventDescriptor *)currentAppleEvent {
    return nil;
}

- (NSAppleEventDescriptor *)currentReplyAppleEvent {
    return nil;
}

- (OSErr)dispatchRawAppleEvent:(const AppleEvent *)event withRawReply:(AppleEvent *)reply handlerRefCon:(SRefCon)refCon {
    return errAEEventNotHandled;
}

@end

@implementation NSNumberFormatter (SwiptermMacOS)

- (BOOL)hasThousandSeparators {
    return self.usesGroupingSeparator;
}

- (void)setHasThousandSeparators:(BOOL)enabled {
    self.usesGroupingSeparator = enabled;
}

- (NSString *)thousandSeparator {
    return self.groupingSeparator;
}

- (void)setThousandSeparator:(NSString *)separator {
    self.groupingSeparator = separator;
    self.usesGroupingSeparator = YES;
}

@end

// NSObject's scripting comparisons are used by document types even outside AppleScript.
static BOOL equal_to(id self, SEL, id other) {
    return [self isEqual:other];
}

static BOOL not_equal_to(id self, SEL, id other) {
    return ![self isEqual:other];
}

__attribute__((constructor)) static void comparisons_init(void) {
    const char *types = method_getTypeEncoding(class_getInstanceMethod(NSObject.class, @selector(isEqual:)));
    class_addMethod(NSObject.class, @selector(isEqualTo:), (IMP)equal_to, types);
    class_addMethod(NSObject.class, @selector(isNotEqualTo:), (IMP)not_equal_to, types);
}
