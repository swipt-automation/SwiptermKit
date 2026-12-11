// macOS interfaces that the host's Foundation lacks. Defining them as categories of host classes also keeps this
// library one image for every process, as the routes of its hooks need.
#import "foundation.h"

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
    return home == nil ? nil : [NSURL fileURLWithPath:home isDirectory:YES];
}

@end
