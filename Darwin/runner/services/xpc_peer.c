#include "runner/services/xpc_connection.h"

#include "runner/loader/macho.h"
#include "runner/process/credentials.h"
#include "runner/process/entitlements.h"
#include "runner/process/process.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/hold.h"
#include "shared/namespace.h"
#include "shared/plist.h"
#include "shared/program.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern void xpc_connection_get_audit_token(xpc_connection_t, audit_token_t *);
extern xpc_object_t xpc_connection_copy_entitlement_value(xpc_connection_t, const char *) XPC_RETURNS_RETAINED;
extern pid_t native_pid(xpc_connection_t) __asm__("_xpc_connection_get_pid");
extern void native_token(xpc_object_t, audit_token_t *) __asm__("_xpc_dictionary_get_audit_token");

static darwin_conn_identity identity_from_slot(pid_t pid, const darwin_slot *slot, const darwin_cred *cred) {
    pid_t session = getsid(pid);
    return (darwin_conn_identity){
        .pid = pid,
        .serial = slot->unique_id,
        .euid = cred->uid,
        .ruid = cred->ruid,
        .auid = cred->auid,
        .egid = cred->groups[0],
        .rgid = cred->rgid,
        .asid = session > 0 ? session : 0,
    };
}

darwin_conn_identity darwin_conn_identify(pid_t pid) {
    darwin_cred cred;
    const darwin_slot *slot = darwin_peer_slot(pid, &cred);
    if (slot == nullptr) {
        darwin_conn_identity unknown = DARWIN_CONN_UNKNOWN;
        unknown.pid = pid > 0 ? pid : 0;
        return unknown;
    }
    return identity_from_slot(pid, slot, &cred);
}

darwin_conn_identity darwin_conn_identify_host(pid_t host_pid) {
    if (!darwin_registry_virtual) {
        return darwin_conn_identify(host_pid);
    }
    if (host_pid > 0) {
        for (size_t i = 0; i < DARWIN_SLOT_COUNT; ++i) {
            const darwin_slot *slot = &darwin_runtime.registry->slots[i];
            pid_t pid = slot->pid;
            if (pid > 0 && slot->unique_id == (uint64_t)host_pid) {
                darwin_cred cred;
                if (darwin_slot_cred(slot, pid, &cred) && slot->unique_id == (uint64_t)host_pid) {
                    return identity_from_slot(pid, slot, &cred);
                }
            }
        }
    }
    darwin_conn_identity unknown = DARWIN_CONN_UNKNOWN;
    unknown.pid = host_pid > 0 ? host_pid : 0;
    return unknown;
}

static int remote_program(const darwin_conn_identity *remote, darwin_program *program) {
    const darwin_slot *slot = darwin_member(darwin_runtime.registry, remote->pid);
    return slot != nullptr && slot->unique_id == remote->serial ? darwin_program_read(&darwin_runtime, slot, program)
                                                                : ESRCH;
}

static darwin_conn_identity conn_remote(xpc_connection_t connection, darwin_conn *c) {
    if (c->role == DARWIN_CONN_LISTENER) {
        return c->remote;
    }
    if (!c->send_queue) {
        return darwin_conn_identify_host(native_pid(connection));
    }
    darwin_mutex_lock(&darwin_locks.xpc);
    darwin_conn_identity remote = c->remote;
    if (c->host && c->service && native_pid(c->service) > 0) {
        audit_token_t token = {};
        xpc_connection_get_audit_token(c->service, &token);
        remote = (darwin_conn_identity){
            .auid = token.val[0],
            .euid = token.val[1],
            .egid = token.val[2],
            .ruid = token.val[3],
            .rgid = token.val[4],
            .pid = (pid_t)token.val[5],
            .asid = (au_asid_t)token.val[6],
            .serial = token.val[7],
        };
    }
    darwin_mutex_unlock(&darwin_locks.xpc);
    return remote;
}

static darwin_conn_identity remote_of(xpc_connection_t connection) {
    return conn_remote(connection, darwin_conn_of(connection));
}

static uid_t shim_xpc_connection_get_euid(xpc_connection_t connection) {
    return remote_of(connection).euid;
}
DARWIN_SHIM(xpc_connection_get_euid)

static gid_t shim_xpc_connection_get_egid(xpc_connection_t connection) {
    return remote_of(connection).egid;
}
DARWIN_SHIM(xpc_connection_get_egid)

static pid_t shim_xpc_connection_get_pid(xpc_connection_t connection) {
    return remote_of(connection).pid;
}
DARWIN_SHIM(xpc_connection_get_pid)

static au_asid_t shim_xpc_connection_get_asid(xpc_connection_t connection) {
    return remote_of(connection).asid;
}
DARWIN_SHIM(xpc_connection_get_asid)

static void audit_token_fill(const darwin_conn_identity *remote, audit_token_t *token) {
    *token = (audit_token_t){.val = {remote->auid, remote->euid, remote->egid, remote->ruid, remote->rgid,
                                     (unsigned)remote->pid, (unsigned)remote->asid, (unsigned)remote->serial}};
}

static void shim_xpc_connection_get_audit_token(xpc_connection_t connection, audit_token_t *token) {
    darwin_conn_identity remote = remote_of(connection);
    audit_token_fill(&remote, token);
}
DARWIN_SHIM(xpc_connection_get_audit_token)

static xpc_object_t shim_xpc_connection_copy_entitlement_value(xpc_connection_t connection, const char *entitlement) {
    darwin_conn_identity remote = remote_of(connection);
    const darwin_slot *slot = darwin_member(darwin_runtime.registry, remote.pid);
    if (slot == nullptr || slot->unique_id != remote.serial) {
        return nullptr;
    }
    xpc_object_t entitlements = darwin_entitlements(remote.pid);
    if (entitlements == nullptr) {
        return nullptr;
    }
    xpc_object_t value = xpc_dictionary_get_value(entitlements, entitlement);
    if (value != nullptr) {
        xpc_retain(value);
    }
    xpc_release(entitlements);
    return value;
}
DARWIN_SHIM(xpc_connection_copy_entitlement_value)

static bool identified(pid_t pid, bool team, const char *expected) {
    char blob[8 + PATH_MAX];
    return darwin_identifier_blob(pid, team, blob, sizeof(blob)) == 0 && strcmp(blob + 8, expected) == 0;
}

static bool same_team(pid_t pid) {
    char blob[8 + PATH_MAX];
    return darwin_identifier_blob(0, true, blob, sizeof(blob)) == 0 && identified(pid, true, blob + 8);
}

void darwin_conn_require(darwin_conn *c, xpc_object_t requirement) {
    darwin_mutex_lock(&darwin_locks.xpc);
    xpc_object_t previous = c->requirement;
    c->requirement = requirement;
    c->drops = false;
    darwin_mutex_unlock(&darwin_locks.xpc);
    if (previous) {
        xpc_release(previous);
    }
}

bool darwin_conn_accepts(xpc_connection_t connection, darwin_conn *c) {
    if (!c->requirement) {
        return true;
    }
    int saved = errno;
    const char *entitlement = xpc_dictionary_get_string(c->requirement, "entitlement");
    const char *identifier = xpc_dictionary_get_string(c->requirement, "identifier");
    bool platform = xpc_dictionary_get_bool(c->requirement, "platform");
    darwin_mutex_lock(&darwin_locks.xpc);
    xpc_connection_t host = c->host && c->service ? xpc_retain(c->service) : nullptr;
    darwin_mutex_unlock(&darwin_locks.xpc);
    darwin_conn_identity remote = conn_remote(connection, c);
    const darwin_slot *slot = darwin_member(darwin_runtime.registry, remote.pid);
    bool member = slot && slot->unique_id == remote.serial, accepted;
    if (entitlement) {
        xpc_object_t expected = xpc_dictionary_get_value(c->requirement, "value"), value = nullptr;
        if (host) {
            value = xpc_connection_copy_entitlement_value(host, entitlement);
        } else if (member) {
            xpc_object_t entitlements = darwin_entitlements(remote.pid);
            value = entitlements ? xpc_dictionary_get_value(entitlements, entitlement) : nullptr;
            if (value) {
                xpc_retain(value);
            }
            if (entitlements) {
                xpc_release(entitlements);
            }
        }
        accepted = value && (!expected || xpc_equal(value, expected));
        if (value) {
            xpc_release(value);
        }
    } else if (host) {
        // The services of iOS are all signed by Apple.
        accepted = platform;
    } else {
        accepted = member && (platform ? darwin_platform_program(remote.pid) : same_team(remote.pid)) &&
                   (!identifier || identified(remote.pid, false, identifier));
    }
    if (host) {
        xpc_release(host);
    }
    errno = saved;
    return accepted;
}

static void shim_xpc_dictionary_get_audit_token(xpc_object_t dictionary, audit_token_t *token) {
    native_token(dictionary, token);
    if (!token->val[5]) {
        return;
    }
    darwin_conn_identity remote = darwin_conn_identify_host((pid_t)token->val[5]);
    if (remote.serial) {
        audit_token_fill(&remote, token);
    }
}
DARWIN_SHIM(xpc_dictionary_get_audit_token)

static void shim_xpc_connection_kill(xpc_connection_t connection, int signal) {
    pid_t pid = remote_of(connection).pid;
    if (pid > 0) {
        shim_kill(pid, signal);
    }
}
DARWIN_SHIM(xpc_connection_kill)

static char *shim_xpc_connection_copy_bundle_id(xpc_connection_t connection) {
    darwin_conn_identity remote = remote_of(connection);
    darwin_program program;
    if (remote_program(&remote, &program) != 0) {
        return nullptr;
    }
    char *bundle_id = nullptr;
    const char *contents = strstr(program.path, "/Contents/MacOS/");
    char path[DARWIN_PATH_MAX];
    if (contents != nullptr && snprintf(path, sizeof(path), "%.*s/Contents/Info.plist", (int)(contents - program.path),
                                        program.path) < (int)sizeof(path)) {
        DARWIN_NODE(node);
        xpc_object_t info =
            darwin_namespace_resolve(&darwin_runtime, path, true, &node) ? darwin_plist_load(&node) : nullptr;
        const char *identifier = info != nullptr ? xpc_dictionary_get_string(info, "CFBundleIdentifier") : nullptr;
        if (identifier != nullptr) {
            bundle_id = strdup(identifier);
        }
        if (info != nullptr) {
            xpc_release(info);
        }
    }
    darwin_program_free(&program);
    return bundle_id;
}
DARWIN_SHIM(xpc_connection_copy_bundle_id)

static char *shim_xpc_copy_description(xpc_object_t object) {
    if (xpc_get_type(object) != XPC_TYPE_CONNECTION) {
        return xpc_copy_description(object);
    }
    darwin_conn *c = darwin_conn_of(object);
    darwin_conn_identity remote = remote_of(object);
    char *description;
    asprintf(&description, "<connection: %p> { name = %s, listener = %s, pid = %d, euid = %d, egid = %d, asid = %d }",
             (void *)object, c->name ?: "(anonymous)", c->role == DARWIN_CONN_LISTENER ? "true" : "false", remote.pid,
             (int)remote.euid, (int)remote.egid, remote.asid);
    return description;
}
DARWIN_SHIM(xpc_copy_description)
