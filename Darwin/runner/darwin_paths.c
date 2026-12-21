#include "darwin_internal.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

// MARK: - Translation

static bool path_to_host(const char *path, char host[PATH_MAX], bool follow) {
    DARWIN_NODE(node);
    if (darwin_namespace_resolve(&darwin_runtime, path, follow, &node)) {
        return darwin_node_host_path(&node, host) == 0;
    }
    if (errno != ENOENT) {
        return false;
    }
    // Translates the existing ancestors of a path whose directories are still to be created.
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
        if (!darwin_namespace_resolve(&darwin_runtime, prefix, true, &node)) {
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

bool darwin_path_to_guest(const char *host, char guest[DARWIN_PATH_MAX]) {
    if (host[0] == '/' && darwin_guest_path_from_host(&darwin_runtime, host, guest)) {
        return true;
    }
    strlcpy(guest, host, DARWIN_PATH_MAX);
    return false;
}

// The private interface of the container's libraries that hand guest paths to host libraries: the host path of the
// file that a guest path names (false with errno set when it has none), and the guest path of a host path.
DARWIN_SHIM_AS(swipterm_path_to_host, path_to_host)
DARWIN_SHIM_AS(swipterm_path_to_guest, darwin_path_to_guest)

// MARK: - confstr

size_t shim_confstr(int name, char *buffer, size_t size) {
    char path[DARWIN_PATH_MAX];
    size_t length = darwin_confstr_user(name, path, sizeof(path));
    if (length == 0) {
        return confstr(name, buffer, size);
    }
    if (buffer != nullptr && size > 0) {
        strlcpy(buffer, path, size);
    }
    return length;
}
DARWIN_SHIM(confstr)
