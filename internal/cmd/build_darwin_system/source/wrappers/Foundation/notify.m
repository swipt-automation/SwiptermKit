// Distributed notifications between the processes of a container. Every process that observes them listens on a
// socket in a directory that all processes of the container share; posting sends the notification to each of them.
#import "foundation.h"

#import <objc/message.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static const char directory[] = "/private/tmp/.distributed-notifications";

// MARK: - Observers

@interface SwiptermDistributedObserver : NSObject
@property(nonatomic, weak) id observer;
@property(nonatomic) SEL selector;
@property(nonatomic, copy) NSString *name;
@property(nonatomic, copy) NSString *object;
@property(nonatomic, copy) void (^block)(NSNotification *);
@property(nonatomic, strong) NSOperationQueue *queue;
@end

@implementation SwiptermDistributedObserver
@end

static void deliver(SwiptermDistributedObserver *record, NSNotification *notification) {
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
}

// MARK: - Sockets

static bool socket_address(const char *name, struct sockaddr_un *address) {
    *address = (struct sockaddr_un){.sun_family = AF_UNIX};
    return (size_t)snprintf(address->sun_path, sizeof(address->sun_path), "%s/%s", directory, name) <
           sizeof(address->sun_path);
}

static bool write_all(int fd, const void *bytes, size_t length) {
    for (size_t offset = 0; offset < length;) {
        ssize_t count = write(fd, (const char *)bytes + offset, length - offset);
        if (count <= 0) {
            return false;
        }
        offset += (size_t)count;
    }
    return true;
}

static NSData *read_all(int fd) {
    NSMutableData *data = [NSMutableData data];
    char buffer[16384];
    ssize_t count;
    while ((count = read(fd, buffer, sizeof(buffer))) > 0) {
        [data appendBytes:buffer length:(NSUInteger)count];
    }
    return data;
}

// MARK: - Center

@interface SwiptermDistributedNotificationCenter : NSNotificationCenter
@end

@implementation SwiptermDistributedNotificationCenter {
    NSMutableArray<SwiptermDistributedObserver *> *_observers;
    BOOL _suspended;
    BOOL _listening;
}

+ (instancetype)defaultCenter {
    static dispatch_once_t once;
    static SwiptermDistributedNotificationCenter *center;
    dispatch_once(&once, ^{
        center = [[SwiptermDistributedNotificationCenter alloc] init];
        center->_observers = [NSMutableArray array];
    });
    return center;
}

+ (SwiptermDistributedNotificationCenter *)notificationCenterForType:(NSString *)type {
    (void)type;
    return (SwiptermDistributedNotificationCenter *)[self defaultCenter];
}

- (BOOL)suspended {
    @synchronized(self) {
        return _suspended;
    }
}

- (void)setSuspended:(BOOL)suspended {
    @synchronized(self) {
        _suspended = suspended;
    }
}

// Delivers a notification that arrived to the observers of the process, on its main queue.
- (void)receive:(NSData *)data {
    NSDictionary *message = [NSPropertyListSerialization propertyListWithData:data options:0 format:nil error:nil];
    NSString *name = message[@"name"];
    if (![message isKindOfClass:NSDictionary.class] || ![name isKindOfClass:NSString.class] || self.suspended) {
        return;
    }
    NSString *object = message[@"object"];
    NSNotification *notification = [NSNotification notificationWithName:name
                                                                  object:object
                                                                userInfo:message[@"userInfo"]];
    NSArray<SwiptermDistributedObserver *> *observers;
    @synchronized(self) {
        observers = [_observers copy];
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        for (SwiptermDistributedObserver *record in observers) {
            if ((record.name == nil || [record.name isEqualToString:name]) &&
                (record.object == nil || [record.object isEqual:object])) {
                deliver(record, notification);
            }
        }
    });
}

static void *listen_main(void *argument) {
    int server = (int)(intptr_t)argument;
    SwiptermDistributedNotificationCenter *center =
        (SwiptermDistributedNotificationCenter *)[SwiptermDistributedNotificationCenter defaultCenter];
    for (;;) {
        int client = accept(server, nullptr, nullptr);
        if (client < 0) {
            continue;
        }
        @autoreleasepool {
            NSData *data = read_all(client);
            close(client);
            [center receive:data];
        }
    }
    return nullptr;
}

// Starts receiving the notifications of the container, once.
- (void)listen {
    @synchronized(self) {
        if (_listening) {
            return;
        }
        _listening = YES;
    }
    mode_t mask = umask(0);
    mkdir(directory, 01777);
    umask(mask);
    char name[32];
    snprintf(name, sizeof(name), "%d", getpid());
    struct sockaddr_un address;
    int server = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server < 0 || !socket_address(name, &address)) {
        return;
    }
    unlink(address.sun_path);
    if (bind(server, (struct sockaddr *)&address, sizeof(address)) != 0 || listen(server, 16) != 0) {
        close(server);
        return;
    }
    fcntl(server, F_SETFD, FD_CLOEXEC);
    pthread_t thread;
    pthread_create(&thread, nullptr, listen_main, (void *)(intptr_t)server);
    pthread_detach(thread);
}

- (void)addRecord:(SwiptermDistributedObserver *)record {
    [self listen];
    @synchronized(self) {
        [_observers addObject:record];
    }
}

- (void)addObserver:(id)observer selector:(SEL)selector name:(NSNotificationName)name object:(id)object {
    SwiptermDistributedObserver *record = [SwiptermDistributedObserver new];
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
    SwiptermDistributedObserver *record = [SwiptermDistributedObserver new];
    record.name = name;
    record.object = object;
    record.queue = queue;
    record.block = block;
    [self addRecord:record];
    return record;
}

- (void)removeObserver:(id)observer name:(NSNotificationName)name object:(id)object {
    @synchronized(self) {
        NSIndexSet *indexes = [_observers indexesOfObjectsPassingTest:^BOOL(SwiptermDistributedObserver *record,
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

// Sends the notification to every process that listens, removing the sockets of processes that are gone.
- (void)postNotification:(NSNotification *)notification {
    NSMutableDictionary *message = [NSMutableDictionary dictionaryWithObject:notification.name forKey:@"name"];
    message[@"object"] = notification.object;
    message[@"userInfo"] = notification.userInfo;
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:message
                                                              format:NSPropertyListBinaryFormat_v1_0
                                                             options:0
                                                               error:nil];
    DIR *listing = data == nil ? nullptr : opendir(directory);
    if (listing == nullptr) {
        return;
    }
    for (struct dirent *entry = readdir(listing); entry != nullptr; entry = readdir(listing)) {
        struct sockaddr_un address;
        if (entry->d_name[0] == '.' || !socket_address(entry->d_name, &address)) {
            continue;
        }
        int client = socket(AF_UNIX, SOCK_STREAM, 0);
        if (client < 0) {
            continue;
        }
        if (connect(client, (struct sockaddr *)&address, sizeof(address)) == 0) {
            int enabled = 1;
            setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
            write_all(client, data.bytes, data.length);
        } else if (errno == ECONNREFUSED) {
            unlink(address.sun_path);
        }
        close(client);
    }
    closedir(listing);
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
