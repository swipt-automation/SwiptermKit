#import <Foundation/Foundation.h>
#import "swipterm.h"
#include <dlfcn.h>

extern id MTLCreateSystemDefaultDevice(void) NS_RETURNS_RETAINED;

SWIPTERM_EXPORT NSArray *MTLCopyAllDevices(void) NS_RETURNS_RETAINED {
    static NSArray *(*native)(void) NS_RETURNS_RETAINED;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *metal = dlopen("@host/System/Library/Frameworks/Metal.framework/Versions/A/Metal", RTLD_LAZY);
        native = dlsym(metal, "MTLCopyAllDevices");
    });
    if (native) return native();
    id device = MTLCreateSystemDefaultDevice();
    return device ? @[device] : @[];
}
