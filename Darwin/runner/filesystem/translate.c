#include "runner/filesystem/resolve.h"

#include "runner/filesystem/nodes.h"
#include "runner/filesystem/root.h"
#include "runner/filesystem/sqlite.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/host.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/fs_client.h"
#include "shared/hold.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Host code reaches the files of images below this directory of the run directory, through darwin_host_calls_install.
static const char aliases[] = "/files";
static const char published_prefix[] = "/published";

const char *darwin_host_path_alias(const char *host) {
    // The standard form of a path leaves this out.
    static const char private[] = "/private";
    const char *root = darwin_runtime.run_path;
    if (root[0] == '\0') {
        return nullptr;
    }
    if (path_within(root, private, sizeof(private) - 1) && !path_within(host, private, sizeof(private) - 1)) {
        root += sizeof(private) - 1;
    }
    size_t length = strlen(root);
    if (strncmp(host, root, length) != 0 || !path_within(host + length, aliases, sizeof(aliases) - 1)) {
        return nullptr;
    }
    const char *guest = host + length + sizeof(aliases) - 1;
    return *guest == '\0' ? "/" : guest;
}

bool darwin_guest_path_alias(const char *guest, char host[PATH_MAX]) {
    const char *path = strcmp(guest, "/") == 0 ? "" : guest;
    strlcpy(host, darwin_runtime.run_path, PATH_MAX);
    strlcat(host, aliases, PATH_MAX);
    if (strlcat(host, path, PATH_MAX) >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return false;
    }
    return true;
}

bool darwin_node_translate(const darwin_node *node, const char *rest, char host[PATH_MAX]) {
    char path[DARWIN_PATH_MAX];
    if (darwin_node_ops(node)->host_path(node, path) == 0) {
        strlcpy(host, path, PATH_MAX);
        if (strlcat(host, rest, PATH_MAX) >= PATH_MAX) {
            errno = ENAMETOOLONG;
            return false;
        }
        return true;
    }
    if (errno != ENOTSUP) {
        return false;
    }
    strlcpy(path, node->guest, sizeof(path));
    darwin_root_strip(path);
    if (*rest != '\0' &&
        strlcat(strcmp(path, "/") == 0 ? strcpy(path, "") : path, rest, sizeof(path)) >= sizeof(path)) {
        errno = ENAMETOOLONG;
        return false;
    }
    return darwin_guest_path_alias(path, host);
}

// MARK: - Other processes

typedef struct {
    // Unlike a client, it stays valid in a fork that another worker runs.
    dev_t device;
    apfs_ino_t ino;
    bool writable;
} lease;

static os_unfair_lock leases_lock = OS_UNFAIR_LOCK_INIT;
static lease *leases;
static size_t lease_count;

static bool lease_add(const lease *added) {
    bool found = false;
    darwin_unfair_lock(&leases_lock);
    for (size_t i = 0; i < lease_count && !found; ++i) {
        found =
            leases[i].device == added->device && leases[i].ino == added->ino && leases[i].writable == added->writable;
    }
    if (!found) {
        leases = reallocf(leases, (lease_count + 1) * sizeof(*leases));
        leases[lease_count++] = *added;
    }
    darwin_unfair_unlock(&leases_lock);
    return !found;
}

bool darwin_host_path_publish(const char *host, char published[PATH_MAX]) {
    const char *guest = host == nullptr ? nullptr : darwin_host_path_alias(host);
    DARWIN_NODE(node);
    if (guest == nullptr || !darwin_node_resolve_at(AT_FDCWD, guest, true, &node) || !node.exists) {
        return false;
    }
    int saved = errno;
    const char *tail = strcmp(guest, "/") == 0 ? "" : guest;
    int prefix_len = snprintf(published, PATH_MAX, "%s%s", darwin_runtime.run_path, published_prefix);
    if (prefix_len < 0 || prefix_len >= PATH_MAX || strlcat(published, tail, PATH_MAX) >= PATH_MAX) {
        errno = saved;
        return false;
    }
    char content[PATH_MAX];
    for (char *slash = published + prefix_len; (slash = strchr(slash + 1, '/')) != nullptr; *slash = '/') {
        *slash = '\0';
        (mkdir)(published, 0700);
    }
    lease used = {node.mount->options.image_device, node.ino, darwin_node_permits(&node, DARWIN_ACCESS_WRITE)};
    bool ok = false;
    if (S_ISDIR(node.host.st_mode)) {
        ok = (mkdir)(published, 0700) == 0 || errno == EEXIST;
    } else if (darwin_node_ops(&node)->host_path(&node, content) == 0) {
        (unlink)(published);
        ok = (symlink)(content, published) == 0;
    } else if (S_ISREG(node.host.st_mode) && darwin_node_ops(&node)->materialize(&node, used.writable, content) == 0) {
        (unlink)(published);
        ok = (symlink)(content, published) == 0;
        if (!ok || !lease_add(&used)) {
            fs_client_lease_release(fs_client_of(used.device), used.ino, used.writable);
        }
    }
    errno = saved;
    return ok;
}

void darwin_host_paths_reset(void) {
    darwin_unfair_lock(&leases_lock);
    lease *released = leases;
    size_t count = lease_count;
    leases = nullptr;
    lease_count = 0;
    darwin_unfair_unlock(&leases_lock);
    for (size_t i = 0; i < count; ++i) {
        fs_client_lease_release(fs_client_of(released[i].device), released[i].ino, released[i].writable);
    }
    free(released);
}

void darwin_host_paths_lock(void) {
    darwin_unfair_lock(&leases_lock);
}

void darwin_host_paths_unlock(void) {
    darwin_unfair_unlock(&leases_lock);
}

void darwin_host_paths_fork_child(void) {
    leases_lock = OS_UNFAIR_LOCK_INIT;
}

bool darwin_temporary_path(const char *name, char host[PATH_MAX]) {
    static _Atomic uint64_t made_count;
    int length = snprintf(host, PATH_MAX, "%s/stage/%d-%llu-%s", darwin_runtime.run_path, (getpid)(),
                          (unsigned long long)atomic_fetch_add(&made_count, 1), name);
    if (length >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return false;
    }
    return true;
}

// MARK: - Translation

static bool resolve_path(const char *path, bool follow, darwin_node *node) {
    return darwin_node_resolve(&darwin_runtime, nullptr, darwin_root(), AT_FDCWD, path,
                               follow ? LOOKUP_FOLLOW : LOOKUP_NOFOLLOW, node);
}

bool darwin_path_to_guest(const char *host, char guest[DARWIN_PATH_MAX]) {
    if (darwin_sqlite_path_to_guest(host, guest)) {
        return true;
    }
    const char *alias = darwin_host_path_alias(host);
    if (alias != nullptr) {
        strlcpy(guest, alias, DARWIN_PATH_MAX);
        return true;
    }
    if (host[0] == '/' && darwin_guest_path_from_host(&darwin_runtime, host, guest)) {
        darwin_root_strip(guest);
        return true;
    }
    darwin_mounts *mounts = darwin_mounts_acquire(&darwin_runtime);
    darwin_vfd_file endpoint;
    bool found_endpoint = darwin_endpoint_find(mounts, host, &endpoint);
    darwin_mounts_release(mounts);
    if (found_endpoint) {
        // It has no path any more after it is removed.
        if (darwin_vfd_get_path(&endpoint, guest) != 0) {
            guest[0] = '\0';
        }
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

bool darwin_path_to_host(const char *path, char host[PATH_MAX], bool follow) {
    DARWIN_NODE(node);
    bool resolved = resolve_path(path, follow, &node);
    int error = resolved ? 0 : errno;
    if ((resolved ? !node.exists : error == ENOENT) && host_resource(path)) {
        return strlcpy(host, path, PATH_MAX) < PATH_MAX;
    }
    errno = error;
    if (resolved) {
        return darwin_node_translate(&node, "", host);
    }
    if (errno != ENOENT) {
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
        char rest[DARWIN_PATH_MAX];
        size_t start = (size_t)(tail - prefix);
        snprintf(rest, sizeof(rest), "%.*s", (int)(end - start), path + start);
        return darwin_node_translate(&node, rest, host);
    }
    return false;
}

DARWIN_SHIM_AS(swipterm_path_to_host, darwin_path_to_host)
DARWIN_SHIM_AS(swipterm_path_to_guest, darwin_path_to_guest)
