#include "runner/services/xpc_connection.h"

#include "runner/runtime.h"
#include "runner/shim.h"

#include <errno.h>
#include <mach/machine.h>
#include <pthread.h>
#include <stdlib.h>

extern void native_qos_floor(xpc_connection_t, qos_class_t, int) __asm__("_xpc_connection_set_qos_class_floor");
extern void native_qos_fallback(xpc_connection_t, qos_class_t) __asm__("_xpc_connection_set_qos_class_fallback");

static void shim_xpc_connection_set_target_uid(xpc_connection_t connection, uid_t uid) {
    darwin_conn *c = darwin_conn_inactive(connection, "Attempt to set target UID on an activated connection.");
    c->target_uid = true;
    c->uid = uid;
}
DARWIN_SHIM(xpc_connection_set_target_uid)
DARWIN_SHIM_AS(xpc_connection_set_target_user_session_uid, shim_xpc_connection_set_target_uid)

static void shim_xpc_connection_set_privileged(xpc_connection_t connection) {
    darwin_conn *c = darwin_conn_inactive(connection, "Attempt to set privileged flag on an activated connection.");
    c->flags |= DARWIN_MACH_SERVICE_PRIVILEGED;
}
DARWIN_SHIM(xpc_connection_set_privileged)

static void shim_xpc_connection_set_legacy(xpc_connection_t connection) {
    (void)darwin_conn_inactive(connection, "Attempt to set legacy flag on an activated connection.");
}
DARWIN_SHIM(xpc_connection_set_legacy)

static void shim_xpc_connection_set_non_launching(xpc_connection_t connection, bool non_launching) {
    darwin_conn *c = darwin_conn_inactive(connection, "Attempt to set non-launching flag on an activated connection.");
    c->non_launching = non_launching;
}
DARWIN_SHIM(xpc_connection_set_non_launching)

static void shim_xpc_connection_set_instance(xpc_connection_t connection, const uuid_t instance) {
    darwin_conn *c = darwin_conn_inactive(connection, "Attempt to set instance on an activated connection.");
    if (c->role == DARWIN_CONN_LISTENER) {
        darwin_conn_bug("Cannot set instance on a listener connection.");
    }
    pthread_mutex_lock(&darwin_locks.xpc);
    uuid_copy(c->instance, instance);
    c->has_instance = true;
    pthread_mutex_unlock(&darwin_locks.xpc);
}
DARWIN_SHIM(xpc_connection_set_instance)
DARWIN_SHIM_AS(xpc_connection_set_oneshot_instance, shim_xpc_connection_set_instance)

static void shim_xpc_connection_get_instance(xpc_connection_t connection, uuid_t out) {
    darwin_conn *c = darwin_conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    uuid_copy(out, c->instance);
    pthread_mutex_unlock(&darwin_locks.xpc);
}
DARWIN_SHIM(xpc_connection_get_instance)

static bool shim_xpc_connection_get_peer_instance(xpc_connection_t connection, uuid_t out) {
    if (darwin_conn_of(connection)->role != DARWIN_CONN_PEER) {
        darwin_conn_bug("Peer instance can only be queried on a peer connection.");
    }
    const char *instance = getenv("XPC_SERVICE_INSTANCE");
    return instance && uuid_parse(instance, out) == 0;
}
DARWIN_SHIM(xpc_connection_get_peer_instance)

static void shim_xpc_connection_set_instance_binpref(xpc_connection_t connection, cpu_type_t cpu) {
    (void)cpu;
    (void)darwin_conn_inactive(connection, "Attempt to set instance binpref on an activated connection.");
}
DARWIN_SHIM(xpc_connection_set_instance_binpref)

static void shim_xpc_connection_set_qos_class_floor(xpc_connection_t connection, qos_class_t qos,
                                                    int relative_priority) {
    darwin_conn *c = darwin_conn_inactive(connection, "Attempt to set QoS class floor on an activated connection.");
    if (c->send_queue) {
        c->qos_floor = qos;
        c->qos_floor_priority = relative_priority;
        darwin_conn_retarget(c);
    } else {
        native_qos_floor(connection, qos, relative_priority);
    }
}
DARWIN_SHIM(xpc_connection_set_qos_class_floor)

static void shim_xpc_connection_set_qos_class_fallback(xpc_connection_t connection, qos_class_t qos) {
    darwin_conn *c = darwin_conn_inactive(connection, "Attempt to set QoS class fallback on an activated connection.");
    if (c->send_queue) {
        c->qos_fallback = qos;
        darwin_conn_retarget(c);
    } else {
        native_qos_fallback(connection, qos);
    }
}
DARWIN_SHIM(xpc_connection_set_qos_class_fallback)

static bool shim_xpc_connection_is_extension(xpc_connection_t connection) {
    (void)darwin_conn_of(connection);
    return false;
}
DARWIN_SHIM(xpc_connection_is_extension)

static void shim_xpc_connection_enable_termination_imminent_event(xpc_connection_t connection) {
    (void)darwin_conn_inactive(connection, "Attempt to modify an activated connection.");
}
DARWIN_SHIM(xpc_connection_enable_termination_imminent_event)
DARWIN_SHIM_AS(xpc_connection_enable_sim2host_4sim, shim_xpc_connection_enable_termination_imminent_event)

static void shim___xpc_connection_set_logging(xpc_connection_t connection, bool enabled) {
    (void)darwin_conn_of(connection);
    (void)enabled;
}
DARWIN_SHIM(__xpc_connection_set_logging)

static int shim_xpc_connection_set_peer_code_signing_requirement(xpc_connection_t connection, const char *requirement) {
    if (!requirement || !*requirement) {
        return EINVAL;
    }
    (void)connection;
    return 0;
}
DARWIN_SHIM(xpc_connection_set_peer_code_signing_requirement)

static int require_entitlement(xpc_connection_t connection, const char *entitlement, xpc_object_t value) {
    if (!entitlement || !*entitlement) {
        return EINVAL;
    }
    xpc_object_t requirement = xpc_dictionary_create(nullptr, nullptr, 0);
    xpc_dictionary_set_string(requirement, "entitlement", entitlement);
    if (value) {
        xpc_dictionary_set_value(requirement, "value", value);
    }
    darwin_conn_require(darwin_conn_of(connection), requirement);
    return 0;
}

static int shim_xpc_connection_set_peer_entitlement_exists_requirement(xpc_connection_t connection,
                                                                       const char *entitlement) {
    return require_entitlement(connection, entitlement, nullptr);
}
DARWIN_SHIM(xpc_connection_set_peer_entitlement_exists_requirement)

static int shim_xpc_connection_set_peer_entitlement_matches_value_requirement(xpc_connection_t connection,
                                                                              const char *entitlement,
                                                                              xpc_object_t value) {
    xpc_type_t type = value ? xpc_get_type(value) : nullptr;
    if (type != XPC_TYPE_BOOL && type != XPC_TYPE_STRING && type != XPC_TYPE_INT64) {
        return EINVAL;
    }
    return require_entitlement(connection, entitlement, value);
}
DARWIN_SHIM(xpc_connection_set_peer_entitlement_matches_value_requirement)

static int require_identity(xpc_connection_t connection, const char *identifier, bool platform) {
    if (identifier && !*identifier) {
        return EINVAL;
    }
    xpc_object_t requirement = xpc_dictionary_create(nullptr, nullptr, 0);
    xpc_dictionary_set_bool(requirement, "platform", platform);
    if (identifier) {
        xpc_dictionary_set_string(requirement, "identifier", identifier);
    }
    darwin_conn_require(darwin_conn_of(connection), requirement);
    return 0;
}

static int shim_xpc_connection_set_peer_team_identity_requirement(xpc_connection_t connection, const char *identifier) {
    return require_identity(connection, identifier, false);
}
DARWIN_SHIM(xpc_connection_set_peer_team_identity_requirement)

static int shim_xpc_connection_set_peer_platform_identity_requirement(xpc_connection_t connection,
                                                                      const char *identifier) {
    return require_identity(connection, identifier, true);
}
DARWIN_SHIM(xpc_connection_set_peer_platform_identity_requirement)

static int shim_xpc_connection_set_peer_lightweight_code_requirement(xpc_connection_t connection, xpc_object_t lwcr) {
    if (!lwcr || xpc_get_type(lwcr) != XPC_TYPE_DICTIONARY) {
        return EINVAL;
    }
    (void)connection;
    return 0;
}
DARWIN_SHIM(xpc_connection_set_peer_lightweight_code_requirement)

static void shim_xpc_connection_set_peer_requirement(xpc_connection_t connection, void *requirement) {
    (void)requirement;
    (void)connection;
}
DARWIN_SHIM(xpc_connection_set_peer_requirement)

static void shim_xpc_connection_set_bs_type(xpc_connection_t connection, uint32_t type) {
    darwin_conn *c = darwin_conn_inactive(connection, "Attempt to set BS type on an activated connection.");
    pthread_mutex_lock(&darwin_locks.xpc);
    c->bs_type = (uint8_t)(type & 3);
    pthread_mutex_unlock(&darwin_locks.xpc);
}
DARWIN_SHIM(xpc_connection_set_bs_type)

static uint32_t shim_xpc_connection_get_bs_type(xpc_connection_t connection) {
    darwin_conn *c = darwin_conn_of(connection);
    pthread_mutex_lock(&darwin_locks.xpc);
    uint32_t type = c->bs_type;
    pthread_mutex_unlock(&darwin_locks.xpc);
    return type;
}
DARWIN_SHIM(xpc_connection_get_bs_type)

static bool shim_xpc_connection_set_bs_checkin_info(xpc_connection_t connection, xpc_object_t info) {
    darwin_conn *c = darwin_conn_inactive(connection, "Attempt to set BS checkin info on an activated connection.");
    if (c->role != DARWIN_CONN_CLIENT) {
        darwin_conn_bug("BS checkin info can only be set on a client connection.");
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

static xpc_object_t shim_xpc_connection_consume_bs_checkin_info(xpc_connection_t connection) {
    darwin_conn *c = darwin_conn_inactive(connection, "Attempt to consume BS checkin info on an activated connection.");
    if (c->role == DARWIN_CONN_LISTENER) {
        darwin_conn_bug("BS checkin info cannot be consumed on a listener connection.");
    }
    pthread_mutex_lock(&darwin_locks.xpc);
    xpc_object_t info = c->bs_checkin;
    c->bs_checkin = nullptr;
    pthread_mutex_unlock(&darwin_locks.xpc);
    return info;
}
DARWIN_SHIM(xpc_connection_consume_bs_checkin_info)

static xpc_endpoint_t shim_xpc_connection_bs_seal_listener(xpc_connection_t connection) {
    darwin_conn *c = darwin_conn_of(connection);
    if (c->role != DARWIN_CONN_LISTENER) {
        darwin_conn_bug("Only listener connections can be sealed.");
    }
    shim_xpc_connection_activate(connection);
    return xpc_endpoint_create(connection);
}
DARWIN_SHIM(xpc_connection_bs_seal_listener)

static void shim_xpc_connection_set_bootstrap(xpc_connection_t connection, xpc_object_t bootstrap) {
    (void)darwin_conn_of(connection);
    (void)bootstrap;
}
DARWIN_SHIM(xpc_connection_set_bootstrap)

static void shim_xpc_connection_set_event_channel(xpc_connection_t connection, const char *channel) {
    darwin_conn *c = darwin_conn_of(connection);
    if (c->role == DARWIN_CONN_PEER) {
        darwin_conn_bug("Cannot set event channel on a peer connection.");
    }
    (void)channel;
}
DARWIN_SHIM(xpc_connection_set_event_channel)

static void shim_xpc_connection_set_distorter(xpc_connection_t connection, void *distorter) {
    (void)darwin_conn_of(connection);
    (void)distorter;
}
DARWIN_SHIM(xpc_connection_set_distorter)

static uint64_t shim_xpc_connection_get_filter_policy_id_4test(xpc_connection_t connection) {
    darwin_conn *c = darwin_conn_of(connection);
    if (c->role != DARWIN_CONN_PEER) {
        darwin_conn_bug("Filter policy ID can only be queried on a peer connection.");
    }
    return 0;
}
DARWIN_SHIM(xpc_connection_get_filter_policy_id_4test)

static mach_port_t shim__xpc_connection_get_recvp_4test(xpc_connection_t connection) {
    (void)darwin_conn_of(connection);
    return MACH_PORT_NULL;
}
DARWIN_SHIM(_xpc_connection_get_recvp_4test)

static xpc_connection_t shim__xpc_connection_get_parent_4test(xpc_connection_t connection) {
    (void)darwin_conn_of(connection);
    return nullptr;
}
DARWIN_SHIM(_xpc_connection_get_parent_4test)

static bool shim_container_xpc_connection_is_shared(xpc_connection_t connection) {
    (void)darwin_conn_of(connection);
    return false;
}
DARWIN_SHIM(container_xpc_connection_is_shared)
