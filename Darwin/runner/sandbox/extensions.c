#include "runner/filesystem/nodes.h"
#include "runner/filesystem/resolve.h"
#include "runner/sandbox/sandbox.h"
#include "runner/shim.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <mach/mach_types.h>
#include <stdlib.h>
#include <string.h>

extern int sandbox_query_approval_policy_for_path(const char *, const char *, char **);
extern char *sandbox_extension_issue_file(const char *, const char *, uint32_t);
extern char *sandbox_extension_issue_file_to_process(const char *, const char *, uint32_t, const audit_token_t *);
extern char *sandbox_extension_issue_file_to_process_by_pid(const char *, const char *, uint32_t, pid_t);

static bool extension_path(const char *extension, const char *path, char host[PATH_MAX]) {
    const char *guest = path == nullptr ? nullptr : darwin_host_path_alias(path) ?: path;
    DARWIN_NODE(node);
    if (guest == nullptr || !darwin_node_resolve_at(AT_FDCWD, guest, true, &node) ||
        !darwin_node_translate(&node, "", host)) {
        return false;
    }
    char published[PATH_MAX];
    int result = darwin_host_path_publish(extension, host, published);
    if (result < 0) {
        return false;
    }
    if (result > 0) {
        strlcpy(host, published, PATH_MAX);
    }
    return true;
}

static int shim_sandbox_query_approval_policy_for_path(const char *operation, const char *path, char **category) {
    char host[PATH_MAX];
    int saved = errno;
    const char *guest = path == nullptr ? nullptr : darwin_host_path_alias(path) ?: path;
    DARWIN_NODE(node);
    bool resolved = guest != nullptr && darwin_node_resolve_at(AT_FDCWD, guest, true, &node);
    if (resolved && !darwin_node_ops(&node)->host_files) {
        if (category) {
            *category = nullptr;
        }
        bool allowed =
            operation == nullptr || darwin_sandbox_permits(operation, &node, node.exists ? node.host.st_mode : 0);
        errno = saved;
        return allowed ? 0 : 1;
    }
    bool has_host = resolved && darwin_node_host_path(&node, host) == 0;
    errno = saved;
    if (!has_host) {
        // An unresolved path has no approval category. This query leaves errno alone.
        if (category) {
            *category = nullptr;
        }
        return 1;
    }
    return sandbox_query_approval_policy_for_path(operation, host, category);
}
DARWIN_SHIM(sandbox_query_approval_policy_for_path)

static char *shim_sandbox_extension_issue_file(const char *extension, const char *path, uint32_t flags) {
    char host[PATH_MAX];
    if (!extension_path(extension, path, host)) {
        return nullptr;
    }
    return sandbox_extension_issue_file(extension, host, flags);
}
DARWIN_SHIM(sandbox_extension_issue_file)

static char *shim_sandbox_extension_issue_file_to_process(const char *extension, const char *path, uint32_t flags,
                                                          const audit_token_t *process) {
    char host[PATH_MAX];
    if (!extension_path(extension, path, host)) {
        return nullptr;
    }
    return sandbox_extension_issue_file_to_process(extension, host, flags, process);
}
DARWIN_SHIM(sandbox_extension_issue_file_to_process)

static char *shim_sandbox_extension_issue_file_to_process_by_pid(const char *extension, const char *path,
                                                                 uint32_t flags, pid_t pid) {
    char host[PATH_MAX];
    if (!extension_path(extension, path, host)) {
        return nullptr;
    }
    return sandbox_extension_issue_file_to_process_by_pid(extension, host, flags, pid);
}
DARWIN_SHIM(sandbox_extension_issue_file_to_process_by_pid)
