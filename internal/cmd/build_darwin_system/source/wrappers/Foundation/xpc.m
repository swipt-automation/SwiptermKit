#import "foundation.h"
#include <unistd.h>

@interface NSXPCConnection (SwiptermTransport)
- (instancetype)_initWithCustomTransport:(id)transport;
- (instancetype)initWithServiceName:(NSString *)name options:(NSUInteger)options;
- (instancetype)initWithMachServiceName:(NSString *)name;
@end

@interface NSXPCListener (SwiptermTransport)
- (instancetype)initWithServiceName:(NSString *)name;
- (xpc_connection_t)_xpcConnection;
@end

extern void xpc_connection_get_audit_token(xpc_connection_t, audit_token_t *);

// Foundation's _initWithCustomTransport: accepts the same messages and errors as libxpc.
@interface SwiptermXPCTransport : NSObject
- (instancetype)initWithConnection:(xpc_connection_t)connection;
@end

@implementation SwiptermXPCTransport {
    xpc_connection_t _connection;
    xpc_handler_t _errorHandler;
}

- (instancetype)initWithConnection:(xpc_connection_t)connection {
    if ((self = [super init])) _connection = connection;
    return self;
}

// iOS 15 passes one event handler. Newer Foundation versions pass two separate blocks.
- (void)setEventHandler:(xpc_handler_t)handler {
    xpc_connection_set_event_handler(_connection, handler);
}

- (void)setErrorHandler:(xpc_handler_t)handler {
    _errorHandler = [handler copy];
}

- (void)setMessageHandler:(void (^)(xpc_object_t, xpc_object_t))handler {
    xpc_handler_t error = _errorHandler;
    _errorHandler = nil;
    xpc_connection_set_event_handler(_connection, ^(xpc_object_t event) {
        if (xpc_get_type(event) == XPC_TYPE_ERROR) {
            error(event);
        } else {
            handler(event, xpc_dictionary_create_reply(event));
        }
    });
}

- (void)setTargetQueue:(dispatch_queue_t)queue {
    xpc_connection_set_target_queue(_connection, queue);
}

- (void)activate {
    xpc_connection_activate(_connection);
}

- (void)resume {
    xpc_connection_resume(_connection);
}

- (void)suspend {
    xpc_connection_suspend(_connection);
}

- (void)cancel {
    xpc_connection_cancel(_connection);
}

- (void)sendMessage:(xpc_object_t)message {
    xpc_connection_send_message(_connection, message);
}

- (void)sendNotification:(xpc_object_t)message {
    xpc_connection_send_message(_connection, message);
}

- (void)sendBarrierBlock:(dispatch_block_t)block {
    xpc_connection_send_barrier(_connection, block);
}

- (void)sendMessageWithReply:(xpc_object_t)message onQueue:(dispatch_queue_t)queue replyHandler:(xpc_handler_t)handler {
    xpc_connection_send_message_with_reply(_connection, message, queue, handler);
}

- (xpc_object_t)sendMessageWithReplySync:(xpc_object_t)message {
    return xpc_connection_send_message_with_reply_sync(_connection, message);
}

- (pid_t)processIdentifier {
    return xpc_connection_get_pid(_connection);
}

- (uid_t)effectiveUserIdentifier {
    return xpc_connection_get_euid(_connection);
}

- (gid_t)effectiveGroupIdentifier {
    return xpc_connection_get_egid(_connection);
}

- (au_asid_t)auditSessionIdentifier {
    return xpc_connection_get_asid(_connection);
}

- (audit_token_t)auditToken {
    audit_token_t token;
    xpc_connection_get_audit_token(_connection, &token);
    return token;
}

@end

static NSXPCConnection *named_connection(NSXPCConnection *self __attribute__((ns_consumed)), SEL selector, NSString *name,
                                         NSUInteger options) NS_RETURNS_RETAINED {
    bool mach = selector == @selector(initWithMachServiceName:options:) || selector == @selector(initWithMachServiceName:);
    uint64_t flags = options & NSXPCConnectionPrivileged ? XPC_CONNECTION_MACH_SERVICE_PRIVILEGED : 0;
    xpc_connection_t connection = mach ? xpc_connection_create_mach_service(name.UTF8String, nil, flags)
                                       : xpc_connection_create(name.UTF8String, nil);
    self = [self _initWithCustomTransport:[[SwiptermXPCTransport alloc] initWithConnection:connection]];
    object_setIvarWithStrongDefault(self, class_getInstanceVariable(NSXPCConnection.class, "_serviceName"), [name copy]);
    return self;
}

static NSXPCConnection *named_connection_default(NSXPCConnection *self __attribute__((ns_consumed)), SEL selector,
                                                 NSString *name) NS_RETURNS_RETAINED {
    return named_connection(self, selector, name, 0);
}

static NSXPCListener *service;
static char listenerName, registration;

static NSXPCListener *service_listener(Class cls, SEL selector) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        service = [NSXPCListener anonymousListener];
    });
    return service;
}

static NSXPCListener *mach_listener(NSXPCListener *self __attribute__((ns_consumed)), SEL selector, NSString *name) NS_RETURNS_RETAINED {
    self = [self initWithServiceName:@""];
    objc_setAssociatedObject(self, &listenerName, name, OBJC_ASSOCIATION_COPY_NONATOMIC);
    return self;
}

static void publish(NSXPCListener *listener) {
    NSString *mach = objc_getAssociatedObject(listener, &listenerName);
    if (listener != service && !mach) return;
    if (objc_getAssociatedObject(listener, &registration)) return;
    const char *name = mach ? mach.UTF8String : getenv("XPC_SERVICE_NAME");
    xpc_connection_t broker = name ? swipterm_xpc_register_listener(name, listener._xpcConnection) : nil;
    if (!broker) {
        [listener invalidate];
        if (listener == service) exit(EXIT_FAILURE);
        return;
    }
    objc_setAssociatedObject(listener, &registration, broker, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (listener == service) dispatch_main();
}

__attribute__((constructor)) static void xpc_init(void) {
    Class client = NSXPCConnection.class;
    swipterm_objc_route(client, @selector(initWithServiceName:), (IMP)named_connection_default);
    swipterm_objc_route(client, @selector(initWithServiceName:options:), (IMP)named_connection);
    swipterm_objc_route(client, @selector(initWithMachServiceName:), (IMP)named_connection_default);
    swipterm_objc_route(client, @selector(initWithMachServiceName:options:), (IMP)named_connection);

    Class listener = NSXPCListener.class;
    swipterm_objc_route(object_getClass(listener), @selector(serviceListener), (IMP)service_listener);
    swipterm_objc_route(listener, @selector(initWithMachServiceName:), (IMP)mach_listener);
    for (NSString *name in @[@"resume", @"activate", @"invalidate"]) {
        SEL selector = NSSelectorFromString(name);
        hook(listener, selector, false, ^id(IMP original) {
            return ^(NSXPCListener *self) {
                ((void (*)(id, SEL))original)(self, selector);
                if (selector == @selector(invalidate)) {
                    objc_setAssociatedObject(self, &registration, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                } else {
                    publish(self);
                }
            };
        });
    }
}
