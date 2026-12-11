#import "darwin_foundation.h"

#import <objc/message.h>

// MARK: - Observers

@interface DarwinDistributedObserver : NSObject
@property(nonatomic, weak) id observer;
@property(nonatomic) SEL selector;
@property(nonatomic, copy) NSString *name;
@property(nonatomic, copy) NSString *object;
@property(nonatomic, copy) void (^block)(NSNotification *);
@property(nonatomic, strong) NSOperationQueue *queue;
@property(nonatomic) darwin_process_ref process;
@end

@implementation DarwinDistributedObserver
@end

static void deliver_in_process(void *argument) {
    void (^block)(void) = (__bridge_transfer void (^)(void))argument;
    dispatch_queue_t queue = (__bridge dispatch_queue_t)darwin_dispatch_main_queue(darwin_process_current());
    dispatch_async(queue, (__bridge_transfer id)darwin_dispatch_wrap((__bridge const void *)block));
}

static void deliver(DarwinDistributedObserver *record, NSNotification *notification) {
    void (^block)(void) = ^{
        if (record.block != nil) {
            if (record.queue != nil) {
                [record.queue addOperationWithBlock:^{
                    record.block(notification);
                }];
            } else {
                record.block(notification);
            }
            return;
        }
        id observer = record.observer;
        if (observer != nil) {
            ((void (*)(id, SEL, NSNotification *))objc_msgSend)(observer, record.selector, notification);
        }
    };
    darwin_process_ref process = record.process;
    void *argument = (__bridge_retained void *)[block copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        if (!darwin_context_run(process, deliver_in_process, argument)) {
            CFRelease(argument);
        }
    });
}

// MARK: - Center

// Distributed notifications between the processes of a container.
@interface DarwinDistributedNotificationCenter : NSNotificationCenter
@end

@implementation DarwinDistributedNotificationCenter {
    NSMutableArray<DarwinDistributedObserver *> *_observers;
    BOOL _suspended;
}

static NSMapTable<NSValue *, DarwinDistributedNotificationCenter *> *centers;

+ (instancetype)defaultCenter {
    darwin_process *process = darwin_process_current();
    NSValue *key = [NSValue valueWithPointer:process == nullptr ? nullptr : process->container];
    @synchronized(DarwinDistributedNotificationCenter.class) {
        if (centers == nil) {
            centers = [NSMapTable strongToStrongObjectsMapTable];
        }
        DarwinDistributedNotificationCenter *center = [centers objectForKey:key];
        if (center == nil) {
            center = [[DarwinDistributedNotificationCenter alloc] init];
            center->_observers = [NSMutableArray array];
            [centers setObject:center forKey:key];
        }
        return center;
    }
}

+ (DarwinDistributedNotificationCenter *)notificationCenterForType:(NSString *)type {
    (void)type;
    return (DarwinDistributedNotificationCenter *)[self defaultCenter];
}

- (BOOL)suspended {
    return _suspended;
}

- (void)setSuspended:(BOOL)suspended {
    _suspended = suspended;
}

- (void)addRecord:(DarwinDistributedObserver *)record {
    record.process = darwin_context_current();
    @synchronized(self) {
        [_observers addObject:record];
    }
}

- (void)addObserver:(id)observer selector:(SEL)selector name:(NSNotificationName)name object:(id)object {
    DarwinDistributedObserver *record = [DarwinDistributedObserver new];
    record.observer = observer;
    record.selector = selector;
    record.name = name;
    record.object = object;
    [self addRecord:record];
}

- (void)addObserver:(id)observer
           selector:(SEL)selector
               name:(NSNotificationName)name
             object:(NSString *)object
 suspensionBehavior:(NSUInteger)behavior {
    (void)behavior;
    [self addObserver:observer selector:selector name:name object:object];
}

- (id<NSObject>)addObserverForName:(NSNotificationName)name
                            object:(id)object
                             queue:(NSOperationQueue *)queue
                        usingBlock:(void (^)(NSNotification *))block {
    DarwinDistributedObserver *record = [DarwinDistributedObserver new];
    record.name = name;
    record.object = object;
    record.queue = queue;
    record.block = block;
    [self addRecord:record];
    return record;
}

- (void)removeObserver:(id)observer name:(NSNotificationName)name object:(id)object {
    @synchronized(self) {
        NSIndexSet *indexes = [_observers indexesOfObjectsPassingTest:^BOOL(DarwinDistributedObserver *record,
                                                                            NSUInteger index, BOOL *stop) {
            (void)index, (void)stop;
            id target = record.observer;
            bool same = record == observer || target == observer || (record.block == nil && target == nil);
            return same && (name == nil || [record.name isEqualToString:name]) &&
                   (object == nil || [record.object isEqual:object]);
        }];
        [_observers removeObjectsAtIndexes:indexes];
    }
}

- (void)removeObserver:(id)observer {
    [self removeObserver:observer name:nil object:nil];
}

- (void)postNotification:(NSNotification *)notification {
    NSArray<DarwinDistributedObserver *> *observers;
    @synchronized(self) {
        observers = [_observers copy];
    }
    NSString *object = notification.object;
    NSNotification *copy = [NSNotification notificationWithName:notification.name
                                                         object:object
                                                       userInfo:[notification.userInfo copy]];
    for (DarwinDistributedObserver *record in observers) {
        if ((record.name == nil || [record.name isEqualToString:notification.name]) &&
            (record.object == nil || [record.object isEqual:object])) {
            deliver(record, copy);
        }
    }
}

- (void)postNotificationName:(NSNotificationName)name object:(id)object {
    [self postNotificationName:name object:object userInfo:nil];
}

- (void)postNotificationName:(NSNotificationName)name object:(id)object userInfo:(NSDictionary *)info {
    [self postNotification:[NSNotification notificationWithName:name object:object userInfo:info]];
}

- (void)postNotificationName:(NSNotificationName)name
                      object:(NSString *)object
                    userInfo:(NSDictionary *)info
          deliverImmediately:(BOOL)immediately {
    (void)immediately;
    [self postNotificationName:name object:object userInfo:info];
}

- (void)postNotificationName:(NSNotificationName)name
                      object:(NSString *)object
                    userInfo:(NSDictionary *)info
                     options:(NSUInteger)options {
    (void)options;
    [self postNotificationName:name object:object userInfo:info];
}

@end

// Guests bind the class of macOS distributed notifications, which iOS lacks, to the center of their container.
extern char darwin_distributed_class[] __asm__("_OBJC_CLASS_$_DarwinDistributedNotificationCenter");
extern char darwin_distributed_metaclass[] __asm__("_OBJC_METACLASS_$_DarwinDistributedNotificationCenter");
DARWIN_OVERRIDE_DATA(DARWIN_FOUNDATION, "_OBJC_CLASS_$_NSDistributedNotificationCenter", darwin_distributed_class)
DARWIN_OVERRIDE_DATA(DARWIN_FOUNDATION, "_OBJC_METACLASS_$_NSDistributedNotificationCenter", darwin_distributed_metaclass)
