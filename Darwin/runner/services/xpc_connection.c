#include "runner/services/xpc_connection.h"

#include "runner/runtime.h"
#include "runner/services/jobs.h"
#include "runner/services/transactions.h"
#include "runner/shim.h"
#include "shared/allocation.h"

#include <Block.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*event_handler_f)(xpc_object_t event, void *context);

extern void xpc_connection_set_non_launching(xpc_connection_t, bool);
extern void xpc_connection_set_instance(xpc_connection_t, const uuid_t);
extern void xpc_connection_set_target_uid(xpc_connection_t, uid_t);
extern void xpc_connection_set_privileged(xpc_connection_t);
extern void dispatch_set_qos_class_fallback(dispatch_object_t object, qos_class_t qos_class);
extern char *native_invalidation_reason(xpc_connection_t) __asm__("_xpc_connection_copy_invalidation_reason");

#define ERROR_INVALID ((xpc_object_t)XPC_ERROR_CONNECTION_INVALID)
#define ERROR_INTERRUPTED ((xpc_object_t)XPC_ERROR_CONNECTION_INTERRUPTED)

static pthread_once_t xpc_once = PTHREAD_ONCE_INIT;

typedef struct {
    void *data;
    void (*release)(void *data);
} attachment;

static char connection_key, service_key;
static Class attachment_class;

static void attachment_dealloc(id self, SEL selector) {
    attachment *ivars = object_getIndexedIvars(self);
    ivars->release(ivars->data);
    struct objc_super super = {self, class_getSuperclass(attachment_class)};
    ((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&super, selector);
}

static void xpc_global_init(void) {
    attachment_class = objc_allocateClassPair(objc_getClass("NSObject"), "SwiptermDarwinXPCAttachment", 0);
    class_addMethod(attachment_class, sel_registerName("dealloc"), (IMP)attachment_dealloc, "v@:");
    objc_registerClassPair(attachment_class);
}

id darwin_attachment_create(void *data, void (*release)(void *data)) {
    pthread_once(&xpc_once, xpc_global_init);
    id holder = class_createInstance(attachment_class, sizeof(attachment));
    *(attachment *)object_getIndexedIvars(holder) = (attachment){data, release};
    return holder;
}

void *darwin_attachment_data(id holder) {
    return ((attachment *)object_getIndexedIvars(holder))->data;
}

static void attach(xpc_object_t object, const char *key, void *data, void (*release)(void *data)) {
    id holder = darwin_attachment_create(data, release);
    objc_setAssociatedObject((id)object, key, holder, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    ((void (*)(id, SEL))objc_msgSend)(holder, sel_registerName("release"));
}

static void *attached(xpc_object_t object, const char *key) {
    id holder = objc_getAssociatedObject((id)object, key);
    return holder == nil ? nullptr : darwin_attachment_data(holder);
}

static void conn_release(void *raw) {
    darwin_conn *c = raw;
    if (atomic_fetch_sub(&c->refs, 1) != 1) {
        return;
    }
    if (c->handler) {
        Block_release(c->handler);
    }
    if (c->bs_checkin) {
        xpc_release(c->bs_checkin);
    }
    if (c->requirement) {
        xpc_release(c->requirement);
    }
    if (c->job) {
        xpc_release(c->job);
    }
    if (c->send_queue) {
        objc_storeWeak(&c->client, nil);
        if (c->finalizer) {
            dispatch_async_f(c->queue, c->context, c->finalizer);
        }
        dispatch_release(c->queue);
        dispatch_release(c->send_queue);
        if (c->target) {
            dispatch_release(c->target);
        }
    }
    process_free(c->name);
    process_free(c);
}

static void conn_object_gone(void *raw) {
    darwin_conn *c = raw;
    pthread_mutex_lock(&darwin_locks.xpc);
    xpc_connection_t service = c->service;
    c->service = nullptr;
    if (c->send_queue && !c->activated) {
        dispatch_resume(c->queue);
        dispatch_activate(c->send_queue);
    }
    pthread_mutex_unlock(&darwin_locks.xpc);
    darwin_xpc_close(service);
    darwin_xpc_close(c->registration);
    conn_release(c);
}

static darwin_conn *configure(xpc_connection_t object, darwin_conn_role role, const char *name) {
    darwin_conn *c = process_calloc(1, sizeof(*c));
    c->refs = 1;
    c->role = role;
    c->name = name ? process_strdup(name) : nullptr;
    c->uid = darwin_cred_current()->uid;
    c->remote = DARWIN_CONN_UNKNOWN;
    attach(object, &connection_key, c, conn_object_gone);
    return c;
}

darwin_conn *darwin_conn_of(xpc_connection_t object) {
    darwin_conn *c = attached(object, &connection_key);
    if (!c) {
        pthread_mutex_lock(&darwin_locks.xpc);
        c = attached(object, &connection_key);
        if (!c) {
            c = configure(object, DARWIN_CONN_PEER, nullptr);
        }
        pthread_mutex_unlock(&darwin_locks.xpc);
    }
    return c;
}

void darwin_conn_bug(const char *message) {
    fprintf(stderr, "BUG IN CLIENT OF LIBXPC: %s\n", message);
    __builtin_trap();
}

darwin_conn *darwin_conn_inactive(xpc_connection_t connection, const char *message) {
    darwin_conn *c = darwin_conn_of(connection);
    if (c->activated) {
        darwin_conn_bug(message);
    }
    return c;
}

// iOS has the symbol since 17.4, and only macOS declares it.
static xpc_object_t requirement_error(void) {
    return dlsym(RTLD_DEFAULT, "_xpc_error_peer_code_signing_requirement") ?: ERROR_INVALID;
}

// The event to deliver for one from the peer of the connection, or null for none.
static xpc_object_t checked(xpc_connection_t connection, darwin_conn *c, xpc_object_t event) {
    if (c->requirement && event != ERROR_INVALID && event != ERROR_INTERRUPTED &&
        event != (xpc_object_t)XPC_ERROR_TERMINATION_IMMINENT) {
        if (c->role == DARWIN_CONN_LISTENER) {
            if (xpc_get_type(event) == XPC_TYPE_CONNECTION) {
                darwin_conn *peer = darwin_conn_of(event);
                darwin_conn_require(peer, xpc_retain(c->requirement));
                peer->drops = true;
            }
        } else if (!darwin_conn_accepts(connection, c)) {
            if (c->drops) {
                xpc_connection_cancel(connection);
                return nullptr;
            }
            return requirement_error();
        }
    }
    return event;
}

static void post_locked(darwin_conn *c, xpc_object_t event) {
    if (!c->handler) {
        return;
    }
    xpc_handler_t handler = c->handler;
    atomic_fetch_add(&c->refs, 1);
    xpc_retain(event);
    dispatch_async(c->queue, ^{
        handler(event);
        xpc_release(event);
        conn_release(c);
    });
}

static void disconnect_service(darwin_conn *c, xpc_connection_t service, const char *reason) {
    pthread_mutex_lock(&darwin_locks.xpc);
    if (c->invalidation || (service && service != c->service)) {
        pthread_mutex_unlock(&darwin_locks.xpc);
        return;
    }
    // An anonymous guest endpoint dies on every restart. A named host
    // connection distinguishes a restart from a permanently invalid name.
    bool terminal = reason && (!service || c->host);
    service = c->service;
    c->service = nullptr;
    c->remote = DARWIN_CONN_UNKNOWN;
    xpc_handler_t handler = nullptr;
    if (terminal) {
        c->invalidation = reason;
        post_locked(c, ERROR_INVALID);
        handler = c->handler;
        c->handler = nullptr;
    } else {
        post_locked(c, ERROR_INTERRUPTED);
    }
    pthread_mutex_unlock(&darwin_locks.xpc);
    darwin_xpc_close(service);
    if (handler) {
        Block_release(handler);
    }
}

static xpc_connection_t host_service(darwin_conn *c) {
    xpc_connection_t service =
        c->bundle ? xpc_connection_create(c->name, nullptr) : host_mach_service(c->name, nullptr, c->flags);
    if (!service) {
        return nullptr;
    }
    if (c->bundle && (c->flags & DARWIN_MACH_SERVICE_PRIVILEGED)) {
        xpc_connection_set_privileged(service);
    }
    if (c->target_uid) {
        xpc_connection_set_target_uid(service, c->uid);
    }
    if (c->has_instance) {
        xpc_connection_set_instance(service, c->instance);
    }
    if (c->non_launching) {
        xpc_connection_set_non_launching(service, true);
    }
    return service;
}

// A connection that only probes does not start the job that declares its name.
static xpc_connection_t connect_service(darwin_conn *c, xpc_connection_t broker, bool probe) {
    pthread_mutex_lock(&darwin_locks.xpc);
    xpc_connection_t service = c->service ? xpc_retain(c->service) : nullptr;
    bool ended = c->invalidation != nullptr;
    pthread_mutex_unlock(&darwin_locks.xpc);
    if (service || ended) {
        return service;
    }
    // A dynamic Mach registration dies with its endpoint. Only managed jobs restart.
    if (c->transient) {
        disconnect_service(c, nullptr, "Registered service exited");
        return nullptr;
    }
    xpc_dictionary_set_bool(c->job, "probe", probe);
    xpc_object_t reply = darwin_xpc_has_broker() ? darwin_xpc_lookup(broker, c->job) : nullptr;
    darwin_conn_identity remote = DARWIN_CONN_UNKNOWN;
    bool host = !reply;
    if (host) {
        service = host_service(c);
    } else if (xpc_get_type(reply) != XPC_TYPE_DICTIONARY) {
        xpc_release(reply);
        disconnect_service(c, nullptr, "Broker unavailable");
        return nullptr;
    } else if (xpc_dictionary_get_value(reply, "endpoint")) {
        remote = darwin_conn_identify((pid_t)xpc_dictionary_get_int64(reply, "pid"));
        if (remote.serial && remote.serial == xpc_dictionary_get_uint64(reply, "serial")) {
            service = xpc_dictionary_create_connection(reply, "endpoint");
        }
    } else if (probe) {
        xpc_release(reply);
        return nullptr;
    }
    bool declared = reply && xpc_dictionary_get_bool(reply, "declared");
    if (reply) {
        xpc_release(reply);
    }
    if (!service) {
        disconnect_service(c, nullptr, "Service not found");
        return nullptr;
    }
    atomic_fetch_add(&c->refs, 1);
    attach(service, &service_key, c, conn_release);
    xpc_connection_set_event_handler(service, ^(xpc_object_t event) {
        if (event == ERROR_INVALID || event == ERROR_INTERRUPTED) {
            disconnect_service(c, service, event == ERROR_INVALID ? "Host service unavailable" : nullptr);
        } else {
            xpc_object_t accepted = checked(service, c, event);
            pthread_mutex_lock(&darwin_locks.xpc);
            if (service == c->service && accepted) {
                post_locked(c, accepted);
            }
            pthread_mutex_unlock(&darwin_locks.xpc);
        }
    });
    pthread_mutex_lock(&darwin_locks.xpc);
    ended = c->invalidation != nullptr;
    if (!ended) {
        c->host = host;
        c->transient = !host && !declared;
        c->service = xpc_retain(service);
        c->remote = remote;
    }
    pthread_mutex_unlock(&darwin_locks.xpc);
    xpc_connection_activate(service);
    if (ended) {
        darwin_xpc_close(service);
        return nullptr;
    }
    return service;
}

static xpc_object_t checked_reply(xpc_connection_t connection, darwin_conn *c, xpc_object_t reply) {
    return checked(connection, c, reply) ?: requirement_error();
}

static xpc_object_t replace_reply(xpc_object_t reply, xpc_object_t result) {
    if (result != reply) {
        xpc_release(reply);
    }
    return result;
}

static xpc_object_t reply_result(darwin_conn *c, xpc_connection_t service, xpc_object_t reply) {
    if (reply != ERROR_INVALID && reply != ERROR_INTERRUPTED) {
        return checked_reply(service, c, reply);
    }
    disconnect_service(c, service, reply == ERROR_INVALID ? "Host service unavailable" : nullptr);
    pthread_mutex_lock(&darwin_locks.xpc);
    xpc_object_t result = c->invalidation ? ERROR_INVALID : ERROR_INTERRUPTED;
    pthread_mutex_unlock(&darwin_locks.xpc);
    return result;
}

// MARK: - Creation and activation

void darwin_conn_retarget(darwin_conn *c) {
    if (c->qos_floor == QOS_CLASS_UNSPECIFIED && c->qos_fallback == QOS_CLASS_UNSPECIFIED) {
        dispatch_set_target_queue(c->queue, c->target);
        return;
    }
    // Only inactive queues take these, and those cannot change their target later.
    dispatch_queue_t queue =
        dispatch_queue_create("swipterm.darwin.xpc.qos", dispatch_queue_attr_make_initially_inactive(nullptr));
    if (c->target) {
        dispatch_set_target_queue(queue, c->target);
    }
    if (c->qos_floor != QOS_CLASS_UNSPECIFIED) {
        dispatch_set_qos_class_floor(queue, c->qos_floor, c->qos_floor_priority);
    }
    if (c->qos_fallback != QOS_CLASS_UNSPECIFIED) {
        dispatch_set_qos_class_fallback(queue, c->qos_fallback);
    }
    dispatch_activate(queue);
    dispatch_set_target_queue(c->queue, queue);
    dispatch_release(queue);
}

static void set_target(darwin_conn *c, dispatch_queue_t queue) {
    if (queue) {
        dispatch_retain(queue);
    }
    dispatch_queue_t previous = c->target;
    c->target = queue;
    darwin_conn_retarget(c);
    if (previous) {
        dispatch_release(previous);
    }
}

static xpc_connection_t named_client(const char *name, dispatch_queue_t target, bool bundle, uint64_t flags) {
    xpc_connection_t object = darwin_xpc_broker();
    darwin_conn *c = configure(object, DARWIN_CONN_CLIENT, name);
    objc_storeWeak(&c->client, (id)object);
    c->bundle = bundle;
    c->flags = flags;
    // The target of a connection can change after its activation, unlike that of a queue made inactive.
    c->queue = dispatch_queue_create("swipterm.darwin.xpc", DISPATCH_QUEUE_SERIAL);
    dispatch_suspend(c->queue);
    if (target) {
        set_target(c, target);
    }
    c->send_queue = dispatch_queue_create("swipterm.darwin.xpc.send",
                                          dispatch_queue_attr_make_initially_inactive(DISPATCH_QUEUE_SERIAL));
    return object;
}

xpc_connection_t shim_xpc_connection_create_listener(const char *name, dispatch_queue_t queue) {
    xpc_connection_t object = xpc_connection_create(nullptr, queue);
    configure(object, DARWIN_CONN_LISTENER, name);
    return object;
}
DARWIN_SHIM(xpc_connection_create_listener)
DARWIN_SHIM_AS(_xpc_connection_create_internal_listener, shim_xpc_connection_create_listener)

static xpc_connection_t shim_xpc_connection_create(const char *name, dispatch_queue_t queue) {
    return name ? named_client(name, queue, true, 0) : shim_xpc_connection_create_listener(nullptr, queue);
}
DARWIN_SHIM(xpc_connection_create)

static xpc_connection_t shim_xpc_connection_create_mach_service(const char *name, dispatch_queue_t queue,
                                                                uint64_t flags) {
    if (flags & DARWIN_MACH_SERVICE_LISTENER) {
        return shim_xpc_connection_create_listener(name, queue);
    }
    return named_client(name, queue, false, flags);
}
DARWIN_SHIM(xpc_connection_create_mach_service)

static xpc_connection_t shim_xpc_connection_create_from_endpoint(xpc_endpoint_t endpoint) {
    xpc_connection_t object = xpc_connection_create_from_endpoint(endpoint);
    configure(object, DARWIN_CONN_CLIENT, nullptr);
    return object;
}
DARWIN_SHIM(xpc_connection_create_from_endpoint)

static xpc_connection_t shim_xpc_connection_create_bs_service_listener(const char *name) {
    return shim_xpc_connection_create_listener(name, nullptr);
}
DARWIN_SHIM(xpc_connection_create_bs_service_listener)

static void shim_xpc_connection_set_target_queue(xpc_connection_t connection, dispatch_queue_t queue) {
    darwin_conn *c = darwin_conn_of(connection);
    if (c->send_queue) {
        set_target(c, queue);
    } else {
        xpc_connection_set_target_queue(connection, queue);
    }
}
DARWIN_SHIM(xpc_connection_set_target_queue)

static void shim_xpc_connection_set_event_handler(xpc_connection_t connection, xpc_handler_t handler) {
    darwin_conn *c = darwin_conn_of(connection);
    if (!c->send_queue) {
        xpc_connection_set_event_handler(connection, ^(xpc_object_t event) {
            xpc_object_t accepted = checked(connection, c, event);
            if (accepted) {
                darwin_transaction_attach(accepted);
                handler(accepted);
            }
        });
        return;
    }
    xpc_handler_t copy = Block_copy(handler);
    pthread_mutex_lock(&darwin_locks.xpc);
    xpc_handler_t old = c->handler;
    if (c->invalidation) {
        old = copy;
    } else {
        c->handler = copy;
    }
    pthread_mutex_unlock(&darwin_locks.xpc);
    if (old) {
        Block_release(old);
    }
}
DARWIN_SHIM(xpc_connection_set_event_handler)

static void shim__xpc_connection_set_event_handler_f(xpc_connection_t connection, event_handler_f function) {
    darwin_conn *c = darwin_conn_of(connection);
    shim_xpc_connection_set_event_handler(connection, ^(xpc_object_t event) { function(event, c->context); });
}
DARWIN_SHIM(_xpc_connection_set_event_handler_f)

static xpc_connection_t register_service(const char *name, xpc_connection_t listener) {
    xpc_connection_t broker = darwin_xpc_broker();
    xpc_connection_activate(broker);
    xpc_object_t request = xpc_dictionary_create(nullptr, nullptr, 0);
    xpc_dictionary_set_string(request, "register", name);
    xpc_dictionary_set_connection(request, "endpoint", listener);
    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(broker, request);
    bool ok = xpc_get_type(reply) == XPC_TYPE_DICTIONARY && xpc_dictionary_get_bool(reply, "ok");
    xpc_release(reply);
    xpc_release(request);
    if (!ok) {
        darwin_xpc_close(broker);
        return nullptr;
    }
    return broker;
}
DARWIN_SHIM_AS(swipterm_xpc_register_listener, register_service)

void shim_xpc_connection_activate(xpc_connection_t connection) {
    darwin_conn *c = darwin_conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    bool first = !c->activated;
    c->activated = true;
    pthread_mutex_unlock(&darwin_locks.xpc);
    if (!first) {
        return;
    }
    xpc_connection_activate(connection);
    if (c->send_queue) {
        darwin_xpc_scope scope = c->bundle ? DARWIN_XPC_BUNDLE : DARWIN_XPC_MACH;
        if (c->flags & DARWIN_MACH_SERVICE_PRIVILEGED) {
            scope = DARWIN_XPC_PRIVILEGED;
        }
        c->job = darwin_xpc_job(c->name, c->uid, scope, c->non_launching, c->has_instance ? c->instance : nullptr);
        // Native clients report unknown names on activation, even without a
        // first send. Leave declared guest jobs cold until a message arrives.
        if (!xpc_dictionary_get_value(c->job, "service")) {
            xpc_retain(connection);
            dispatch_async(c->send_queue, ^{
                xpc_connection_t service = connect_service(c, connection, true);
                if (service) {
                    xpc_release(service);
                }
                xpc_release(connection);
            });
        }
        dispatch_resume(c->queue);
        dispatch_activate(c->send_queue);
    } else if (c->role == DARWIN_CONN_LISTENER && c->name) {
        xpc_connection_t registration = register_service(c->name, connection);
        if (!registration) {
            xpc_connection_cancel(connection);
            return;
        }
        pthread_mutex_lock(&darwin_locks.xpc);
        if (!c->invalidation) {
            c->registration = registration;
            registration = nullptr;
        }
        pthread_mutex_unlock(&darwin_locks.xpc);
        darwin_xpc_close(registration);
    }
}
DARWIN_SHIM(xpc_connection_activate)

static void shim_xpc_connection_suspend(xpc_connection_t connection) {
    darwin_conn *c = darwin_conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    c->suspends++;
    if (c->send_queue) {
        dispatch_suspend(c->queue);
        dispatch_suspend(c->send_queue);
    } else {
        xpc_connection_suspend(connection);
    }
    pthread_mutex_unlock(&darwin_locks.xpc);
}
DARWIN_SHIM(xpc_connection_suspend)

static void shim_xpc_connection_resume(xpc_connection_t connection) {
    darwin_conn *c = darwin_conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    bool activating = !c->activated && !c->suspends;
    if (c->suspends) {
        --c->suspends;
        if (c->send_queue) {
            dispatch_resume(c->queue);
            dispatch_resume(c->send_queue);
        } else {
            xpc_connection_resume(connection);
        }
    } else if (!activating) {
        pthread_mutex_unlock(&darwin_locks.xpc);
        darwin_conn_bug("Over-resume of a connection.");
    }
    pthread_mutex_unlock(&darwin_locks.xpc);
    if (activating) {
        shim_xpc_connection_activate(connection);
    }
}
DARWIN_SHIM(xpc_connection_resume)

// MARK: - Messages

static void shim_xpc_connection_send_message(xpc_connection_t connection, xpc_object_t message) {
    darwin_conn *c = darwin_conn_of(connection);
    if (!c->send_queue) {
        xpc_connection_send_message(connection, message);
        return;
    }
    xpc_retain(connection);
    xpc_retain(message);
    dispatch_async(c->send_queue, ^{
        xpc_connection_t service = connect_service(c, connection, false);
        if (service) {
            xpc_connection_send_message(service, message);
            xpc_release(service);
        }
        xpc_release(message);
        xpc_release(connection);
    });
}
DARWIN_SHIM(xpc_connection_send_message)
DARWIN_SHIM_AS(xpc_connection_send_notification, shim_xpc_connection_send_message)

static void shim_xpc_connection_send_barrier(xpc_connection_t connection, dispatch_block_t barrier) {
    darwin_conn *c = darwin_conn_of(connection);
    if (!c->send_queue) {
        xpc_connection_send_barrier(connection, barrier);
        return;
    }
    xpc_retain(connection);
    dispatch_async(c->send_queue, ^{
        pthread_mutex_lock(&darwin_locks.xpc);
        xpc_connection_t service = c->service ? xpc_retain(c->service) : nullptr;
        pthread_mutex_unlock(&darwin_locks.xpc);
        if (service) {
            xpc_connection_send_barrier(service, barrier);
            xpc_release(service);
        } else {
            barrier();
        }
        xpc_release(connection);
    });
}
DARWIN_SHIM(xpc_connection_send_barrier)

static void shim_xpc_connection_send_message_with_reply(xpc_connection_t connection, xpc_object_t message,
                                                        dispatch_queue_t queue, xpc_handler_t handler) {
    darwin_conn *c = darwin_conn_of(connection);
    if (!c->send_queue) {
        xpc_retain(connection);
        xpc_connection_send_message_with_reply(connection, message, queue, ^(xpc_object_t reply) {
            handler(checked_reply(connection, c, reply));
            xpc_release(connection);
        });
        return;
    }
    dispatch_queue_t target = queue ?: c->queue;
    dispatch_retain(target);
    xpc_retain(connection);
    xpc_retain(message);
    dispatch_async(c->send_queue, ^{
        xpc_connection_t service = connect_service(c, connection, false);
        if (service) {
            xpc_connection_send_message_with_reply(service, message, target, ^(xpc_object_t reply) {
                handler(reply_result(c, service, reply));
                xpc_release(service);
                xpc_release(connection);
            });
        } else {
            dispatch_async(target, ^{
                handler(ERROR_INVALID);
                xpc_release(connection);
            });
        }
        dispatch_release(target);
        xpc_release(message);
    });
}
DARWIN_SHIM(xpc_connection_send_message_with_reply)

static xpc_object_t shim_xpc_connection_send_message_with_reply_sync(xpc_connection_t connection,
                                                                     xpc_object_t message) {
    darwin_conn *c = darwin_conn_of(connection);
    if (!c->send_queue) {
        xpc_object_t reply = xpc_connection_send_message_with_reply_sync(connection, message);
        return replace_reply(reply, checked_reply(connection, c, reply));
    }
    __block xpc_connection_t service;
    dispatch_sync(c->send_queue, ^{ service = connect_service(c, connection, false); });
    if (!service) {
        return xpc_retain(ERROR_INVALID);
    }
    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(service, message);
    xpc_object_t result = replace_reply(reply, reply_result(c, service, reply));
    xpc_release(service);
    return result;
}
DARWIN_SHIM(xpc_connection_send_message_with_reply_sync)

static void shim_xpc_connection_cancel(xpc_connection_t connection) {
    darwin_conn *c = darwin_conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    bool inactive = !c->activated;
    c->activated = true;
    if (c->role == DARWIN_CONN_LISTENER) {
        c->invalidation = "Connection cancelled";
    }
    xpc_connection_t registration = c->registration;
    c->registration = nullptr;
    pthread_mutex_unlock(&darwin_locks.xpc);
    darwin_xpc_close(registration);
    if (c->send_queue) {
        disconnect_service(c, nullptr, "Connection cancelled");
    }
    xpc_connection_cancel(connection);
    if (inactive) {
        // Balance libxpc's initial suspension without publishing or launching a service.
        xpc_connection_activate(connection);
        if (c->send_queue) {
            dispatch_resume(c->queue);
            dispatch_activate(c->send_queue);
        }
    }
}
DARWIN_SHIM(xpc_connection_cancel)

static const char *shim_xpc_connection_get_name(xpc_connection_t connection) {
    return darwin_conn_of(connection)->name;
}
DARWIN_SHIM(xpc_connection_get_name)

// libxpc attaches the physical peer to requests and replies. The guest keeps
// the same public client when the broker hands it a replacement endpoint.
static xpc_connection_t shim_xpc_dictionary_get_remote_connection(xpc_object_t dictionary) {
    xpc_connection_t peer = xpc_dictionary_get_remote_connection(dictionary);
    darwin_conn *c = peer ? attached(peer, &service_key) : nullptr;
    if (c) {
        return (xpc_connection_t)objc_loadWeak(&c->client) ?: peer;
    }
    return peer;
}
DARWIN_SHIM(xpc_dictionary_get_remote_connection)

static void shim_xpc_connection_set_context(xpc_connection_t connection, void *context) {
    darwin_conn *c = darwin_conn_of(connection);
    c->context = context;
    if (!c->send_queue) {
        xpc_connection_set_context(connection, context);
    }
}
DARWIN_SHIM(xpc_connection_set_context)

static void *shim_xpc_connection_get_context(xpc_connection_t connection) {
    return darwin_conn_of(connection)->context;
}
DARWIN_SHIM(xpc_connection_get_context)

static void shim_xpc_connection_set_finalizer_f(xpc_connection_t connection, xpc_finalizer_t finalizer) {
    darwin_conn *c = darwin_conn_of(connection);
    if (c->send_queue) {
        c->finalizer = finalizer;
    } else {
        xpc_connection_set_finalizer_f(connection, finalizer);
    }
}
DARWIN_SHIM(xpc_connection_set_finalizer_f)

static char *shim_xpc_connection_copy_invalidation_reason(xpc_connection_t connection) {
    darwin_conn *c = darwin_conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    const char *reason = c->invalidation;
    pthread_mutex_unlock(&darwin_locks.xpc);
    return reason ? guest_strdup(reason) : c->send_queue ? nullptr : native_invalidation_reason(connection);
}
DARWIN_SHIM(xpc_connection_copy_invalidation_reason)

static void shim_xpc_main(xpc_connection_handler_t handler) {
    const char *name = getenv("XPC_SERVICE_NAME");
    if (!name) {
        darwin_conn_bug("xpc_main() called outside of an XPC service.");
    }
    xpc_connection_t listener = shim_xpc_connection_create_listener(name, nullptr);
    xpc_connection_set_event_handler(listener, ^(xpc_object_t event) {
        if (xpc_get_type(event) == XPC_TYPE_CONNECTION) {
            handler(event);
        } else if (event == ERROR_INVALID) {
            exit(EXIT_FAILURE);
        }
    });
    shim_xpc_connection_activate(listener);
    dispatch_main();
}
DARWIN_SHIM(xpc_main)
