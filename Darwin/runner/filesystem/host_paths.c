#include "runner/filesystem/resolve.h"

#include "runner/filesystem/root.h"
#include "runner/filesystem/sqlite.h"
#include "runner/loader/host.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/gate.h"
#include "shared/host_call.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

bool darwin_path_to_guest(const char *host, char guest[DARWIN_PATH_MAX]) {
    return darwin_sqlite_path_to_guest(host, guest) || darwin_host_path_to_guest(host, guest);
}

static bool leaves_directory(const char *path) {
    for (const char *slash = path; (slash = strstr(slash, "/..")) != nullptr; ++slash) {
        if (slash[3] == '\0' || slash[3] == '/') {
            return true;
        }
    }
    return false;
}

bool darwin_host_path_is_system_resource(const char *path) {
    static const char *const directories[] = {
        "/System/Library", "/usr/share/icu", "/usr/share/i18n", "/var/db/timezone", "/private/var/db/timezone",
    };
    static const char *const files[] = {
        "/Library/Preferences/com.apple.networkd.plist",
        "/etc/services",
        "/private/etc/services",
    };
    for (size_t i = 0; i < sizeof(files) / sizeof(*files); ++i) {
        if (strcmp(path, files[i]) == 0) {
            return true;
        }
    }
    for (size_t i = 0; i < sizeof(directories) / sizeof(*directories); ++i) {
        if (path_within(path, directories[i], strlen(directories[i]))) {
            return !leaves_directory(path);
        }
    }
    return false;
}

static bool resolve_path(const char *path, bool follow, darwin_node *node) {
    return darwin_node_resolve(&darwin_runtime, nullptr, darwin_root(), AT_FDCWD, path,
                               follow ? LOOKUP_FOLLOW : LOOKUP_NOFOLLOW, node);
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
    if (length >= (int)sizeof(executable) || !darwin_host_library_is_mapped(executable)) {
        return false;
    }
    DARWIN_HOST_BYPASS;
    return access(path, F_OK) == 0;
}

bool darwin_path_to_host(const char *path, char host[PATH_MAX], bool follow) {
    DARWIN_NODE(node);
    int status = HOST_CALL(resolve_path(path, follow, &node) ? 0 : -1);
    if ((status == 0 ? !node.exists : status == -ENOENT) && HOST_CALL((int)host_resource(path))) {
        if (strlcpy(host, path, PATH_MAX) >= PATH_MAX) {
            errno = ENAMETOOLONG;
            return false;
        }
        return true;
    }
    if (status == 0) {
        return darwin_node_translate(&node, "", host);
    }
    if (status != -ENOENT) {
        errno = -status;
        return false;
    }
    // Host code that tail-calls a routed method passes a host path with the return address of the guest.
    char guest[DARWIN_PATH_MAX];
    if (darwin_path_to_guest(path, guest) && strcmp(guest, path) != 0) {
        return darwin_path_to_host(guest, host, follow);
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
        status = HOST_CALL(resolve_path(prefix, true, &node) ? 0 : -1);
        if (status == -ENOENT) {
            continue;
        }
        if (status < 0) {
            errno = -status;
            return false;
        }
        if (node.exists && !S_ISDIR(node.host.st_mode)) {
            errno = ENOTDIR;
            return false;
        }
        char rest[DARWIN_PATH_MAX];
        size_t start = (size_t)(tail - prefix);
        snprintf(rest, sizeof(rest), "%.*s", (int)(end - start), path + start);
        return darwin_node_translate(&node, rest, host);
    }
    errno = ENOENT;
    return false;
}

DARWIN_SHIM_AS(swipterm_path_to_host, darwin_path_to_host)
DARWIN_SHIM_AS(swipterm_path_to_guest, darwin_path_to_guest)
