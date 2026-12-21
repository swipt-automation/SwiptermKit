#include "darwin_xpc_service.h"

#include <Block.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSByteOrder.h>
#include <mach-o/loader.h>
#include <mach/message.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xpc/xpc.h>

typedef void (*event_handler_f)(xpc_object_t event, void *context);

extern void native_qos_floor(xpc_connection_t, qos_class_t, int) __asm__("_xpc_connection_set_qos_class_floor");
extern void native_qos_fallback(xpc_connection_t, qos_class_t) __asm__("_xpc_connection_set_qos_class_fallback");
extern void dispatch_set_qos_class_fallback(dispatch_object_t object, qos_class_t qos_class);
extern void xpc_connection_get_audit_token(xpc_connection_t, audit_token_t *);
extern void xpc_connection_set_non_launching(xpc_connection_t, bool);
extern void xpc_connection_set_instance(xpc_connection_t, const uuid_t);
extern void xpc_connection_set_target_uid(xpc_connection_t, uid_t);
extern void xpc_connection_set_privileged(xpc_connection_t);
extern pid_t native_pid(xpc_connection_t) __asm__("_xpc_connection_get_pid");
extern void native_token(xpc_object_t, audit_token_t *) __asm__("_xpc_dictionary_get_audit_token");
extern char *native_invalidation_reason(xpc_connection_t) __asm__("_xpc_connection_copy_invalidation_reason");
int shim_kill(pid_t pid, int signal);
#define ERROR_INVALID ((xpc_object_t)XPC_ERROR_CONNECTION_INVALID)
#define ERROR_INTERRUPTED ((xpc_object_t)XPC_ERROR_CONNECTION_INTERRUPTED)

enum : uint64_t {
    MACH_SERVICE_LISTENER = 1 << 0,
    MACH_SERVICE_PRIVILEGED = 1 << 1,
};

static pthread_once_t xpc_once = PTHREAD_ONCE_INIT;

[[noreturn]] static void client_bug(const char *message) {
    fprintf(stderr, "BUG IN CLIENT OF LIBXPC: %s\n", message);
    __builtin_trap();
}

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

static void attach(xpc_object_t object, const char *key, void *data, void (*release)(void *data)) {
    pthread_once(&xpc_once, xpc_global_init);
    id holder = class_createInstance(attachment_class, sizeof(attachment));
    *(attachment *)object_getIndexedIvars(holder) = (attachment){data, release};
    objc_setAssociatedObject((id)object, key, holder, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    ((void (*)(id, SEL))objc_msgSend)(holder, sel_registerName("release"));
}

static void *attached(xpc_object_t object, const char *key) {
    id holder = objc_getAssociatedObject((id)object, key);
    return holder == nil ? nullptr : ((attachment *)object_getIndexedIvars(holder))->data;
}

// MARK: - Identity

// The process at the other end of a connection, as of when the two connected.
typedef struct {
    pid_t pid;
    uint64_t serial;
    uid_t euid;
    uid_t ruid;
    uid_t auid;
    gid_t egid;
    gid_t rgid;
    au_asid_t asid;
} identity;

// Code signature blobs (<Kernel/kern/cs_blobs.h>), big-endian.
enum : uint32_t {
    CSMAGIC_EMBEDDED_SIGNATURE = 0xfade0cc0,
    CSMAGIC_EMBEDDED_ENTITLEMENTS = 0xfade7171,
    CSSLOT_ENTITLEMENTS = 5,
};

// The entitlements property list embedded in the code signature of `image`, as a dictionary, or nullptr.
static xpc_object_t image_entitlements(const darwin_image *image) {
    const struct linkedit_data_command *signature = image->signature;
    if (signature->datasize < 12) {
        return nullptr;
    }
    const uint8_t *blob = image->slice + signature->dataoff;
    uint32_t size = signature->datasize;
    if (OSReadBigInt32(blob, 0) != CSMAGIC_EMBEDDED_SIGNATURE) {
        return nullptr;
    }
    uint32_t count = OSReadBigInt32(blob, 8);
    for (uint32_t index = 0; index < count && 12 + (size_t)(index + 1) * 8 <= size; ++index) {
        uint32_t offset = OSReadBigInt32(blob, 16 + index * 8);
        if (OSReadBigInt32(blob, 12 + index * 8) != CSSLOT_ENTITLEMENTS || (size_t)offset + 8 > size) {
            continue;
        }
        uint32_t length = OSReadBigInt32(blob, offset + 4);
        if (OSReadBigInt32(blob, offset) != CSMAGIC_EMBEDDED_ENTITLEMENTS || length < 8 ||
            (size_t)offset + length > size) {
            return nullptr;
        }
        return xpc_create_from_plist(blob + offset + 8, length - 8);
    }
    return nullptr;
}

static void identity_of(pid_t pid, identity *out) {
    darwin_slot *slot = darwin_member(darwin_runtime.registry, pid);
    darwin_cred cred;
    if (slot && darwin_slot_cred(slot, pid, &cred)) {
        *out = (identity){
            .pid = pid, .serial = slot->unique_id, .euid = cred.uid, .ruid = cred.ruid, .auid = cred.auid,
            .egid = cred.groups[0], .rgid = cred.rgid, .asid = getsid(pid),
        };
        return;
    }
    for (size_t i = 0; pid > 0 && i < DARWIN_SLOT_COUNT; ++i) {
        const darwin_slot *dead = &darwin_runtime.registry->slots[i];
        if (darwin_slot_read(dead, pid, &cred)) {
            *out = (identity){
                .pid = pid, .serial = dead->unique_id, .euid = cred.uid, .ruid = cred.ruid, .auid = cred.auid,
                .egid = cred.groups[0], .rgid = cred.rgid,
            };
            return;
        }
    }
    *out = (identity){.pid = pid > 0 ? pid : 0, .euid = (uid_t)-1, .egid = (gid_t)-1};
}

static xpc_object_t remote_entitlements(identity remote) {
    darwin_slot *slot = darwin_member(darwin_runtime.registry, remote.pid);
    if (!slot || slot->unique_id != remote.serial) {
        return nullptr;
    }
    darwin_program program;
    xpc_object_t entitlements = nullptr;
    if (darwin_program_read(&darwin_runtime, slot, &program) == 0) {
        int file = darwin_namespace_open(&darwin_runtime, program.path, O_RDONLY | O_CLOEXEC);
        if (file >= 0) {
            darwin_image image = {};
            if (darwin_read_image(&image, file) == 0) {
                entitlements = image_entitlements(&image);
            }
            if (image.file) {
                munmap(image.file, image.file_size);
            }
            close(file);
        }
        darwin_program_free(&program);
    }
    return entitlements;
}

// A named client's public connection is its connection to the container broker. Its
// service connection can be replaced without changing the client's identity.
typedef enum {
    ROLE_CLIENT,
    ROLE_LISTENER,
    ROLE_PEER,
} conn_role;

typedef struct {
    _Atomic unsigned refs;
    conn_role role;
    char *name;
    bool activated;
    unsigned suspends;
    bool bundle;
    uint64_t flags;
    bool target_uid;
    bool host;
    bool transient;
    bool non_launching;
    bool has_instance;
    uint8_t bs_type;
    uuid_t instance;
    uid_t uid;
    xpc_object_t bs_checkin;
    xpc_connection_t registration;

    // Only named clients defer sends and replace a lost service.
    dispatch_queue_t send_queue;
    dispatch_queue_t queue;
    xpc_handler_t handler;
    void *context;
    xpc_finalizer_t finalizer;
    xpc_object_t job;
    xpc_connection_t service;
    id client;
    const char *invalidation;
    identity remote;
} conn;

static void conn_release(void *raw) {
    conn *c = raw;
    if (atomic_fetch_sub(&c->refs, 1) != 1) {
        return;
    }
    if (c->handler) {
        Block_release(c->handler);
    }
    if (c->bs_checkin) {
        xpc_release(c->bs_checkin);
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
    }
    free(c->name);
    free(c);
}

static void close_connection(xpc_connection_t connection) {
    if (connection) {
        xpc_connection_cancel(connection);
        xpc_release(connection);
    }
}

static void conn_object_gone(void *raw) {
    conn *c = raw;
    pthread_mutex_lock(&darwin_locks.xpc);
    xpc_connection_t service = c->service;
    c->service = nullptr;
    if (c->send_queue && !c->activated) {
        dispatch_activate(c->queue);
        dispatch_activate(c->send_queue);
    }
    pthread_mutex_unlock(&darwin_locks.xpc);
    close_connection(service);
    close_connection(c->registration);
    conn_release(c);
}

static conn *configure(xpc_connection_t object, conn_role role, const char *name) {
    conn *c = calloc(1, sizeof(*c));
    c->refs = 1;
    c->role = role;
    c->name = name ? strdup(name) : nullptr;
    c->uid = darwin_cred_current()->uid;
    c->remote = (identity){.euid = (uid_t)-1, .egid = (gid_t)-1};
    attach(object, &connection_key, c, conn_object_gone);
    return c;
}

static conn *conn_of(xpc_connection_t object) {
    conn *c = attached(object, &connection_key);
    if (!c) {
        // Accepted peers and connections unpacked by libxpc have no guest name.
        pthread_mutex_lock(&darwin_locks.xpc);
        c = attached(object, &connection_key);
        if (!c) {
            c = configure(object, ROLE_PEER, nullptr);
        }
        pthread_mutex_unlock(&darwin_locks.xpc);
    }
    return c;
}

static conn *inactive_conn(xpc_connection_t connection, const char *message) {
    conn *c = conn_of(connection);
    if (c->activated) {
        client_bug(message);
    }
    return c;
}

static void post_locked(conn *c, xpc_object_t event) {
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

static void disconnect_service(conn *c, xpc_connection_t service, const char *reason) {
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
    c->remote = (identity){.euid = (uid_t)-1, .egid = (gid_t)-1};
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
    close_connection(service);
    if (handler) {
        Block_release(handler);
    }
}

static xpc_connection_t host_service(conn *c) {
    xpc_connection_t service = c->bundle ? xpc_connection_create(c->name, nullptr)
                                         : host_mach_service(c->name, nullptr, c->flags);
    if (!service) {
        return nullptr;
    }
    if (c->bundle && (c->flags & MACH_SERVICE_PRIVILEGED)) {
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

// Only the send queue performs lookup. A dead peer fails its own outstanding
// replies. The next send looks up a new endpoint without replaying a message.
static xpc_connection_t connect_service(conn *c, xpc_connection_t broker) {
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
    xpc_object_t reply = darwin_xpc_lookup(broker, c->job);
    identity remote = {.euid = (uid_t)-1, .egid = (gid_t)-1};
    bool host = !reply;
    if (host) {
        service = host_service(c);
    } else if (xpc_get_type(reply) != XPC_TYPE_DICTIONARY) {
        xpc_release(reply);
        disconnect_service(c, nullptr, "Broker unavailable");
        return nullptr;
    } else if (xpc_dictionary_get_value(reply, "endpoint")) {
        pid_t pid = (pid_t)xpc_dictionary_get_int64(reply, "pid");
        identity_of(pid, &remote);
        if (remote.serial && remote.serial == xpc_dictionary_get_uint64(reply, "serial")) {
            service = xpc_dictionary_create_connection(reply, "endpoint");
        }
    }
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
            pthread_mutex_lock(&darwin_locks.xpc);
            if (service == c->service) {
                post_locked(c, event);
            }
            pthread_mutex_unlock(&darwin_locks.xpc);
        }
    });
    pthread_mutex_lock(&darwin_locks.xpc);
    ended = c->invalidation != nullptr;
    if (!ended) {
        c->host = host;
        c->transient = !host && !xpc_dictionary_get_string(c->job, "key");
        c->service = xpc_retain(service);
        c->remote = remote;
    }
    pthread_mutex_unlock(&darwin_locks.xpc);
    xpc_connection_activate(service);
    if (ended) {
        close_connection(service);
        return nullptr;
    }
    return service;
}

static xpc_object_t reply_result(conn *c, xpc_connection_t service, xpc_object_t reply) {
    if (reply != ERROR_INVALID && reply != ERROR_INTERRUPTED) {
        return reply;
    }
    disconnect_service(c, service, reply == ERROR_INVALID ? "Host service unavailable" : nullptr);
    pthread_mutex_lock(&darwin_locks.xpc);
    xpc_object_t result = c->invalidation ? ERROR_INVALID : ERROR_INTERRUPTED;
    pthread_mutex_unlock(&darwin_locks.xpc);
    return result;
}

// MARK: - Creation and activation

static xpc_connection_t named_client(const char *name, dispatch_queue_t target, bool bundle, uint64_t flags) {
    xpc_connection_t object = darwin_xpc_broker();
    conn *c = configure(object, ROLE_CLIENT, name);
    objc_storeWeak(&c->client, (id)object);
    c->bundle = bundle;
    c->flags = flags;
    dispatch_queue_attr_t inactive = dispatch_queue_attr_make_initially_inactive(DISPATCH_QUEUE_SERIAL);
    c->queue = dispatch_queue_create("swipterm.darwin.xpc", inactive);
    if (target) {
        dispatch_set_target_queue(c->queue, target);
    }
    c->send_queue = dispatch_queue_create("swipterm.darwin.xpc.send", inactive);
    return object;
}

xpc_connection_t shim_xpc_connection_create_listener(const char *name, dispatch_queue_t queue) {
    xpc_connection_t object = xpc_connection_create(nullptr, queue);
    configure(object, ROLE_LISTENER, name);
    return object;
}
DARWIN_SHIM(xpc_connection_create_listener)
DARWIN_SHIM_AS(_xpc_connection_create_internal_listener, shim_xpc_connection_create_listener)

xpc_connection_t shim_xpc_connection_create(const char *name, dispatch_queue_t queue) {
    return name ? named_client(name, queue, true, 0) : shim_xpc_connection_create_listener(nullptr, queue);
}
DARWIN_SHIM(xpc_connection_create)

xpc_connection_t shim_xpc_connection_create_mach_service(const char *name, dispatch_queue_t queue, uint64_t flags) {
    if (flags & MACH_SERVICE_LISTENER) {
        return shim_xpc_connection_create_listener(name, queue);
    }
    return named_client(name, queue, false, flags);
}
DARWIN_SHIM(xpc_connection_create_mach_service)

xpc_connection_t shim_xpc_connection_create_from_endpoint(xpc_endpoint_t endpoint) {
    xpc_connection_t object = xpc_connection_create_from_endpoint(endpoint);
    configure(object, ROLE_CLIENT, nullptr);
    return object;
}
DARWIN_SHIM(xpc_connection_create_from_endpoint)

xpc_connection_t shim_xpc_connection_create_bs_service_listener(const char *name) {
    return shim_xpc_connection_create_listener(name, nullptr);
}
DARWIN_SHIM(xpc_connection_create_bs_service_listener)

void shim_xpc_connection_set_target_queue(xpc_connection_t connection, dispatch_queue_t queue) {
    conn *c = inactive_conn(connection, "Attempt to set the target queue of an activated connection.");
    if (c->send_queue) {
        dispatch_set_target_queue(c->queue, queue);
    } else {
        xpc_connection_set_target_queue(connection, queue);
    }
}
DARWIN_SHIM(xpc_connection_set_target_queue)

void shim_xpc_connection_set_event_handler(xpc_connection_t connection, xpc_handler_t handler) {
    conn *c = conn_of(connection);
    if (!c->send_queue) {
        xpc_connection_set_event_handler(connection, handler);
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

void shim__xpc_connection_set_event_handler_f(xpc_connection_t connection, event_handler_f function) {
    conn *c = conn_of(connection);
    shim_xpc_connection_set_event_handler(connection, ^(xpc_object_t event) {
        function(event, c->context);
    });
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
        close_connection(broker);
        return nullptr;
    }
    return broker;
}
DARWIN_SHIM_AS(swipterm_xpc_register_listener, register_service)

void shim_xpc_connection_activate(xpc_connection_t connection) {
    conn *c = conn_of(connection);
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
        if (c->flags & MACH_SERVICE_PRIVILEGED) scope = DARWIN_XPC_PRIVILEGED;
        c->job = darwin_xpc_job(c->name, c->uid, scope, c->non_launching, c->has_instance ? c->instance : nullptr);
        // Native clients report unknown names on activation, even without a
        // first send. Leave declared guest jobs cold until a message arrives.
        if (!xpc_dictionary_get_string(c->job, "key")) {
            xpc_retain(connection);
            dispatch_async(c->send_queue, ^{
                xpc_connection_t service = connect_service(c, connection);
                if (service) {
                    xpc_release(service);
                }
                xpc_release(connection);
            });
        }
        dispatch_activate(c->queue);
        dispatch_activate(c->send_queue);
    } else if (c->role == ROLE_LISTENER && c->name) {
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
        close_connection(registration);
    }
}
DARWIN_SHIM(xpc_connection_activate)

void shim_xpc_connection_suspend(xpc_connection_t connection) {
    conn *c = conn_of(connection);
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

void shim_xpc_connection_resume(xpc_connection_t connection) {
    conn *c = conn_of(connection);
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
        client_bug("Over-resume of a connection.");
    }
    pthread_mutex_unlock(&darwin_locks.xpc);
    if (activating) {
        shim_xpc_connection_activate(connection);
    }
}
DARWIN_SHIM(xpc_connection_resume)

// MARK: - Messages

void shim_xpc_connection_send_message(xpc_connection_t connection, xpc_object_t message) {
    conn *c = conn_of(connection);
    if (!c->send_queue) {
        xpc_connection_send_message(connection, message);
        return;
    }
    xpc_retain(connection);
    xpc_retain(message);
    dispatch_async(c->send_queue, ^{
        xpc_connection_t service = connect_service(c, connection);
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

void shim_xpc_connection_send_barrier(xpc_connection_t connection, dispatch_block_t barrier) {
    conn *c = conn_of(connection);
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

void shim_xpc_connection_send_message_with_reply(xpc_connection_t connection, xpc_object_t message,
                                                 dispatch_queue_t queue, xpc_handler_t handler) {
    conn *c = conn_of(connection);
    if (!c->send_queue) {
        xpc_connection_send_message_with_reply(connection, message, queue, handler);
        return;
    }
    dispatch_queue_t target = queue ?: c->queue;
    dispatch_retain(target);
    xpc_retain(connection);
    xpc_retain(message);
    dispatch_async(c->send_queue, ^{
        xpc_connection_t service = connect_service(c, connection);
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

xpc_object_t shim_xpc_connection_send_message_with_reply_sync(xpc_connection_t connection, xpc_object_t message) {
    conn *c = conn_of(connection);
    if (!c->send_queue) {
        return xpc_connection_send_message_with_reply_sync(connection, message);
    }
    __block xpc_connection_t service;
    dispatch_sync(c->send_queue, ^{
        service = connect_service(c, connection);
    });
    if (!service) {
        return xpc_retain(ERROR_INVALID);
    }
    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(service, message);
    xpc_object_t result = reply_result(c, service, reply);
    xpc_release(service);
    return result;
}
DARWIN_SHIM(xpc_connection_send_message_with_reply_sync)

void shim_xpc_connection_cancel(xpc_connection_t connection) {
    conn *c = conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    bool inactive = !c->activated;
    c->activated = true;
    if (c->role == ROLE_LISTENER) {
        c->invalidation = "Connection cancelled";
    }
    xpc_connection_t registration = c->registration;
    c->registration = nullptr;
    pthread_mutex_unlock(&darwin_locks.xpc);
    close_connection(registration);
    if (c->send_queue) {
        disconnect_service(c, nullptr, "Connection cancelled");
    }
    xpc_connection_cancel(connection);
    if (inactive) {
        // Balance libxpc's initial suspension without publishing or launching a service.
        xpc_connection_activate(connection);
        if (c->send_queue) {
            dispatch_activate(c->queue);
            dispatch_activate(c->send_queue);
        }
    }
}
DARWIN_SHIM(xpc_connection_cancel)

const char *shim_xpc_connection_get_name(xpc_connection_t connection) {
    return conn_of(connection)->name;
}
DARWIN_SHIM(xpc_connection_get_name)

static identity remote_of(xpc_connection_t connection) {
    conn *c = conn_of(connection);
    if (c->role == ROLE_LISTENER) {
        return c->remote;
    }
    if (!c->send_queue) {
        identity remote;
        identity_of(native_pid(connection), &remote);
        return remote;
    }
    pthread_mutex_lock(&darwin_locks.xpc);
    identity remote = c->remote;
    if (c->host && c->service && native_pid(c->service) > 0) {
        audit_token_t token = {};
        xpc_connection_get_audit_token(c->service, &token);
        remote = (identity){
            .auid = token.val[0], .euid = token.val[1], .egid = token.val[2], .ruid = token.val[3],
            .rgid = token.val[4], .pid = (pid_t)token.val[5], .asid = (au_asid_t)token.val[6], .serial = token.val[7],
        };
    }
    pthread_mutex_unlock(&darwin_locks.xpc);
    return remote;
}

uid_t shim_xpc_connection_get_euid(xpc_connection_t connection) {
    return remote_of(connection).euid;
}
DARWIN_SHIM(xpc_connection_get_euid)

gid_t shim_xpc_connection_get_egid(xpc_connection_t connection) {
    return remote_of(connection).egid;
}
DARWIN_SHIM(xpc_connection_get_egid)

pid_t shim_xpc_connection_get_pid(xpc_connection_t connection) {
    return remote_of(connection).pid;
}
DARWIN_SHIM(xpc_connection_get_pid)

au_asid_t shim_xpc_connection_get_asid(xpc_connection_t connection) {
    return remote_of(connection).asid;
}
DARWIN_SHIM(xpc_connection_get_asid)

static void audit_token_fill(const identity *remote, audit_token_t *token) {
    *token = (audit_token_t){.val = {remote->auid, remote->euid, remote->egid, remote->ruid, remote->rgid,
                                     (unsigned)remote->pid, (unsigned)remote->asid, (unsigned)remote->serial}};
}

void shim_xpc_connection_get_audit_token(xpc_connection_t connection, audit_token_t *token) {
    identity remote = remote_of(connection);
    audit_token_fill(&remote, token);
}
DARWIN_SHIM(xpc_connection_get_audit_token)

xpc_object_t shim_xpc_connection_copy_entitlement_value(xpc_connection_t connection, const char *entitlement) {
    xpc_object_t entitlements = remote_entitlements(remote_of(connection));
    if (!entitlements) {
        return nullptr;
    }
    xpc_object_t value = xpc_dictionary_get_value(entitlements, entitlement);
    if (value) {
        xpc_retain(value);
    }
    xpc_release(entitlements);
    return value;
}
DARWIN_SHIM(xpc_connection_copy_entitlement_value)

// libxpc attaches the physical peer to requests and replies. The guest keeps
// the same public client when the broker hands it a replacement endpoint.
xpc_connection_t shim_xpc_dictionary_get_remote_connection(xpc_object_t dictionary) {
    xpc_connection_t peer = xpc_dictionary_get_remote_connection(dictionary);
    conn *c = peer ? attached(peer, &service_key) : nullptr;
    if (c) {
        return (xpc_connection_t)objc_loadWeak(&c->client) ?: peer;
    }
    return peer;
}
DARWIN_SHIM(xpc_dictionary_get_remote_connection)

void shim_xpc_dictionary_get_audit_token(xpc_object_t dictionary, audit_token_t *token) {
    native_token(dictionary, token);
    if (!token->val[5]) {
        return;
    }
    identity remote;
    identity_of((pid_t)token->val[5], &remote);
    if (remote.serial) {
        audit_token_fill(&remote, token);
    }
}
DARWIN_SHIM(xpc_dictionary_get_audit_token)

void shim_xpc_connection_set_context(xpc_connection_t connection, void *context) {
    conn *c = conn_of(connection);
    c->context = context;
    if (!c->send_queue) {
        xpc_connection_set_context(connection, context);
    }
}
DARWIN_SHIM(xpc_connection_set_context)

void *shim_xpc_connection_get_context(xpc_connection_t connection) {
    return conn_of(connection)->context;
}
DARWIN_SHIM(xpc_connection_get_context)

void shim_xpc_connection_set_finalizer_f(xpc_connection_t connection, xpc_finalizer_t finalizer) {
    conn *c = conn_of(connection);
    if (c->send_queue) {
        c->finalizer = finalizer;
    } else {
        xpc_connection_set_finalizer_f(connection, finalizer);
    }
}
DARWIN_SHIM(xpc_connection_set_finalizer_f)

char *shim_xpc_connection_copy_invalidation_reason(xpc_connection_t connection) {
    conn *c = conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    char *reason = c->invalidation ? strdup(c->invalidation) : nullptr;
    pthread_mutex_unlock(&darwin_locks.xpc);
    return (reason || c->send_queue) ? reason : native_invalidation_reason(connection);
}
DARWIN_SHIM(xpc_connection_copy_invalidation_reason)

void shim_xpc_connection_set_target_uid(xpc_connection_t connection, uid_t uid) {
    conn *c = inactive_conn(connection, "Attempt to set target UID on an activated connection.");
    c->target_uid = true;
    c->uid = uid;
}
DARWIN_SHIM(xpc_connection_set_target_uid)
DARWIN_SHIM_AS(xpc_connection_set_target_user_session_uid, shim_xpc_connection_set_target_uid)

void shim_xpc_connection_set_privileged(xpc_connection_t connection) {
    conn *c = inactive_conn(connection, "Attempt to set privileged flag on an activated connection.");
    c->flags |= MACH_SERVICE_PRIVILEGED;
}
DARWIN_SHIM(xpc_connection_set_privileged)

void shim_xpc_connection_set_legacy(xpc_connection_t connection) {
    (void)inactive_conn(connection, "Attempt to set legacy flag on an activated connection.");
}
DARWIN_SHIM(xpc_connection_set_legacy)

void shim_xpc_connection_set_non_launching(xpc_connection_t connection, bool non_launching) {
    conn *c = inactive_conn(connection, "Attempt to set non-launching flag on an activated connection.");
    c->non_launching = non_launching;
}
DARWIN_SHIM(xpc_connection_set_non_launching)

void shim_xpc_connection_set_instance(xpc_connection_t connection, const uuid_t instance) {
    conn *c = inactive_conn(connection, "Attempt to set instance on an activated connection.");
    if (c->role == ROLE_LISTENER) {
        client_bug("Cannot set instance on a listener connection.");
    }
    pthread_mutex_lock(&darwin_locks.xpc);
    uuid_copy(c->instance, instance);
    c->has_instance = true;
    pthread_mutex_unlock(&darwin_locks.xpc);
}
DARWIN_SHIM(xpc_connection_set_instance)
DARWIN_SHIM_AS(xpc_connection_set_oneshot_instance, shim_xpc_connection_set_instance)

void shim_xpc_connection_get_instance(xpc_connection_t connection, uuid_t out) {
    conn *c = conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    uuid_copy(out, c->instance);
    pthread_mutex_unlock(&darwin_locks.xpc);
}
DARWIN_SHIM(xpc_connection_get_instance)

bool shim_xpc_connection_get_peer_instance(xpc_connection_t connection, uuid_t out) {
    if (conn_of(connection)->role != ROLE_PEER) {
        client_bug("Peer instance can only be queried on a peer connection.");
    }
    const char *instance = getenv("XPC_SERVICE_INSTANCE");
    return instance && uuid_parse(instance, out) == 0;
}
DARWIN_SHIM(xpc_connection_get_peer_instance)

void shim_xpc_connection_set_instance_binpref(xpc_connection_t connection, cpu_type_t cpu) {
    (void)cpu;
    (void)inactive_conn(connection, "Attempt to set instance binpref on an activated connection.");
}
DARWIN_SHIM(xpc_connection_set_instance_binpref)

void shim_xpc_connection_set_qos_class_floor(xpc_connection_t connection, qos_class_t qos, int relative_priority) {
    conn *c = conn_of(connection);
    if (c->send_queue) {
        dispatch_set_qos_class_floor(c->queue, qos, relative_priority);
    } else {
        native_qos_floor(connection, qos, relative_priority);
    }
}
DARWIN_SHIM(xpc_connection_set_qos_class_floor)

void shim_xpc_connection_set_qos_class_fallback(xpc_connection_t connection, qos_class_t qos) {
    conn *c = conn_of(connection);
    if (c->send_queue) {
        dispatch_set_qos_class_fallback(c->queue, qos);
    } else {
        native_qos_fallback(connection, qos);
    }
}
DARWIN_SHIM(xpc_connection_set_qos_class_fallback)

void shim_xpc_connection_kill(xpc_connection_t connection, int signal) {
    pid_t pid = remote_of(connection).pid;
    if (pid > 0) {
        shim_kill(pid, signal);
    }
}
DARWIN_SHIM(xpc_connection_kill)

bool shim_xpc_connection_is_extension(xpc_connection_t connection) {
    (void)conn_of(connection);
    return false;
}
DARWIN_SHIM(xpc_connection_is_extension)

char *shim_xpc_connection_copy_bundle_id(xpc_connection_t connection) {
    identity remote = remote_of(connection);
    darwin_slot *slot = darwin_member(darwin_runtime.registry, remote.pid);
    if (!slot || slot->unique_id != remote.serial) {
        return nullptr;
    }
    darwin_program program;
    if (darwin_program_read(&darwin_runtime, slot, &program) != 0) {
        return nullptr;
    }
    char *bundle_id = nullptr;
    const char *marker = strstr(program.path, "/Contents/MacOS/");
    if (marker != nullptr) {
        char plist[DARWIN_PATH_MAX];
        if (snprintf(plist, sizeof(plist), "%.*s/Contents/Info.plist", (int)(marker - program.path), program.path) <
            (int)sizeof(plist)) {
            xpc_object_t info = darwin_xpc_plist(plist);
            if (info) {
                const char *identifier = xpc_dictionary_get_string(info, "CFBundleIdentifier");
                if (identifier) {
                    bundle_id = strdup(identifier);
                }
                xpc_release(info);
            }
        }
    }
    darwin_program_free(&program);
    return bundle_id;
}
DARWIN_SHIM(xpc_connection_copy_bundle_id)

void shim_xpc_connection_enable_termination_imminent_event(xpc_connection_t connection) {
    (void)inactive_conn(connection, "Attempt to modify an activated connection.");
}
DARWIN_SHIM(xpc_connection_enable_termination_imminent_event)
DARWIN_SHIM_AS(xpc_connection_enable_sim2host_4sim, shim_xpc_connection_enable_termination_imminent_event)

void shim___xpc_connection_set_logging(xpc_connection_t connection, bool enabled) {
    (void)conn_of(connection);
    (void)enabled;
}
DARWIN_SHIM(__xpc_connection_set_logging)

int shim_xpc_connection_set_peer_code_signing_requirement(xpc_connection_t connection, const char *requirement) {
    if (!requirement || !*requirement) {
        return EINVAL;
    }
    (void)inactive_conn(connection, "Attempt to set peer requirement on an activated connection.");
    return 0;
}
DARWIN_SHIM(xpc_connection_set_peer_code_signing_requirement)
DARWIN_SHIM_AS(xpc_connection_set_peer_entitlement_exists_requirement,
               shim_xpc_connection_set_peer_code_signing_requirement)

int shim_xpc_connection_set_peer_entitlement_matches_value_requirement(xpc_connection_t connection,
                                                                       const char *entitlement, xpc_object_t value) {
    xpc_type_t type = value ? xpc_get_type(value) : nullptr;
    if (!entitlement || !*entitlement ||
        (type != XPC_TYPE_BOOL && type != XPC_TYPE_STRING && type != XPC_TYPE_INT64)) {
        return EINVAL;
    }
    (void)inactive_conn(connection, "Attempt to set peer requirement on an activated connection.");
    return 0;
}
DARWIN_SHIM(xpc_connection_set_peer_entitlement_matches_value_requirement)

int shim_xpc_connection_set_peer_team_identity_requirement(xpc_connection_t connection, const char *identifier) {
    (void)identifier;
    (void)inactive_conn(connection, "Attempt to set peer requirement on an activated connection.");
    return 0;
}
DARWIN_SHIM(xpc_connection_set_peer_team_identity_requirement)
DARWIN_SHIM_AS(xpc_connection_set_peer_platform_identity_requirement,
               shim_xpc_connection_set_peer_team_identity_requirement)

int shim_xpc_connection_set_peer_lightweight_code_requirement(xpc_connection_t connection, xpc_object_t lwcr) {
    if (!lwcr || xpc_get_type(lwcr) != XPC_TYPE_DICTIONARY) {
        return EINVAL;
    }
    (void)inactive_conn(connection, "Attempt to set peer requirement on an activated connection.");
    return 0;
}
DARWIN_SHIM(xpc_connection_set_peer_lightweight_code_requirement)

void shim_xpc_connection_set_peer_requirement(xpc_connection_t connection, void *requirement) {
    (void)requirement;
    (void)inactive_conn(connection, "Attempt to set peer requirement on an activated connection.");
}
DARWIN_SHIM(xpc_connection_set_peer_requirement)

void shim_xpc_connection_set_bs_type(xpc_connection_t connection, uint32_t type) {
    conn *c = inactive_conn(connection, "Attempt to set BS type on an activated connection.");
    pthread_mutex_lock(&darwin_locks.xpc);
    c->bs_type = (uint8_t)(type & 3);
    pthread_mutex_unlock(&darwin_locks.xpc);
}
DARWIN_SHIM(xpc_connection_set_bs_type)

uint32_t shim_xpc_connection_get_bs_type(xpc_connection_t connection) {
    conn *c = conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    uint32_t type = c->bs_type;
    pthread_mutex_unlock(&darwin_locks.xpc);
    return type;
}
DARWIN_SHIM(xpc_connection_get_bs_type)

bool shim_xpc_connection_set_bs_checkin_info(xpc_connection_t connection, xpc_object_t info) {
    conn *c = inactive_conn(connection, "Attempt to set BS checkin info on an activated connection.");
    if (c->role != ROLE_CLIENT) {
        client_bug("BS checkin info can only be set on a client connection.");
    }
    xpc_object_t copy = info ? xpc_copy(info) : nullptr;
    if (info && !copy) {
        return false;
    }
    pthread_mutex_lock(&darwin_locks.xpc);
    xpc_object_t previous = c->bs_checkin;
    c->bs_checkin = copy;
    pthread_mutex_unlock(&darwin_locks.xpc);
    if (previous) {
        xpc_release(previous);
    }
    return true;
}
DARWIN_SHIM(xpc_connection_set_bs_checkin_info)

xpc_object_t shim_xpc_connection_consume_bs_checkin_info(xpc_connection_t connection) {
    conn *c = inactive_conn(connection, "Attempt to consume BS checkin info on an activated connection.");
    if (c->role == ROLE_LISTENER) {
        client_bug("BS checkin info cannot be consumed on a listener connection.");
    }
    pthread_mutex_lock(&darwin_locks.xpc);
    xpc_object_t info = c->bs_checkin;
    c->bs_checkin = nullptr;
    pthread_mutex_unlock(&darwin_locks.xpc);
    return info;
}
DARWIN_SHIM(xpc_connection_consume_bs_checkin_info)

xpc_endpoint_t shim_xpc_connection_bs_seal_listener(xpc_connection_t connection) {
    conn *c = conn_of(connection);
    if (c->role != ROLE_LISTENER) {
        client_bug("Only listener connections can be sealed.");
    }
    shim_xpc_connection_activate(connection);
    return xpc_endpoint_create(connection);
}
DARWIN_SHIM(xpc_connection_bs_seal_listener)

void shim_xpc_connection_set_bootstrap(xpc_connection_t connection, xpc_object_t bootstrap) {
    (void)conn_of(connection);
    (void)bootstrap;
}
DARWIN_SHIM(xpc_connection_set_bootstrap)

void shim_xpc_connection_set_event_channel(xpc_connection_t connection, const char *channel) {
    conn *c = conn_of(connection);
    if (c->role == ROLE_PEER) {
        client_bug("Cannot set event channel on a peer connection.");
    }
    (void)channel;
}
DARWIN_SHIM(xpc_connection_set_event_channel)

void shim_xpc_connection_set_distorter(xpc_connection_t connection, void *distorter) {
    (void)conn_of(connection);
    (void)distorter;
}
DARWIN_SHIM(xpc_connection_set_distorter)

uint64_t shim_xpc_connection_get_filter_policy_id_4test(xpc_connection_t connection) {
    conn *c = conn_of(connection);
    if (c->role != ROLE_PEER) {
        client_bug("Filter policy ID can only be queried on a peer connection.");
    }
    return 0;
}
DARWIN_SHIM(xpc_connection_get_filter_policy_id_4test)

mach_port_t shim__xpc_connection_get_recvp_4test(xpc_connection_t connection) {
    (void)conn_of(connection);
    return MACH_PORT_NULL;
}
DARWIN_SHIM(_xpc_connection_get_recvp_4test)

xpc_connection_t shim__xpc_connection_get_parent_4test(xpc_connection_t connection) {
    (void)conn_of(connection);
    return nullptr;
}
DARWIN_SHIM(_xpc_connection_get_parent_4test)

bool shim_container_xpc_connection_is_shared(xpc_connection_t connection) {
    (void)conn_of(connection);
    return false;
}
DARWIN_SHIM(container_xpc_connection_is_shared)

void shim_xpc_main(xpc_connection_handler_t handler) {
    const char *name = getenv("XPC_SERVICE_NAME");
    if (!name) {
        client_bug("xpc_main() called outside of an XPC service.");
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

char *shim_xpc_copy_description(xpc_object_t object) {
    if (xpc_get_type(object) != XPC_TYPE_CONNECTION) {
        return xpc_copy_description(object);
    }
    conn *c = conn_of(object);
    identity remote = remote_of(object);
    char *description;
    asprintf(&description, "<connection: %p> { name = %s, listener = %s, pid = %d, euid = %d, egid = %d, asid = %d }",
             (void *)object, c->name ?: "(anonymous)", c->role == ROLE_LISTENER ? "true" : "false",
             remote.pid, (int)remote.euid, (int)remote.egid, remote.asid);
    return description;
}
DARWIN_SHIM(xpc_copy_description)
