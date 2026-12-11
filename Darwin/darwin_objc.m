#import <CoreFoundation/CoreFoundation.h>
#import <objc/objc-exception.h>
#import <objc/runtime.h>

#include "darwin_libc.h"

#include <stdatomic.h>

// MARK: - Routes

// The private interface of the container's libraries that adapt host classes: swipterm_objc_route(cls, selector,
// guest_caller, guest_thread) makes `selector` of `cls` reach `guest_caller` when guest code sends it, `guest_thread`
// when other code sends it on a guest thread, and otherwise (or where either is null) the implementation it had, which
// it returns. Code that sends it on a thread of no process never enters guest code. Routing a method again replaces
// its guest implementations.

enum : size_t {
    ROUTES = 2048,
    ROUTE_STUB_SIZE = 8,
};

extern const uint32_t darwin_route_stubs[];
uintptr_t darwin_route_originals[ROUTES];

typedef struct {
    Class cls;
    SEL selector;
    _Atomic(IMP) guest_caller;
    _Atomic(IMP) guest_thread;
} route;

static route routes[ROUTES];
static size_t route_count;
static pthread_mutex_t route_lock = PTHREAD_MUTEX_INITIALIZER;

static bool guest_code(const void *address) {
    uintptr_t value = (uintptr_t)address;
    return darwin_exec_contains(value) || darwin_interp_return_address(value);
}

// Called by the route stub `index` on a guest thread, with the return address of the message send.
IMP darwin_route_target(size_t index, uintptr_t caller);
IMP darwin_route_target(size_t index, uintptr_t caller) {
    route *entry = &routes[index];
    IMP guest_caller = atomic_load_explicit(&entry->guest_caller, memory_order_acquire);
    IMP guest_thread = atomic_load_explicit(&entry->guest_thread, memory_order_acquire);
    if (guest_caller != nullptr && guest_code((const void *)caller)) {
        return guest_caller;
    }
    return guest_thread != nullptr ? guest_thread : (IMP)darwin_route_originals[index];
}

static IMP shim_swipterm_objc_route(Class cls, SEL selector, IMP guest_caller, IMP guest_thread) {
    Method method = cls == Nil ? nullptr : class_getInstanceMethod(cls, selector);
    if (method == nullptr) {
        return nullptr;
    }
    guest_caller = darwin_guest_function((const void *)guest_caller);
    guest_thread = darwin_guest_function((const void *)guest_thread);
    pthread_mutex_lock(&route_lock);
    size_t index = 0;
    while (index < route_count && (routes[index].cls != cls || routes[index].selector != selector)) {
        index++;
    }
    if (index == route_count) {
        if (route_count == ROUTES) {
            pthread_mutex_unlock(&route_lock);
            darwin_log("darwin: objc routes: more than %zu methods\n", (size_t)ROUTES);
            return nullptr;
        }
        route_count++;
        routes[index].cls = cls;
        routes[index].selector = selector;
        darwin_route_originals[index] = (uintptr_t)method_getImplementation(method);
    }
    atomic_store_explicit(&routes[index].guest_caller, guest_caller, memory_order_release);
    atomic_store_explicit(&routes[index].guest_thread, guest_thread, memory_order_release);
    IMP stub = (IMP)((uintptr_t)darwin_route_stubs + index * ROUTE_STUB_SIZE);
    // A method that `cls` inherits gets a definition of its own there.
    if (!class_addMethod(cls, selector, stub, method_getTypeEncoding(method))) {
        method_setImplementation(class_getInstanceMethod(cls, selector), stub);
    }
    IMP original = (IMP)darwin_route_originals[index];
    pthread_mutex_unlock(&route_lock);
    return original;
}
DARWIN_SHIM_AS(swipterm_objc_route, shim_swipterm_objc_route)

// MARK: - Process objects

// swipterm_process_object(key, candidate): the object that container libraries keep under `key` for the current
// process, which keeps `candidate` there when it has none, until the process ends.

static pthread_mutex_t objects_lock = PTHREAD_MUTEX_INITIALIZER;

static CFTypeRef shim_swipterm_process_object(CFStringRef key, CFTypeRef candidate) {
    darwin_process *process = darwin_process_current();
    if (process == nullptr || key == nullptr) {
        return nullptr;
    }
    pthread_mutex_lock(&objects_lock);
    if (process->objects == nullptr) {
        process->objects =
            CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }
    CFTypeRef object = CFDictionaryGetValue(process->objects, key);
    if (object == nullptr && candidate != nullptr) {
        CFDictionarySetValue(process->objects, key, candidate);
        object = candidate;
    }
    pthread_mutex_unlock(&objects_lock);
    return object;
}
DARWIN_SHIM_AS(swipterm_process_object, shim_swipterm_process_object)

void darwin_objc_process_exit(darwin_process *process) {
    pthread_mutex_lock(&objects_lock);
    CFMutableDictionaryRef objects = process->objects;
    process->objects = nullptr;
    pthread_mutex_unlock(&objects_lock);
    if (objects != nullptr) {
        CFRelease(objects);
    }
}

// MARK: - Uncaught exceptions

static objc_uncaught_exception_handler uncaught_handler;

static void uncaught_ignore(id exception) {
    (void)exception;
}

void darwin_objc_exceptions_init(void) {
    uncaught_handler = objc_setUncaughtExceptionHandler(uncaught_ignore);
    objc_setUncaughtExceptionHandler(uncaught_handler);
}

void darwin_objc_report_uncaught(void) {
    @try {
        objc_exception_rethrow();
    } @catch (id exception) {
        if (uncaught_handler != nullptr) {
            uncaught_handler(exception);
        }
    }
}
