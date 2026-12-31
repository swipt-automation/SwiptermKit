#include "runner/loader/routes.h"

#include "runner/loader/image.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/hold.h"
#include "shared/log.h"

#import <objc/runtime.h>
#include <ptrauth.h>
#include <stdlib.h>

enum : size_t { ROUTE_STUB_SIZE = 8 };

extern const uint32_t darwin_route_stubs[];

typedef struct {
    Class cls;
    SEL selector;
    _Atomic(IMP) guest;
    IMP original;
} route;

static route routes[DARWIN_ROUTES];
static size_t route_count;

IMP darwin_route_target(size_t index, uintptr_t caller);

IMP darwin_route_target(size_t index, uintptr_t caller) {
    const route *entry = &routes[index];
    return darwin_image_containing(caller) != nullptr ? entry->guest : entry->original;
}

static IMP objc_route(Class cls, SEL selector, IMP guest) {
    Method method = class_getInstanceMethod(cls, selector);
    darwin_mutex_lock(&darwin_locks.route);
    size_t index = 0;
    while (index < route_count && (routes[index].cls != cls || routes[index].selector != selector)) {
        index++;
    }
    if (index == DARWIN_ROUTES) {
        darwin_log("objc: too many routed methods\n");
        abort();
    }
    if (index == route_count) {
        route_count++;
        routes[index].cls = cls;
        routes[index].selector = selector;
        routes[index].original = method_getImplementation(method);
    }
    routes[index].guest = guest;
    IMP stub = (IMP)((uintptr_t)darwin_route_stubs + index * ROUTE_STUB_SIZE);
    if (!class_addMethod(cls, selector, stub, method_getTypeEncoding(method))) {
        method_setImplementation(method, stub);
    }
    IMP original = routes[index].original;
    darwin_mutex_unlock(&darwin_locks.route);
    return original;
}
DARWIN_SHIM_AS(swipterm_objc_route, objc_route)

static IMP objc_original(Class cls, SEL selector) {
    Method method = class_getInstanceMethod(cls, selector);
    if (method == nullptr) {
        return nullptr;
    }
    IMP implementation = method_getImplementation(method);
    for (;;) {
        uintptr_t address = (uintptr_t)ptrauth_strip(implementation, ptrauth_key_function_pointer);
        uintptr_t offset = address - (uintptr_t)darwin_route_stubs;
        if (offset >= DARWIN_ROUTES * ROUTE_STUB_SIZE) {
            return implementation;
        }
        implementation = routes[offset / ROUTE_STUB_SIZE].original;
    }
}
DARWIN_SHIM_AS(swipterm_objc_original, objc_original)
