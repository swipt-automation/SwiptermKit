#include "darwin_internal.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

// MARK: - Translation

static bool guest_address(const void *address) {
    return darwin_image_containing((uintptr_t)address) != nullptr;
}
DARWIN_SHIM_AS(swipterm_guest_address, guest_address)

static bool to_host(const char *guest, bool follow, char host[PATH_MAX], int depth) {
    DARWIN_NODE(node);
    if (!darwin_namespace_resolve(&darwin_runtime, guest, follow, &node)) {
        // Translates the existing ancestors of a path whose directories are still to be created.
        if ((errno != ENOENT && errno != ENOTDIR) || depth > 64) {
            return false;
        }
        const char *slash = strrchr(guest, '/');
        if (slash == nullptr || slash == guest) {
            return false;
        }
        char parent[DARWIN_PATH_MAX];
        snprintf(parent, sizeof(parent), "%.*s", (int)(slash - guest), guest);
        char host_parent[PATH_MAX];
        if (!to_host(parent, true, host_parent, depth + 1)) {
            return false;
        }
        if (snprintf(host, PATH_MAX, "%s%s", host_parent, slash) >= PATH_MAX) {
            errno = ENAMETOOLONG;
            return false;
        }
        return true;
    }
    return darwin_node_host_path(&node, host) == 0;
}

static bool path_to_host(const char *path, char host[PATH_MAX], bool follow) {
    char guest[DARWIN_PATH_MAX];
    if (strlcpy(guest, path, sizeof(guest)) >= sizeof(guest)) {
        errno = ENAMETOOLONG;
        return false;
    }
    size_t length = strlen(guest);
    while (length > 1 && guest[length - 1] == '/') {
        guest[--length] = '\0';
    }
    if (length == 0) {
        host[0] = '\0';
        return true;
    }
    return to_host(guest, follow, host, 0);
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
