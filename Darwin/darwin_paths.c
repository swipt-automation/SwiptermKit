#include "darwin_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

char *shim_getcwd(char *buffer, size_t size);

// MARK: - Translation

// Host paths on iOS live under /private/var, which host libraries also spell /var.
static bool guest_of_host(darwin_container *container, const char *host, char guest[DARWIN_PATH_MAX]) {
    if (darwin_guest_path_from_host(container, host, guest)) {
        return true;
    }
    char other[PATH_MAX];
    if (strncmp(host, "/private/", 9) == 0) {
        strlcpy(other, host + 8, sizeof(other));
    } else if (snprintf(other, sizeof(other), "/private%s", host) >= (int)sizeof(other)) {
        return false;
    }
    return darwin_guest_path_from_host(container, other, guest);
}

static bool to_host(darwin_process *process, const char *guest, bool follow, char host[PATH_MAX], int depth) {
    darwin_node node;
    if (!darwin_namespace_resolve(process->container, guest, follow, &node)) {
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
        if (!to_host(process, parent, true, host_parent, depth + 1)) {
            return false;
        }
        if (snprintf(host, PATH_MAX, "%s%s", host_parent, slash) >= PATH_MAX) {
            errno = ENAMETOOLONG;
            return false;
        }
        return true;
    }
    switch (node.kind) {
    case DARWIN_NODE_HOST:
        return darwin_node_host_path(&node, host) == 0;
    case DARWIN_NODE_DESCRIPTOR: {
        darwin_file *file = darwin_fd_get(process, node.descriptor);
        if (file == nullptr) {
            return false;
        }
        bool found = file->fd >= 0;
        if (found) {
            snprintf(host, PATH_MAX, "/dev/fd/%d", file->fd);
        }
        darwin_file_release(file);
        return found || (errno = EBADF, false);
    }
    default:
        return darwin_node_device_host_path(process->container, &node, host);
    }
}

static bool path_to_host(const char *path, bool follow, char host[PATH_MAX]) {
    darwin_process *process = darwin_process_current();
    if (process == nullptr || path[0] == '\0') {
        return strlcpy(host, path, PATH_MAX) < PATH_MAX || (errno = ENAMETOOLONG, false);
    }
    char guest[DARWIN_PATH_MAX];
    if (path[0] == '/') {
        if (guest_of_host(process->container, path, guest)) {
            return strlcpy(host, path, PATH_MAX) < PATH_MAX || (errno = ENAMETOOLONG, false);
        }
        if (strlcpy(guest, path, sizeof(guest)) >= sizeof(guest)) {
            errno = ENAMETOOLONG;
            return false;
        }
    } else {
        char cwd[DARWIN_PATH_MAX];
        if (shim_getcwd(cwd, sizeof(cwd)) == nullptr) {
            return false;
        }
        if (snprintf(guest, sizeof(guest), "%s/%s", strcmp(cwd, "/") == 0 ? "" : cwd, path) >= (int)sizeof(guest)) {
            errno = ENAMETOOLONG;
            return false;
        }
    }
    size_t length = strlen(guest);
    while (length > 1 && guest[length - 1] == '/') {
        guest[--length] = '\0';
    }
    return to_host(process, guest, follow, host, 0);
}

void darwin_path_to_guest(const char *host, char guest[DARWIN_PATH_MAX]) {
    darwin_process *process = darwin_process_current();
    if (process == nullptr || host[0] != '/' || !guest_of_host(process->container, host, guest)) {
        strlcpy(guest, host, DARWIN_PATH_MAX);
    }
}

// The private interface of the container's libraries that hand guest paths to host libraries: the host path of the
// file that a guest path names (false with errno set when it has none), and the guest path of a host path.
static bool shim_swipterm_path_to_host(const char *path, char host[PATH_MAX], bool follow) {
    return path_to_host(path, follow, host);
}
DARWIN_SHIM_AS(swipterm_path_to_host, shim_swipterm_path_to_host)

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
