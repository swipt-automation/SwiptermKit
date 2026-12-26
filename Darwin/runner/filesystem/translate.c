#include "runner/filesystem/resolve.h"

#include "runner/filesystem/root.h"
#include "runner/loader/host.h"
#include "runner/runtime.h"
#include "runner/shim.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static bool resolve_path(const char *path, bool follow, darwin_node *node) {
    return darwin_node_resolve(&darwin_runtime, nullptr, darwin_root(), AT_FDCWD, path,
                               follow ? LOOKUP_FOLLOW : LOOKUP_NOFOLLOW, node);
}

bool darwin_path_to_guest(const char *host, char guest[DARWIN_PATH_MAX]) {
    if (host[0] == '/' && darwin_guest_path_from_host(&darwin_runtime, host, guest)) {
        darwin_root_strip(guest);
        return true;
    }
    strlcpy(guest, host, DARWIN_PATH_MAX);
    return false;
}

// Whether `path` is a file of a host framework that the guest uses, which the container does not have.
static bool host_resource(const char *path) {
    static const char extension[] = ".framework/";
    const char *end = strstr(path, extension);
    if (end == nullptr) {
        return false;
    }
    const char *name = end;
    while (name > path && name[-1] != '/') {
        --name;
    }
    char executable[DARWIN_PATH_MAX];
    int directory = (int)(end + strlen(extension) - path);
    int length = snprintf(executable, sizeof(executable), "%.*s%.*s", directory, path, (int)(end - name), name);
    return length < (int)sizeof(executable) && darwin_host_library_is_mapped(executable) && access(path, F_OK) == 0;
}

static bool path_to_host(const char *path, char host[PATH_MAX], bool follow) {
    DARWIN_NODE(node);
    bool resolved = resolve_path(path, follow, &node);
    int error = resolved ? 0 : errno;
    if ((resolved ? !node.exists : error == ENOENT) && host_resource(path)) {
        return strlcpy(host, path, PATH_MAX) < PATH_MAX;
    }
    errno = error;
    if (resolved) {
        return darwin_node_host_path(&node, host) == 0;
    }
    if (errno != ENOENT) {
        return false;
    }
    // Host code that tail-calls a routed method passes a host path with the return address of the guest.
    char guest[DARWIN_PATH_MAX];
    if (darwin_path_to_guest(path, guest) && strcmp(guest, path) != 0) {
        return path_to_host(guest, host, follow);
    }
    char prefix[DARWIN_PATH_MAX];
    if (strlcpy(prefix, path, sizeof(prefix)) >= sizeof(prefix)) {
        errno = ENAMETOOLONG;
        return false;
    }
    size_t end = strlen(prefix);
    while (end > 1 && prefix[end - 1] == '/') {
        prefix[--end] = '\0';
    }
    for (char *slash = strrchr(prefix, '/'); slash != nullptr && slash != prefix; slash = strrchr(prefix, '/')) {
        char *tail = slash;
        while (slash > prefix && slash[-1] == '/') {
            --slash;
        }
        if (slash == prefix) {
            break;
        }
        *slash = '\0';
        if (!resolve_path(prefix, true, &node)) {
            if (errno == ENOENT) {
                continue;
            }
            return false;
        }
        if (node.exists && !S_ISDIR(node.host.st_mode)) {
            errno = ENOTDIR;
            return false;
        }
        char host_parent[PATH_MAX];
        if (darwin_node_host_path(&node, host_parent) != 0) {
            return false;
        }
        size_t suffix = (size_t)(tail + 1 - prefix);
        if (snprintf(host, PATH_MAX, "%s/%.*s", host_parent, (int)(end - suffix), path + suffix) >= PATH_MAX) {
            errno = ENAMETOOLONG;
            return false;
        }
        return true;
    }
    return false;
}

DARWIN_SHIM_AS(swipterm_path_to_host, path_to_host)
DARWIN_SHIM_AS(swipterm_path_to_guest, darwin_path_to_guest)
