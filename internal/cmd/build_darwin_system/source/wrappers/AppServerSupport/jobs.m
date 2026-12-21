#import <Foundation/Foundation.h>
#import "swipterm.h"

SWIPTERM_EXPORT
@interface OSLaunchdDomain : NSObject
+ (instancetype)systemDomain;
@end

@implementation OSLaunchdDomain
+ (instancetype)systemDomain {
    return [self new];
}

- (NSString *)description {
    return @"<OSLaunchdDomain type 1, handle 0>";
}
@end

SWIPTERM_EXPORT
@interface OSLaunchdJob : NSObject
- (instancetype)initWithPlist:(xpc_object_t)plist domain:(OSLaunchdDomain *)domain;
+ (instancetype)copyJobWithLabel:(NSString *)label domain:(OSLaunchdDomain *)domain;
- (BOOL)submit:(NSError **)error;
@end

@implementation OSLaunchdJob {
    xpc_object_t _plist;
}

- (instancetype)initWithPlist:(xpc_object_t)plist domain:(OSLaunchdDomain *)domain {
    if (!domain || !plist || xpc_get_type(plist) != XPC_TYPE_DICTIONARY) {
        return nil;
    }
    self = [super init];
    if (self) {
        _plist = xpc_copy(plist);
    }
    return self;
}

+ (instancetype)copyJobWithLabel:(NSString *)label domain:(OSLaunchdDomain *)domain {
    if (label.length == 0 || domain == nil) {
        return nil;
    }
    xpc_object_t result = swipterm_launch_job(label.UTF8String, nil);
    return result ? [[self alloc] initWithPlist:result domain:domain] : nil;
}

- (BOOL)submit:(NSError **)error {
    const char *label = xpc_dictionary_get_string(_plist, "Label");
    if (label && *label && swipterm_launch_job(label, _plist)) {
        return YES;
    }
    if (error) {
        *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:(label && *label ? errno : EINVAL) userInfo:nil];
    }
    return NO;
}
@end
