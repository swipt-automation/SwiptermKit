#import <Foundation/Foundation.h>
#import <objc/runtime.h>

#include "darwin_internal.h"
#include <dlfcn.h>

#if TARGET_OS_IOS
#define METAL "/System/Library/Frameworks/Metal.framework/Metal"

static NSArray *copy_all_devices(void) NS_RETURNS_RETAINED {
    darwin_host_library *metal = darwin_host_library_open(METAL);
    id (*create_default_device)(void) NS_RETURNS_RETAINED =
        metal ? dlsym(darwin_host_library_handle(metal), "MTLCreateSystemDefaultDevice") : nullptr;
    id device = create_default_device ? create_default_device() : nil;
    Class array = objc_lookUpClass("NSArray");
    return device ? [array arrayWithObject:device] : [array array];
}

static const void *resolve_copy_all_devices(void) {
    darwin_host_library *metal = darwin_host_library_open(METAL);
    void *native = metal ? dlsym(darwin_host_library_handle(metal), "MTLCopyAllDevices") : nullptr;
    return native ?: (const void *)copy_all_devices;
}
DARWIN_OVERRIDE(METAL, "_MTLCopyAllDevices", .resolve = resolve_copy_all_devices)

#endif
