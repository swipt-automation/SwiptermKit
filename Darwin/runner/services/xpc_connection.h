#pragma once

#include <bsm/audit.h>
#include <dispatch/dispatch.h>
#include <objc/objc.h>
#include <uuid/uuid.h>
#include <xpc/xpc.h>

enum : uint64_t {
    DARWIN_MACH_SERVICE_LISTENER = 1 << 0,
    DARWIN_MACH_SERVICE_PRIVILEGED = 1 << 1,
};

typedef struct {
    pid_t pid;
    uint64_t serial;
    uid_t euid;
    uid_t ruid;
    uid_t auid;
    gid_t egid;
    gid_t rgid;
    au_asid_t asid;
} darwin_conn_identity;

#define DARWIN_CONN_UNKNOWN ((darwin_conn_identity){.euid = (uid_t) - 1, .egid = (gid_t) - 1})

typedef enum {
    DARWIN_CONN_CLIENT,
    DARWIN_CONN_LISTENER,
    DARWIN_CONN_PEER,
} darwin_conn_role;

typedef struct {
    _Atomic unsigned refs;
    darwin_conn_role role;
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

    dispatch_queue_t send_queue;
    dispatch_queue_t target;
    qos_class_t qos_floor, qos_fallback;
    int qos_floor_priority;
    dispatch_queue_t queue;
    xpc_handler_t handler;
    void *context;
    xpc_finalizer_t finalizer;
    xpc_object_t job;
    xpc_connection_t service;
    id client;
    const char *invalidation;
    darwin_conn_identity remote;
} darwin_conn;

darwin_conn *darwin_conn_of(xpc_connection_t object);
// Applies the target queue and the QoS classes of a client to its queue.
void darwin_conn_retarget(darwin_conn *c);
darwin_conn *darwin_conn_inactive(xpc_connection_t connection, const char *message);
[[noreturn]] void darwin_conn_bug(const char *message);
darwin_conn_identity darwin_conn_identify(pid_t pid);
darwin_conn_identity darwin_conn_identify_host(pid_t host_pid);

xpc_connection_t shim_xpc_connection_create_listener(const char *name, dispatch_queue_t queue);
void shim_xpc_connection_activate(xpc_connection_t connection);
