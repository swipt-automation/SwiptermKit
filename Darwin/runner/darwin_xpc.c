#include "darwin_xpc_service.h"
#include "darwin_xpc_wire.h"

#include <Block.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSByteOrder.h>
#include <mach-o/loader.h>
#include <mach/message.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xpc/xpc.h>

typedef void (*connection_handler)(xpc_connection_t connection);
typedef void (*event_handler_f)(xpc_object_t event, void *context);

extern void dispatch_set_qos_class_fallback(dispatch_object_t object, qos_class_t qos_class);
int shim_kill(pid_t pid, int signal);
static xpc_object_t shim_xpc_copy(xpc_object_t object);

// The connection errors, which are constant objects.
#define ERROR_INVALID ((xpc_object_t)XPC_ERROR_CONNECTION_INVALID)
#define ERROR_INTERRUPTED ((xpc_object_t)XPC_ERROR_CONNECTION_INTERRUPTED)

enum : uint64_t {
    MACH_SERVICE_LISTENER = 1 << 0,
    MACH_SERVICE_PRIVILEGED = 1 << 1,
};

static dispatch_queue_t host_queue;
static pthread_once_t xpc_once = PTHREAD_ONCE_INIT;

[[noreturn]] static void client_bug(const char *message) {
    fprintf(stderr, "BUG IN CLIENT OF LIBXPC: %s\n", message);
    __builtin_trap();
}

typedef enum : uint8_t {
    ATTACH_CONNECTION,
    ATTACH_ENDPOINT,
    ATTACH_MESSAGE,
    ATTACH_COUNT,
} attach_kind;

typedef struct {
    void *data;
    void (*release)(void *data);
} attachment;

static char attach_keys[ATTACH_COUNT];
static Class attachment_class;

static void attachment_dealloc(id self, SEL selector) {
    attachment *ivars = object_getIndexedIvars(self);
    ivars->release(ivars->data);
    struct objc_super super = {self, class_getSuperclass(attachment_class)};
    ((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&super, selector);
}

static void xpc_global_init(void) {
    host_queue = dispatch_queue_create("com.apple.xpc.runtime", DISPATCH_QUEUE_SERIAL);
    attachment_class = objc_allocateClassPair(objc_getClass("NSObject"), "SwiptermDarwinXPCAttachment", 0);
    class_addMethod(attachment_class, sel_registerName("dealloc"), (IMP)attachment_dealloc, "v@:");
    objc_registerClassPair(attachment_class);
}

static void attach(xpc_object_t object, attach_kind kind, void *data, void (*release)(void *data)) {
    pthread_once(&xpc_once, xpc_global_init);
    id holder = class_createInstance(attachment_class, sizeof(attachment));
    *(attachment *)object_getIndexedIvars(holder) = (attachment){data, release};
    objc_setAssociatedObject((id)object, &attach_keys[kind], holder, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    ((void (*)(id, SEL))objc_msgSend)(holder, sel_registerName("release"));
}

static void *attached(xpc_object_t object, attach_kind kind) {
    id holder = objc_getAssociatedObject((id)object, &attach_keys[kind]);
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

static void identity_of(int fd, identity *out) {
    pid_t pid = ipc_peer(fd);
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

typedef struct reply reply;
typedef struct conn conn;

typedef enum {
    ROLE_CLIENT,
    ROLE_LISTENER,
    ROLE_PEER,
} conn_role;

struct reply {
    uint64_t id;
    xpc_connection_t keep;
    dispatch_queue_t queue;
    xpc_handler_t handler;
    dispatch_semaphore_t waiter;
    xpc_object_t result;
    reply *next;
};

struct conn {
    unsigned refs;
    conn_role role;
    xpc_connection_t object;
    xpc_connection_t runtime_ref;
    dispatch_queue_t queue;
    dispatch_queue_t send_queue;
    dispatch_source_t reader;
    bool activated;
    unsigned suspends;
    bool cancelled;
    bool ended;
    bool finished;
    xpc_handler_t handler;
    connection_handler function;
    event_handler_f event_function;
    void *context;
    xpc_finalizer_t finalizer;
    char *name;
    const char *invalidation;
    bool bundle;
    bool privileged;
    bool non_launching;
    bool has_instance;
    uint8_t bs_type;
    uuid_t instance;
    xpc_object_t bs_checkin;
    uid_t uid;
    ipc_packet job;
    int control;
    int fd;
    char *endpoint;
    bool has_remote;
    identity remote;
    uint64_t next_id;
    reply *replies;
    conn *next;
};

typedef struct {
    xpc_connection_t connection;
    uint64_t request;
    uint64_t answers;
} message_info;

static conn *connections;

void darwin_xpc_disconnect(void) {
    for (conn *c = connections; c; c = c->next) {
        if (c->fd >= 0) {
            close(c->fd);
            c->fd = -1;
        }
        if (c->control >= 0) {
            close(c->control);
            c->control = -1;
        }
        c->reader = nullptr;
        c->ended = true;
    }
}

static void message_info_release(void *raw) {
    message_info *info = raw;
    xpc_release(info->connection);
    free(info);
}

static void conn_destroy(void *raw) {
    conn *c = raw;
    if (c->handler) {
        Block_release(c->handler);
    }
    if (c->bs_checkin) {
        xpc_release(c->bs_checkin);
    }
    if (c->finalizer) {
        dispatch_async_f(c->queue, c->context, c->finalizer);
    }
    dispatch_release(c->queue);
    dispatch_release(c->send_queue);
    ipc_dispose(&c->job);
    free(c->name);
    free(c->endpoint);
    free(c);
}

static void conn_release_locked(conn *c) {
    if (--c->refs) {
        return;
    }
    for (conn **link = &connections; *link; link = &(*link)->next) {
        if (*link == c) {
            *link = c->next;
            break;
        }
    }
    dispatch_async_f(host_queue, c, conn_destroy);
}

static void conn_release(conn *c) {
    pthread_mutex_lock(&darwin_locks.xpc);
    conn_release_locked(c);
    pthread_mutex_unlock(&darwin_locks.xpc);
}

static void end_locked(conn *c, const char *reason);

static void conn_object_gone(void *raw) {
    conn *c = raw;
    pthread_mutex_lock(&darwin_locks.xpc);
    c->object = nullptr;
    end_locked(c, "Connection released");
    if (!c->activated) {
        c->activated = true;
        dispatch_activate(c->queue);
        dispatch_activate(c->send_queue);
    }
    while (c->suspends) {
        --c->suspends;
        dispatch_resume(c->queue);
        dispatch_resume(c->send_queue);
    }
    conn_release_locked(c);
    pthread_mutex_unlock(&darwin_locks.xpc);
}

static xpc_connection_t host_connection(void) {
    pthread_once(&xpc_once, xpc_global_init);
    xpc_connection_t object = xpc_connection_create(nullptr, host_queue);
    xpc_connection_set_event_handler(object, ^(xpc_object_t event) {
        (void)event;
    });
    xpc_connection_activate(object);
    return object;
}

static conn *conn_create(conn_role role, const char *name, dispatch_queue_t target) {
    conn *c = calloc(1, sizeof(*c));
    c->refs = 1;
    c->role = role;
    c->name = name ? strdup(name) : nullptr;
    c->control = -1;
    c->fd = -1;
    c->uid = darwin_cred_current()->uid;
    if (role == ROLE_LISTENER) {
        asprintf(&c->endpoint, "xpc/%d.%08x", getpid(), arc4random());
    }
    dispatch_queue_attr_t inactive = dispatch_queue_attr_make_initially_inactive(DISPATCH_QUEUE_SERIAL);
    c->queue = dispatch_queue_create("swipterm.darwin.xpc", inactive);
    if (target) {
        dispatch_set_target_queue(c->queue, target);
    }
    c->send_queue = dispatch_queue_create("swipterm.darwin.xpc.send", inactive);
    c->object = host_connection();
    attach(c->object, ATTACH_CONNECTION, c, conn_object_gone);
    pthread_mutex_lock(&darwin_locks.xpc);
    c->next = connections;
    connections = c;
    pthread_mutex_unlock(&darwin_locks.xpc);
    return c;
}

static conn *conn_of(xpc_object_t object) {
    conn *c = object ? attached(object, ATTACH_CONNECTION) : nullptr;
    if (!c) {
        client_bug("Given object not of required type.");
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

static void reply_complete(reply *r, xpc_object_t result) {
    if (r->waiter) {
        r->result = result;
        dispatch_semaphore_signal(r->waiter);
    } else {
        dispatch_async(r->queue, ^{
            r->handler(result);
            Block_release(r->handler);
            xpc_release(result);
            xpc_release(r->keep);
            dispatch_release(r->queue);
            free(r);
        });
    }
}

static void replies_fail_locked(conn *c, xpc_object_t error) {
    while (c->replies) {
        reply *r = c->replies;
        c->replies = r->next;
        reply_complete(r, xpc_retain(error));
    }
}

static void event_post_locked(conn *c, xpc_object_t object, bool final) {
    ++c->refs;
    dispatch_async(c->queue, ^{
        pthread_mutex_lock(&darwin_locks.xpc);
        bool live = c->object && !c->finished && (!c->cancelled || final);
        connection_handler function = live ? c->function : nullptr;
        event_handler_f event_function = live ? c->event_function : nullptr;
        void *context = c->context;
        xpc_handler_t handler = live && c->handler ? Block_copy(c->handler) : nullptr;
        xpc_connection_t runtime_ref = nullptr;
        xpc_handler_t finished = nullptr;
        if (final) {
            c->finished = true;
            finished = c->handler;
            c->handler = nullptr;
            c->event_function = nullptr;
            runtime_ref = c->runtime_ref;
            c->runtime_ref = nullptr;
        }
        pthread_mutex_unlock(&darwin_locks.xpc);
        if (function && xpc_get_type(object) == XPC_TYPE_CONNECTION) {
            function(object);
        } else if (handler) {
            handler(object);
        } else if (event_function) {
            event_function(object, context);
        } else if (xpc_get_type(object) == XPC_TYPE_CONNECTION) {
            conn *peer = conn_of(object);
            pthread_mutex_lock(&darwin_locks.xpc);
            end_locked(peer, "Connection refused by the listener");
            pthread_mutex_unlock(&darwin_locks.xpc);
        }
        if (handler) {
            Block_release(handler);
        }
        if (finished) {
            Block_release(finished);
        }
        if (runtime_ref) {
            xpc_release(runtime_ref);
        }
        xpc_release(object);
        conn_release(c);
    });
}

static void disconnect_locked(conn *c) {
    if (c->reader) {
        if (c->role == ROLE_LISTENER) {
            char path[PATH_MAX];
            snprintf(path, sizeof(path), "%s/%s", darwin_runtime.run_path, c->endpoint);
            unlink(path);
        }
        shutdown(c->fd, SHUT_RDWR);
        dispatch_source_cancel(c->reader);
        dispatch_release(c->reader);
        c->reader = nullptr;
        c->fd = -1;
    }
    if (c->control >= 0) {
        shutdown(c->control, SHUT_RDWR);
        if (c->role == ROLE_LISTENER) {
            close(c->control);
            c->control = -1;
        }
    }
}

static void end_locked(conn *c, const char *reason) {
    if (c->ended) {
        return;
    }
    c->ended = true;
    c->invalidation = reason;
    disconnect_locked(c);
    replies_fail_locked(c, ERROR_INVALID);
    if (c->object) {
        event_post_locked(c, xpc_retain(ERROR_INVALID), true);
    }
    if (!c->activated && c->runtime_ref) {
        dispatch_async_f(host_queue, c->runtime_ref, (dispatch_function_t)xpc_release);
        c->runtime_ref = nullptr;
    }
}

static void peer_gone_locked(conn *c) {
    if (c->role == ROLE_CLIENT && c->name && !c->ended) {
        disconnect_locked(c);
        replies_fail_locked(c, ERROR_INTERRUPTED);
        event_post_locked(c, xpc_retain(ERROR_INTERRUPTED), false);
    } else {
        end_locked(c, "Peer went away");
    }
}

static void receive_message(conn *c, int fd) {
    ipc_packet packet;
    bool received = ipc_receive(fd, &packet);
    xpc_object_t object = received ? darwin_xpc_decode(&packet) : nullptr;
    pthread_mutex_lock(&darwin_locks.xpc);
    if (c->fd == fd && c->object && !c->ended) {
        if (!object) {
            peer_gone_locked(c);
        } else {
            message_info *info = calloc(1, sizeof(*info));
            info->connection = xpc_retain(c->object);
            attach(object, ATTACH_MESSAGE, info, message_info_release);
            if (packet.header.kind == IPC_REPLY) {
                for (reply **link = &c->replies; *link; link = &(*link)->next) {
                    reply *r = *link;
                    if (r->id == packet.header.id) {
                        *link = r->next;
                        reply_complete(r, object);
                        object = nullptr;
                        break;
                    }
                }
            } else {
                info->request = packet.header.id;
                event_post_locked(c, object, false);
                object = nullptr;
            }
        }
    }
    pthread_mutex_unlock(&darwin_locks.xpc);
    if (object) {
        xpc_release(object);
    }
    if (received) {
        ipc_dispose(&packet);
    }
}

static void accept_peer(conn *listener, int fd);

static void watch_locked(conn *c, int fd) {
    c->fd = fd;
    ++c->refs;
    c->reader = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0,
                                        dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0));
    dispatch_source_set_event_handler(c->reader, ^{
        if (c->role == ROLE_LISTENER) {
            accept_peer(c, fd);
        } else {
            receive_message(c, fd);
        }
    });
    dispatch_source_set_cancel_handler(c->reader, ^{
        dispatch_async(c->send_queue, ^{
            close(fd);
            conn_release(c);
        });
    });
    dispatch_activate(c->reader);
}

static void accept_peer(conn *listener, int fd) {
    int socket = ipc_accept(fd);
    if (socket < 0) {
        return;
    }
    fcntl(socket, F_SETFL, 0);
    identity remote;
    identity_of(socket, &remote);
    conn *peer = conn_create(ROLE_PEER, listener->name, nullptr);
    pthread_mutex_lock(&darwin_locks.xpc);
    peer->remote = remote;
    peer->has_remote = true;
    if (listener->ended) {
        close(socket);
        pthread_mutex_unlock(&darwin_locks.xpc);
        xpc_release(peer->object);
        return;
    }
    peer->runtime_ref = peer->object;
    watch_locked(peer, socket);
    event_post_locked(listener, xpc_retain(peer->object), false);
    pthread_mutex_unlock(&darwin_locks.xpc);
}

static int connect_peer(conn *c) {
    pthread_mutex_lock(&darwin_locks.xpc);
    int fd = c->fd;
    bool connecting = !c->ended && fd < 0 && c->role == ROLE_CLIENT;
    pthread_mutex_unlock(&darwin_locks.xpc);
    if (!connecting) {
        return fd;
    }
    char *endpoint = nullptr;
    if (c->name) {
        int control = ipc_socket(&darwin_runtime, "control.sock", false);
        if (control >= 0) {
            pthread_mutex_lock(&darwin_locks.xpc);
            c->control = control;
            bool live = !c->ended;
            pthread_mutex_unlock(&darwin_locks.xpc);
            if (live) {
                endpoint = darwin_xpc_request(control, &c->job);
            }
            pthread_mutex_lock(&darwin_locks.xpc);
            c->control = -1;
            pthread_mutex_unlock(&darwin_locks.xpc);
            close(control);
        }
    } else if (c->endpoint) {
        endpoint = strdup(c->endpoint);
    }
    bool missing = endpoint && !*endpoint;
    fd = endpoint && !missing ? ipc_socket(&darwin_runtime, endpoint, false) : -1;
    identity remote;
    if (fd >= 0) {
        identity_of(fd, &remote);
    }
    pthread_mutex_lock(&darwin_locks.xpc);
    if (c->ended) {
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
    } else if (missing) {
        end_locked(c, "Service not found");
    } else if (fd < 0) {
        peer_gone_locked(c);
    } else {
        free(c->endpoint);
        c->endpoint = endpoint;
        endpoint = nullptr;
        c->remote = remote;
        c->has_remote = true;
        watch_locked(c, fd);
    }
    pthread_mutex_unlock(&darwin_locks.xpc);
    free(endpoint);
    return fd;
}

static void send_message(conn *c, xpc_object_t message, reply *r) {
    if (c->role == ROLE_LISTENER) {
        client_bug("Cannot send messages on a listener connection.");
    }
    if (xpc_get_type(message) != XPC_TYPE_DICTIONARY) {
        client_bug("Message must be a dictionary.");
    }
    __block ipc_packet packet = {.header.kind = IPC_MESSAGE};
    xpc_type_t unsupported = nullptr;
    if (!darwin_xpc_encode(&packet, message, &unsupported)) {
        ipc_dispose(&packet);
        if (unsupported) {
            char reason[160];
            snprintf(reason, sizeof(reason), "Cannot send a message containing an unsupported XPC value of type %s.",
                     xpc_type_get_name(unsupported));
            client_bug(reason);
        }
        if (r) {
            reply_complete(r, xpc_retain(ERROR_INVALID));
        }
        return;
    }
    message_info *info = attached(message, ATTACH_MESSAGE);
    pthread_mutex_lock(&darwin_locks.xpc);
    if (info && info->answers && !r) {
        c = conn_of(info->connection);
        packet.header.kind = IPC_REPLY;
        packet.header.id = info->answers;
        info->answers = 0;
    }
    ++c->refs;
    dispatch_async(c->send_queue, ^{
        int fd = connect_peer(c);
        pthread_mutex_lock(&darwin_locks.xpc);
        bool ready = fd >= 0 && c->fd == fd && !c->ended;
        if (r) {
            if (ready) {
                packet.header.id = r->id = ++c->next_id;
                r->next = c->replies;
                c->replies = r;
            } else {
                reply_complete(r, xpc_retain(c->ended ? ERROR_INVALID : ERROR_INTERRUPTED));
            }
        }
        pthread_mutex_unlock(&darwin_locks.xpc);
        if (ready && !ipc_send(fd, &packet)) {
            pthread_mutex_lock(&darwin_locks.xpc);
            if (c->fd == fd) {
                peer_gone_locked(c);
            }
            pthread_mutex_unlock(&darwin_locks.xpc);
        }
        ipc_dispose(&packet);
        conn_release(c);
    });
    pthread_mutex_unlock(&darwin_locks.xpc);
}

char *darwin_xpc_endpoint_path(xpc_object_t object) {
    if (xpc_get_type(object) == XPC_TYPE_ENDPOINT) {
        const char *path = attached(object, ATTACH_ENDPOINT);
        return path ? strdup(path) : nullptr;
    }
    conn *c = conn_of(object);
    pthread_mutex_lock(&darwin_locks.xpc);
    bool resolve = !c->endpoint && c->name && c->role == ROLE_CLIENT && c->activated && !c->suspends;
    pthread_mutex_unlock(&darwin_locks.xpc);
    if (resolve) {
        dispatch_sync(c->send_queue, ^{
            connect_peer(c);
        });
    }
    pthread_mutex_lock(&darwin_locks.xpc);
    char *path = c->endpoint ? strdup(c->endpoint) : nullptr;
    pthread_mutex_unlock(&darwin_locks.xpc);
    return path;
}

xpc_endpoint_t darwin_xpc_endpoint(const char *path) {
    if (!path || !*path) {
        return nullptr;
    }
    static pid_t cached_pid;
    static xpc_connection_t placeholder;
    pid_t pid = getpid();
    pthread_mutex_lock(&darwin_locks.xpc);
    if (cached_pid != pid) {
        placeholder = host_connection();
        cached_pid = pid;
    }
    xpc_connection_t target = placeholder;
    pthread_mutex_unlock(&darwin_locks.xpc);
    xpc_endpoint_t endpoint = xpc_endpoint_create(target);
    attach(endpoint, ATTACH_ENDPOINT, strdup(path), free);
    return endpoint;
}

static xpc_endpoint_t endpoint_create(conn *c) {
    char *path = darwin_xpc_endpoint_path(c->object);
    if (!path) {
        return nullptr;
    }
    xpc_endpoint_t endpoint = darwin_xpc_endpoint(path);
    free(path);
    return endpoint;
}

xpc_connection_t shim_xpc_connection_create(const char *name, dispatch_queue_t queue) {
    conn *c = conn_create(name ? ROLE_CLIENT : ROLE_LISTENER, name, queue);
    c->bundle = name != nullptr;
    return c->object;
}
DARWIN_SHIM(xpc_connection_create)

xpc_connection_t shim_xpc_connection_create_mach_service(const char *name, dispatch_queue_t queue, uint64_t flags) {
    conn *c = conn_create(flags & MACH_SERVICE_LISTENER ? ROLE_LISTENER : ROLE_CLIENT, name, queue);
    c->privileged = (flags & MACH_SERVICE_PRIVILEGED) != 0;
    return c->object;
}
DARWIN_SHIM(xpc_connection_create_mach_service)

xpc_connection_t shim_xpc_connection_create_from_endpoint(xpc_endpoint_t endpoint) {
    conn *c = conn_create(ROLE_CLIENT, nullptr, nullptr);
    c->endpoint = darwin_xpc_endpoint_path(endpoint);
    return c->object;
}
DARWIN_SHIM(xpc_connection_create_from_endpoint)

xpc_connection_t shim_xpc_connection_create_listener(const char *name, dispatch_queue_t queue) {
    return conn_create(ROLE_LISTENER, name, queue)->object;
}
DARWIN_SHIM(xpc_connection_create_listener)
DARWIN_SHIM_AS(_xpc_connection_create_internal_listener, shim_xpc_connection_create_listener)

xpc_connection_t shim_xpc_connection_create_bs_service_listener(const char *name) {
    return conn_create(ROLE_LISTENER, name, nullptr)->object;
}
DARWIN_SHIM(xpc_connection_create_bs_service_listener)

xpc_endpoint_t shim_xpc_endpoint_create(xpc_connection_t connection) {
    return endpoint_create(conn_of(connection));
}
DARWIN_SHIM(xpc_endpoint_create)

void shim_xpc_connection_set_target_queue(xpc_connection_t connection, dispatch_queue_t queue) {
    conn *c = inactive_conn(connection, "Attempt to set the target queue of an activated connection.");
    dispatch_set_target_queue(c->queue, queue);
}
DARWIN_SHIM(xpc_connection_set_target_queue)

void shim_xpc_connection_set_event_handler(xpc_connection_t connection, xpc_handler_t handler) {
    conn *c = conn_of(connection);
    xpc_handler_t copy = Block_copy(handler);
    pthread_mutex_lock(&darwin_locks.xpc);
    xpc_handler_t old = c->handler;
    if (c->finished) {
        old = copy;
    } else {
        c->handler = copy;
        c->event_function = nullptr;
    }
    pthread_mutex_unlock(&darwin_locks.xpc);
    if (old) {
        Block_release(old);
    }
}
DARWIN_SHIM(xpc_connection_set_event_handler)

void shim__xpc_connection_set_event_handler_f(xpc_connection_t connection, event_handler_f handler) {
    conn *c = conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    xpc_handler_t old = c->handler;
    if (!c->finished) {
        c->handler = nullptr;
        c->event_function = handler;
    } else {
        old = nullptr;
    }
    pthread_mutex_unlock(&darwin_locks.xpc);
    if (old) {
        Block_release(old);
    }
}
DARWIN_SHIM(_xpc_connection_set_event_handler_f)

static int register_service(conn *c) {
    int fd = ipc_socket(&darwin_runtime, "control.sock", false);
    if (fd < 0) {
        return -1;
    }
    ipc_packet request = {.header.kind = IPC_REGISTER};
    ipc_add_string(&request, c->name);
    ipc_add_string(&request, c->endpoint);
    char *endpoint = darwin_xpc_request(fd, &request);
    ipc_dispose(&request);
    if (!endpoint) {
        close(fd);
        return -1;
    }
    free(endpoint);
    return fd;
}

static void activate(conn *c) {
    pthread_mutex_lock(&darwin_locks.xpc);
    bool first = !c->activated;
    c->activated = true;
    pthread_mutex_unlock(&darwin_locks.xpc);
    if (!first) {
        return;
    }
    int fd = -1, control = -1;
    bool valid = true;
    if (c->role == ROLE_CLIENT && c->name) {
        c->job.header.kind = IPC_LOOKUP;
        c->job.header.id = c->non_launching ? 1 : 0;
        if (!darwin_xpc_job(&c->job, c->name, c->uid, c->bundle, c->privileged)) {
            if (c->bundle) {
                valid = false;
            } else {
                c->job = (ipc_packet){.header = {.kind = IPC_LOOKUP, .id = c->non_launching ? 1 : 0}};
                ipc_add_string(&c->job, c->name);
                ipc_add_string(&c->job, "");
            }
        }
    } else if (c->role == ROLE_CLIENT) {
        valid = c->endpoint != nullptr;
    } else if (c->role == ROLE_LISTENER) {
        fd = ipc_socket(&darwin_runtime, c->endpoint, true);
        valid = fd >= 0;
        if (valid) {
            fcntl(fd, F_SETFL, O_NONBLOCK);
            if (c->name) {
                control = register_service(c);
                valid = control >= 0;
            }
        }
    }
    pthread_mutex_lock(&darwin_locks.xpc);
    if (!valid || c->ended) {
        if (fd >= 0) {
            close(fd);
        }
        if (control >= 0) {
            close(control);
        }
        end_locked(c, "Service not found");
    } else if (c->role == ROLE_LISTENER) {
        c->control = control;
        watch_locked(c, fd);
    }
    dispatch_activate(c->queue);
    dispatch_activate(c->send_queue);
    pthread_mutex_unlock(&darwin_locks.xpc);
}

void shim_xpc_connection_activate(xpc_connection_t connection) {
    activate(conn_of(connection));
}
DARWIN_SHIM(xpc_connection_activate)

void shim_xpc_connection_suspend(xpc_connection_t connection) {
    conn *c = conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    c->suspends++;
    dispatch_suspend(c->queue);
    dispatch_suspend(c->send_queue);
    pthread_mutex_unlock(&darwin_locks.xpc);
}
DARWIN_SHIM(xpc_connection_suspend)

void shim_xpc_connection_resume(xpc_connection_t connection) {
    conn *c = conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    bool activating = !c->activated && c->suspends == 0;
    if (!activating && c->suspends == 0) {
        pthread_mutex_unlock(&darwin_locks.xpc);
        client_bug("Over-resume of a connection.");
    }
    if (!activating) {
        c->suspends--;
        dispatch_resume(c->queue);
        dispatch_resume(c->send_queue);
    }
    pthread_mutex_unlock(&darwin_locks.xpc);
    if (activating) {
        activate(c);
    }
}
DARWIN_SHIM(xpc_connection_resume)

void shim_xpc_connection_send_message(xpc_connection_t connection, xpc_object_t message) {
    send_message(conn_of(connection), message, nullptr);
}
DARWIN_SHIM(xpc_connection_send_message)
DARWIN_SHIM_AS(xpc_connection_send_notification, shim_xpc_connection_send_message)

void shim_xpc_connection_send_barrier(xpc_connection_t connection, dispatch_block_t barrier) {
    conn *c = conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    ++c->refs;
    dispatch_async(c->send_queue, ^{
        dispatch_async(c->queue, barrier);
        conn_release(c);
    });
    pthread_mutex_unlock(&darwin_locks.xpc);
}
DARWIN_SHIM(xpc_connection_send_barrier)

void shim_xpc_connection_send_message_with_reply(xpc_connection_t connection, xpc_object_t message,
                                                 dispatch_queue_t queue, xpc_handler_t handler) {
    conn *c = conn_of(connection);
    reply *r = calloc(1, sizeof(*r));
    r->handler = Block_copy(handler);
    r->keep = xpc_retain(connection);
    r->queue = queue ? queue : c->queue;
    dispatch_retain(r->queue);
    send_message(c, message, r);
}
DARWIN_SHIM(xpc_connection_send_message_with_reply)

xpc_object_t shim_xpc_connection_send_message_with_reply_sync(xpc_connection_t connection, xpc_object_t message) {
    conn *c = conn_of(connection);
    reply *r = calloc(1, sizeof(*r));
    r->waiter = dispatch_semaphore_create(0);
    send_message(c, message, r);
    dispatch_semaphore_wait(r->waiter, DISPATCH_TIME_FOREVER);
    xpc_object_t result = r->result;
    dispatch_release(r->waiter);
    free(r);
    return result;
}
DARWIN_SHIM(xpc_connection_send_message_with_reply_sync)

void shim_xpc_connection_cancel(xpc_connection_t connection) {
    conn *c = conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    c->cancelled = true;
    end_locked(c, "Connection cancelled");
    pthread_mutex_unlock(&darwin_locks.xpc);
}
DARWIN_SHIM(xpc_connection_cancel)

const char *shim_xpc_connection_get_name(xpc_connection_t connection) {
    return conn_of(connection)->name;
}
DARWIN_SHIM(xpc_connection_get_name)

static identity remote_of(xpc_connection_t connection) {
    conn *c = conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    identity remote = c->has_remote ? c->remote : (identity){.euid = (uid_t)-1, .egid = (gid_t)-1};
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

void shim_xpc_connection_set_context(xpc_connection_t connection, void *context) {
    conn_of(connection)->context = context;
}
DARWIN_SHIM(xpc_connection_set_context)

void *shim_xpc_connection_get_context(xpc_connection_t connection) {
    return conn_of(connection)->context;
}
DARWIN_SHIM(xpc_connection_get_context)

void shim_xpc_connection_set_finalizer_f(xpc_connection_t connection, xpc_finalizer_t finalizer) {
    conn_of(connection)->finalizer = finalizer;
}
DARWIN_SHIM(xpc_connection_set_finalizer_f)

char *shim_xpc_connection_copy_invalidation_reason(xpc_connection_t connection) {
    conn *c = conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    char *reason = c->invalidation == nullptr ? nullptr : strdup(c->invalidation);
    pthread_mutex_unlock(&darwin_locks.xpc);
    return reason;
}
DARWIN_SHIM(xpc_connection_copy_invalidation_reason)

void shim_xpc_connection_set_target_uid(xpc_connection_t connection, uid_t uid) {
    conn *c = inactive_conn(connection, "Attempt to set target UID on an activated connection.");
    c->uid = uid;
}
DARWIN_SHIM(xpc_connection_set_target_uid)
DARWIN_SHIM_AS(xpc_connection_set_target_user_session_uid, shim_xpc_connection_set_target_uid)

void shim_xpc_connection_set_privileged(xpc_connection_t connection) {
    conn *c = inactive_conn(connection, "Attempt to set privileged flag on an activated connection.");
    c->privileged = true;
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
    conn *c = conn_of(connection);
    if (c->role != ROLE_PEER) {
        client_bug("Peer instance can only be queried on a peer connection.");
    }
    pthread_mutex_lock(&darwin_locks.xpc);
    bool present = c->has_instance;
    if (present) {
        uuid_copy(out, c->instance);
    }
    pthread_mutex_unlock(&darwin_locks.xpc);
    return present;
}
DARWIN_SHIM(xpc_connection_get_peer_instance)

void shim_xpc_connection_set_instance_binpref(xpc_connection_t connection, cpu_type_t cpu) {
    (void)cpu;
    (void)inactive_conn(connection, "Attempt to set instance binpref on an activated connection.");
}
DARWIN_SHIM(xpc_connection_set_instance_binpref)

void shim_xpc_connection_set_qos_class_floor(xpc_connection_t connection, qos_class_t qos, int relative_priority) {
    dispatch_set_qos_class_floor(conn_of(connection)->queue, qos, relative_priority);
}
DARWIN_SHIM(xpc_connection_set_qos_class_floor)

void shim_xpc_connection_set_qos_class_fallback(xpc_connection_t connection, qos_class_t qos) {
    dispatch_set_qos_class_fallback(conn_of(connection)->queue, qos);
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
    xpc_object_t copy = info ? shim_xpc_copy(info) : nullptr;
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
    activate(c);
    return endpoint_create(c);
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
    conn *c = conn_create(ROLE_LISTENER, name, nullptr);
    c->function = (connection_handler)handler;
    activate(c);
    dispatch_main();
}
DARWIN_SHIM(xpc_main)

xpc_object_t shim_xpc_dictionary_create_reply(xpc_object_t original) {
    message_info *info = attached(original, ATTACH_MESSAGE);
    pthread_mutex_lock(&darwin_locks.xpc);
    uint64_t request = info ? info->request : 0;
    if (request) {
        info->request = 0;
    }
    pthread_mutex_unlock(&darwin_locks.xpc);
    if (!request) {
        return nullptr;
    }
    xpc_object_t dictionary = xpc_dictionary_create(nullptr, nullptr, 0);
    message_info *answer = calloc(1, sizeof(*answer));
    answer->connection = xpc_retain(info->connection);
    answer->answers = request;
    attach(dictionary, ATTACH_MESSAGE, answer, message_info_release);
    return dictionary;
}
DARWIN_SHIM(xpc_dictionary_create_reply)

xpc_connection_t shim_xpc_dictionary_get_remote_connection(xpc_object_t dictionary) {
    message_info *info = attached(dictionary, ATTACH_MESSAGE);
    return info == nullptr ? nullptr : info->connection;
}
DARWIN_SHIM(xpc_dictionary_get_remote_connection)

bool shim_xpc_dictionary_expects_reply(xpc_object_t dictionary) {
    message_info *info = attached(dictionary, ATTACH_MESSAGE);
    pthread_mutex_lock(&darwin_locks.xpc);
    bool expects = info != nullptr && info->request != 0;
    pthread_mutex_unlock(&darwin_locks.xpc);
    return expects;
}
DARWIN_SHIM(xpc_dictionary_expects_reply)

void shim_xpc_dictionary_get_audit_token(xpc_object_t dictionary, audit_token_t *token) {
    message_info *info = attached(dictionary, ATTACH_MESSAGE);
    identity remote = info == nullptr ? (identity){} : remote_of(info->connection);
    audit_token_fill(&remote, token);
}
DARWIN_SHIM(xpc_dictionary_get_audit_token)

static xpc_connection_t connection_from(xpc_object_t value) {
    if (value == nullptr) {
        return nullptr;
    }
    if (xpc_get_type(value) == XPC_TYPE_CONNECTION) {
        return xpc_retain(value);
    }
    if (xpc_get_type(value) != XPC_TYPE_ENDPOINT) {
        return nullptr;
    }
    return shim_xpc_connection_create_from_endpoint(value);
}

void shim_xpc_dictionary_set_connection(xpc_object_t dictionary, const char *key, xpc_connection_t connection) {
    xpc_object_t value = endpoint_create(conn_of(connection));
    if (!value) {
        client_bug("Connection has no transferable endpoint.");
    }
    xpc_dictionary_set_value(dictionary, key, value);
    xpc_release(value);
}
DARWIN_SHIM(xpc_dictionary_set_connection)

xpc_connection_t shim_xpc_dictionary_create_connection(xpc_object_t dictionary, const char *key) {
    return connection_from(xpc_dictionary_get_value(dictionary, key));
}
DARWIN_SHIM(xpc_dictionary_create_connection)

void shim_xpc_array_set_connection(xpc_object_t array, size_t index, xpc_connection_t connection) {
    xpc_object_t value = endpoint_create(conn_of(connection));
    if (!value) {
        client_bug("Connection has no transferable endpoint.");
    }
    xpc_array_set_value(array, index, value);
    xpc_release(value);
}
DARWIN_SHIM(xpc_array_set_connection)

xpc_connection_t shim_xpc_array_create_connection(xpc_object_t array, size_t index) {
    return connection_from(xpc_array_get_value(array, index));
}
DARWIN_SHIM(xpc_array_create_connection)

static xpc_object_t shim_xpc_copy(xpc_object_t object) {
    xpc_type_t type = xpc_get_type(object);
    if (type == XPC_TYPE_CONNECTION) {
        return nullptr;
    }
    if (type == XPC_TYPE_ENDPOINT) {
        const char *path = attached(object, ATTACH_ENDPOINT);
        return path ? darwin_xpc_endpoint(path) : xpc_retain(object);
    }
    if (type == XPC_TYPE_DICTIONARY) {
        xpc_object_t copy = xpc_dictionary_create(nullptr, nullptr, 0);
        xpc_dictionary_apply(object, ^bool(const char *key, xpc_object_t value) {
          xpc_object_t element = shim_xpc_copy(value);
          if (element) {
              xpc_dictionary_set_value(copy, key, element);
              xpc_release(element);
          }
          return true;
        });
        return copy;
    }
    if (type == XPC_TYPE_ARRAY) {
        xpc_object_t copy = xpc_array_create(nullptr, 0);
        xpc_array_apply(object, ^bool(size_t index, xpc_object_t value) {
          (void)index;
          xpc_object_t element = shim_xpc_copy(value);
          if (element) {
              xpc_array_append_value(copy, element);
              xpc_release(element);
          }
          return true;
        });
        return copy;
    }
    return xpc_copy(object);
}
DARWIN_SHIM(xpc_copy)

char *shim_xpc_copy_description(xpc_object_t object) {
    conn *c = xpc_get_type(object) == XPC_TYPE_CONNECTION ? attached(object, ATTACH_CONNECTION) : nullptr;
    if (c == nullptr) {
        return xpc_copy_description(object);
    }
    pthread_mutex_lock(&darwin_locks.xpc);
    char *description;
    asprintf(&description, "<connection: %p> { name = %s, listener = %s, pid = %d, euid = %d, egid = %d, asid = %d }",
             (void *)object, c->name != nullptr ? c->name : "(anonymous)", c->role == ROLE_LISTENER ? "true" : "false",
             c->has_remote ? c->remote.pid : 0, c->has_remote ? (int)c->remote.euid : -1,
             c->has_remote ? (int)c->remote.egid : -1, c->has_remote ? c->remote.asid : 0);
    pthread_mutex_unlock(&darwin_locks.xpc);
    return description;
}
DARWIN_SHIM(xpc_copy_description)
