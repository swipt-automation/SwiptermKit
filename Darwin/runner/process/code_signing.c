#include "runner/process/credentials.h"
#include "runner/process/entitlements.h"
#include "runner/process/procinfo.h"
#include "runner/runtime.h"
#include "runner/shim.h"

#include <errno.h>
#include <string.h>
#include <xpc/xpc.h>

extern int csops(pid_t pid, unsigned int operation, void *buffer, size_t size);

static pid_t host_pid(pid_t pid) {
    return pid == 0 ? 0 : darwin_host_pid(darwin_member(darwin_runtime.registry, pid), pid);
}

enum {
    CS_OPS_STATUS = 0,
    CS_OPS_CDHASH = 5,
    CS_OPS_ENTITLEMENTS_BLOB = 7,
    CS_OPS_IDENTITY = 11,
    CS_OPS_TEAMID = 14,
    CS_OPS_DER_ENTITLEMENTS_BLOB = 16,
};

enum : uint32_t {
    CS_INSTALLER = 0x00000008,
    CS_PLATFORM_BINARY = 0x04000000,
};

static int guest_csops_result(pid_t pid, unsigned int operation, void *buffer, int result) {
    if (result != 0 || operation != CS_OPS_STATUS || !buffer) {
        return result;
    }
    int saved = errno;
    uint32_t status;
    memcpy(&status, buffer, sizeof(status));
    if (darwin_platform_program(pid)) {
        status |= CS_PLATFORM_BINARY;
    } else {
        status &= ~CS_PLATFORM_BINARY;
    }
    if ((status & CS_INSTALLER) != 0) {
        xpc_object_t values = darwin_entitlements(pid);
        if (!values || (!xpc_dictionary_get_bool(values, "com.apple.rootless.install") &&
                        !xpc_dictionary_get_bool(values, "com.apple.rootless.install.heritable"))) {
            status &= ~CS_INSTALLER;
        }
        if (values) {
            xpc_release(values);
        }
    }
    memcpy(buffer, &status, sizeof(status));
    errno = saved;
    return result;
}

// Answers what the kernel would tell of the runner instead of the program.
static bool program_query(pid_t pid, unsigned int operation, void *buffer, size_t size, int *result) {
    switch (operation) {
    case CS_OPS_CDHASH:
        *result = darwin_cdhash(pid, buffer, size);
        return true;
    case CS_OPS_ENTITLEMENTS_BLOB:
    case CS_OPS_DER_ENTITLEMENTS_BLOB:
        *result = darwin_entitlements_blob(pid, operation == CS_OPS_DER_ENTITLEMENTS_BLOB, buffer, size);
        return true;
    case CS_OPS_IDENTITY:
    case CS_OPS_TEAMID:
        *result = darwin_identifier_blob(pid, operation == CS_OPS_TEAMID, buffer, size);
        return true;
    default:
        return false;
    }
}

int shim_csops(pid_t pid, unsigned int operation, void *buffer, size_t size) {
    if (pid != 0 && !darwin_member(darwin_runtime.registry, pid)) {
        return shim_fail(ESRCH);
    }
    int result;
    if (program_query(pid, operation, buffer, size, &result)) {
        return result;
    }
    result = csops(host_pid(pid), operation, buffer, size);
    return guest_csops_result(pid, operation, buffer, result);
}
DARWIN_SHIM(csops)

static int shim_csops_audittoken(pid_t pid, unsigned int operation, void *buffer, size_t size, audit_token_t *token) {
    pid_t guest = token ? darwin_token_member(token) : 0;
    if (!token || (pid != 0 && (token->val[5] != (unsigned)pid || !guest))) {
        return shim_fail(ESRCH);
    }
    pid = pid == 0 ? 0 : guest;
    int result;
    if (program_query(pid, operation, buffer, size, &result)) {
        return result;
    }
    result = csops(host_pid(pid), operation, buffer, size);
    return guest_csops_result(pid, operation, buffer, result);
}
DARWIN_SHIM(csops_audittoken)
