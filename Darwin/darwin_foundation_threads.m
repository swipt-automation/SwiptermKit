// The threads, run loops and operation queues of guest processes, which Foundation keeps for the host process.
#import <Foundation/Foundation.h>

#include "darwin_internal.h"

#import <objc/message.h>
#import <objc/runtime.h>

#define GUEST_THREAD() (darwin_thread_current() != nullptr)

// Replaces the implementation of `selector` that `cls` itself defines (not one it inherits) with the block that
// `factory` makes from the current implementation.
static void hook(Class cls, SEL selector, bool class_method, id (^factory)(IMP original)) {
    Class target = class_method ? object_getClass(cls) : cls;
    Method method = target == Nil ? nullptr : class_getInstanceMethod(target, selector);
    Class superclass = class_getSuperclass(target);
    if (method == nullptr || (superclass != Nil && class_getInstanceMethod(superclass, selector) == method)) {
        return;
    }
    method_setImplementation(method, imp_implementationWithBlock(factory(method_getImplementation(method))));
}

// MARK: - Process state

@interface DarwinThreadState : NSObject
@property(nonatomic, strong) NSThread *mainThread;
@property(nonatomic, strong) NSRunLoop *mainRunLoop;
@property(nonatomic, strong) NSOperationQueue *mainOperationQueue;
@end

@implementation DarwinThreadState
@end

static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;

// The state of the current process, created on first use; nil on threads of no process.
static DarwinThreadState *thread_state(void) {
    darwin_process *process = darwin_process_current();
    if (process == nullptr) {
        return nil;
    }
    pthread_mutex_lock(&state_lock);
    DarwinThreadState *state = (__bridge DarwinThreadState *)(void *)process->foundation;
    if (state == nil) {
        state = [DarwinThreadState new];
        process->foundation = (__bridge_retained void *)state;
    }
    pthread_mutex_unlock(&state_lock);
    return state;
}

void darwin_foundation_process_exit(darwin_process *process) {
    pthread_mutex_lock(&state_lock);
    void *state = process->foundation;
    process->foundation = nullptr;
    pthread_mutex_unlock(&state_lock);
    if (state != nullptr) {
        CFBridgingRelease(state);
    }
}

// MARK: - Context

// Host threads that Foundation starts for work a guest submitted (NSThread, NSOperation) run that work in the
// process of the guest that submitted it.

static char context_key;
static NSMutableSet<NSString *> *bound_methods;

typedef struct {
    IMP original;
    SEL selector;
    void *self;
} bound_call;

static void bound_run(void *argument) {
    bound_call *call = argument;
    DARWIN_GUEST_CALL(void (*)(IMP, void *, SEL))(call->original, call->self, call->selector);
}

static void bind_method(Class cls, SEL selector) {
    for (Class current = cls; current != Nil; current = class_getSuperclass(current)) {
        NSString *key = [NSString stringWithFormat:@"%s %s", class_getName(current), sel_getName(selector)];
        @synchronized(bound_methods) {
            if ([bound_methods containsObject:key]) {
                continue;
            }
            [bound_methods addObject:key];
        }
        hook(current, selector, false, ^id(IMP original) {
            return ^(void *self) {
                NSValue *value = objc_getAssociatedObject((__bridge id)self, &context_key);
                if (value == nil || GUEST_THREAD()) {
                    ((void (*)(void *, SEL))original)(self, selector);
                    return;
                }
                darwin_process_ref process;
                [value getValue:&process size:sizeof(process)];
                bound_call call = {original, selector, self};
                darwin_context_run(process, bound_run, &call);
            };
        });
    }
}

// Makes `selector` of `object` run in the process of the current guest thread, whichever thread calls it.
static void bind_object(id object, SEL selector) {
    if (!GUEST_THREAD() || object == nil) {
        return;
    }
    darwin_process_ref process = darwin_context_current();
    objc_setAssociatedObject(object, &context_key, [NSValue valueWithBytes:&process objCType:@encode(darwin_process_ref)],
                             OBJC_ASSOCIATION_RETAIN);
    bind_method(object_getClass(object), selector);
}

static id wrap_block(id block) {
    if (!GUEST_THREAD() || block == nil) {
        return block;
    }
    return (__bridge_transfer id)darwin_context_wrap_block((__bridge const void *)block);
}

// MARK: - Main thread

static NSThread *main_thread(DarwinThreadState *state) {
    if (state.mainThread == nil && darwin_dispatch_is_main_thread()) {
        state.mainThread = NSThread.currentThread;
        state.mainRunLoop = NSRunLoop.currentRunLoop;
    }
    return state.mainThread;
}

static NSOperationQueue *main_operation_queue(DarwinThreadState *state) {
    @synchronized(state) {
        if (state.mainOperationQueue == nil) {
            NSOperationQueue *queue = [[NSOperationQueue alloc] init];
            queue.name = @"NSOperationQueue Main Queue";
            queue.maxConcurrentOperationCount = 1;
            queue.underlyingQueue = (__bridge dispatch_queue_t)darwin_dispatch_main_queue(darwin_process_current());
            state.mainOperationQueue = queue;
        }
        return state.mainOperationQueue;
    }
}

static void perform_on_main(id target, SEL selector, id argument, BOOL wait) {
    void (^perform)(void) = ^{
        ((void (*)(id, SEL, id))objc_msgSend)(target, selector, argument);
    };
    if (wait && darwin_dispatch_is_main_thread()) {
        perform();
        return;
    }
    dispatch_queue_t queue = (__bridge dispatch_queue_t)darwin_dispatch_main_queue(darwin_process_current());
    void (^wrapped)(void) = (__bridge_transfer id)darwin_dispatch_wrap((__bridge const void *)perform);
    if (wait) {
        dispatch_sync(queue, wrapped);
    } else {
        dispatch_async(queue, wrapped);
    }
}

typedef struct {
    IMP original;
    void *self;
} operation_start;

static void operation_start_run(void *argument) {
    operation_start *call = argument;
    ((void (*)(void *, SEL))call->original)(call->self, @selector(start));
}

static void main_thread_init(void) {
    // Foundation starts the operations of the main operation queue on threads of its underlying queue, the main queue.
    hook(NSOperation.class, @selector(start), false, ^id(IMP original) {
        return ^(void *self) {
            operation_start call = {original, self};
            if (!darwin_dispatch_main_hop(operation_start_run, &call)) {
                operation_start_run(&call);
            }
        };
    });
    Class thread = NSThread.class;
    hook(thread, @selector(isMainThread), true, ^id(IMP original) {
        return ^BOOL(id self) {
            return GUEST_THREAD() ? darwin_dispatch_is_main_thread()
                                         : ((BOOL(*)(id, SEL))original)(self, @selector(isMainThread));
        };
    });
    hook(thread, @selector(isMainThread), false, ^id(IMP original) {
        return ^BOOL(id self) {
            DarwinThreadState *state = GUEST_THREAD() ? thread_state() : nil;
            return state != nil ? self == main_thread(state)
                                : ((BOOL(*)(id, SEL))original)(self, @selector(isMainThread));
        };
    });
    hook(thread, @selector(mainThread), true, ^id(IMP original) {
        return ^NSThread *(id self) {
            DarwinThreadState *state = GUEST_THREAD() ? thread_state() : nil;
            NSThread *result = state == nil ? nil : main_thread(state);
            return result ?: ((NSThread * (*)(id, SEL)) original)(self, @selector(mainThread));
        };
    });
    hook(NSRunLoop.class, @selector(mainRunLoop), true, ^id(IMP original) {
        return ^NSRunLoop *(id self) {
            DarwinThreadState *state = GUEST_THREAD() ? thread_state() : nil;
            NSRunLoop *result = state == nil || main_thread(state) == nil ? nil : state.mainRunLoop;
            return result ?: ((NSRunLoop * (*)(id, SEL)) original)(self, @selector(mainRunLoop));
        };
    });
    hook(NSOperationQueue.class, @selector(mainQueue), true, ^id(IMP original) {
        return ^NSOperationQueue *(id self) {
            DarwinThreadState *state = GUEST_THREAD() ? thread_state() : nil;
            return state != nil ? main_operation_queue(state)
                                : ((NSOperationQueue * (*)(id, SEL)) original)(self, @selector(mainQueue));
        };
    });
    // Outside operations, the main thread's current queue is the main queue.
    hook(NSOperationQueue.class, @selector(currentQueue), true, ^id(IMP original) {
        return ^NSOperationQueue *(id self) {
            NSOperationQueue *result = ((NSOperationQueue * (*)(id, SEL)) original)(self, @selector(currentQueue));
            DarwinThreadState *state = GUEST_THREAD() ? thread_state() : nil;
            if (state != nil && result == nil && darwin_dispatch_is_main_thread()) {
                return main_operation_queue(state);
            }
            return result;
        };
    });
    Class object = NSObject.class;
    hook(object, @selector(performSelectorOnMainThread:withObject:waitUntilDone:), false, ^id(IMP original) {
        return ^(id self, SEL selector, id argument, BOOL wait) {
            if (!GUEST_THREAD()) {
                ((void (*)(id, SEL, SEL, id, BOOL))original)(
                    self, @selector(performSelectorOnMainThread:withObject:waitUntilDone:), selector, argument, wait);
                return;
            }
            perform_on_main(self, selector, argument, wait);
        };
    });
    hook(object, @selector(performSelectorOnMainThread:withObject:waitUntilDone:modes:), false,
                ^id(IMP original) {
                    return ^(id self, SEL selector, id argument, BOOL wait, NSArray *modes) {
                        if (!GUEST_THREAD()) {
                            ((void (*)(id, SEL, SEL, id, BOOL, NSArray *))original)(
                                self, @selector(performSelectorOnMainThread:withObject:waitUntilDone:modes:), selector,
                                argument, wait, modes);
                            return;
                        }
                        perform_on_main(self, selector, argument, wait);
                    };
                });
    hook(object, @selector(performSelector:onThread:withObject:waitUntilDone:modes:), false, ^id(IMP original) {
        return ^(id self, SEL selector, NSThread *target, id argument, BOOL wait, NSArray *modes) {
            DarwinThreadState *state = GUEST_THREAD() ? thread_state() : nil;
            if (state != nil && target == main_thread(state)) {
                perform_on_main(self, selector, argument, wait);
                return;
            }
            ((void (*)(id, SEL, SEL, NSThread *, id, BOOL, NSArray *))original)(
                self, @selector(performSelector:onThread:withObject:waitUntilDone:modes:), selector, target, argument,
                wait, modes);
        };
    });
    hook(object, @selector(performSelector:onThread:withObject:waitUntilDone:), false, ^id(IMP original) {
        return ^(id self, SEL selector, NSThread *target, id argument, BOOL wait) {
            DarwinThreadState *state = GUEST_THREAD() ? thread_state() : nil;
            if (state != nil && target == main_thread(state)) {
                perform_on_main(self, selector, argument, wait);
                return;
            }
            ((void (*)(id, SEL, SEL, NSThread *, id, BOOL))original)(
                self, @selector(performSelector:onThread:withObject:waitUntilDone:), selector, target, argument, wait);
        };
    });
}

// MARK: - Threads and operations

static void workers_init(void) {
    hook(NSThread.class, @selector(start), false, ^id(IMP original) {
        return ^(id self) {
            bind_object(self, @selector(main));
            ((void (*)(id, SEL))original)(self, @selector(start));
        };
    });
    Class queue = NSOperationQueue.class;
    hook(queue, @selector(addOperation:), false, ^id(IMP original) {
        return ^(id self, NSOperation *operation) {
            bind_object(operation, @selector(start));
            ((void (*)(id, SEL, NSOperation *))original)(self, @selector(addOperation:), operation);
        };
    });
    hook(queue, @selector(addOperations:waitUntilFinished:), false, ^id(IMP original) {
        return ^(id self, NSArray<NSOperation *> *operations, BOOL wait) {
            for (NSOperation *operation in operations) {
                bind_object(operation, @selector(start));
            }
            ((void (*)(id, SEL, NSArray *, BOOL))original)(self, @selector(addOperations:waitUntilFinished:),
                                                           operations, wait);
        };
    });
    hook(queue, @selector(addOperationWithBlock:), false, ^id(IMP original) {
        return ^(id self, id block) {
            ((void (*)(id, SEL, id))original)(self, @selector(addOperationWithBlock:), wrap_block(block));
        };
    });
    hook(queue, @selector(addBarrierBlock:), false, ^id(IMP original) {
        return ^(id self, id block) {
            ((void (*)(id, SEL, id))original)(self, @selector(addBarrierBlock:), wrap_block(block));
        };
    });
    // Operations a guest starts itself, outside a queue.
    hook(NSBlockOperation.class, @selector(blockOperationWithBlock:), true, ^id(IMP original) {
        return ^id(id self, id block) {
            return ((id(*)(id, SEL, id))original)(self, @selector(blockOperationWithBlock:), wrap_block(block));
        };
    });
    hook(NSBlockOperation.class, @selector(addExecutionBlock:), false, ^id(IMP original) {
        return ^(id self, id block) {
            ((void (*)(id, SEL, id))original)(self, @selector(addExecutionBlock:), wrap_block(block));
        };
    });
    hook(NSOperation.class, @selector(setCompletionBlock:), false, ^id(IMP original) {
        return ^(id self, id block) {
            ((void (*)(id, SEL, id))original)(self, @selector(setCompletionBlock:), wrap_block(block));
        };
    });
}

// The main thread of a process is the one that loads its images first.
void darwin_foundation_images_loaded(darwin_domain *domain, darwin_image *const *images, size_t count) {
    (void)domain, (void)images, (void)count;
    if (GUEST_THREAD() && darwin_dispatch_is_main_thread()) {
        main_thread(thread_state());
    }
}

void darwin_foundation_global_init(void) {
    bound_methods = [NSMutableSet set];
    main_thread_init();
    workers_init();
}
