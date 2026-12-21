#import "appkit.h"

SWIPTERM_EXPORT NSString *const IBCocoaFramework = @"IBCocoaFramework";

@implementation NSResponder
- (BOOL)acceptsFirstResponder {
    return NO;
}

- (BOOL)becomeFirstResponder {
    return YES;
}

- (BOOL)resignFirstResponder {
    return YES;
}
@end

@interface NSObject (AppKitBindings)
@end

@implementation NSObject (AppKitBindings)
- (NSArray *)exposedBindings {
    return [NSArray array];
}

- (void)bind:(NSString *)name toObject:(id)object withKeyPath:(NSString *)path options:(NSDictionary *)options {
    [NSException
         raise:@"NSInvalidArgumentException"
        format:@"%@ does not expose the binding %@", self, name];
}

- (NSDictionary *)infoForBinding:(NSString *)name {
    return nil;
}

- (void)unbind:(NSString *)name {
}
@end
