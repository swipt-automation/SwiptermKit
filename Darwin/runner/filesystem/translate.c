#include "runner/filesystem/resolve.h"

#include "runner/filesystem/root.h"
#include "runner/filesystem/vfd.h"
#include "runner/runtime.h"
#include "runner/system/environment.h"
#include "shared/allocation.h"
#include "shared/fs_client.h"
#include "shared/gate.h"
#include "shared/lock.h"
#include "shared/volume.h"

#include <TargetConditionals.h>
#include <errno.h>
#include <fcntl.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Host code reaches the files of images below this directory of the run directory, through darwin_host_call_handler.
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
DARWIN_ENTRY(darwin_host_path_alias)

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
DARWIN_ENTRY(darwin_guest_path_alias)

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
DARWIN_ENTRY(darwin_node_translate)

// MARK: - Other processes

typedef struct {
    // Unlike a client, it stays valid in a fork that another worker runs.
    dev_t device;
    apfs_ino_t ino;
} lease;

static os_unfair_lock leases_lock = OS_UNFAIR_LOCK_INIT;
static lease *leases;
static size_t lease_count;

static bool lease_add(const lease *added) {
    bool found = false;
    os_unfair_lock_lock(&leases_lock);
    for (size_t i = 0; i < lease_count && !found; ++i) {
        found = leases[i].device == added->device && leases[i].ino == added->ino;
    }
    if (!found) {
        lease *grown = runtime_realloc(leases, (lease_count + 1) * sizeof(*leases));
        if (grown != nullptr) {
            leases = grown;
            leases[lease_count++] = *added;
        } else {
            found = true;
        }
    }
    os_unfair_lock_unlock(&leases_lock);
    return !found;
}

static bool is_writable_extension(const char *extension) {
    return extension != nullptr && strstr(extension, "write") != nullptr;
}

int darwin_host_path_publish(const char *extension, const char *host, char published[PATH_MAX]) {
    const char *guest = host == nullptr ? nullptr : darwin_host_path_alias(host);
    char backing[DARWIN_PATH_MAX];
    if (guest == nullptr && host != nullptr && *host == '/' && !darwin_host_path_to_guest(host, backing) &&
        !darwin_host_path_is_private(host)) {
        guest = host;
    }
    DARWIN_NODE(node);
    if (guest == nullptr || !HOST_CALL((int)darwin_node_resolve_at(AT_FDCWD, guest, true, &node)) || !node.exists) {
        return 0;
    }
    bool virtual = !darwin_node_ops(&node)->host_files;
    if (virtual && is_writable_extension(extension)) {
        errno = ENOTSUP;
        return -1;
    }
    const char *tail = strcmp(guest, "/") == 0 ? "" : guest;
    int prefix_len = HOST_CALL(snprintf(published, PATH_MAX, "%s%s", darwin_runtime.run_path, published_prefix));
    if (prefix_len < 0 || prefix_len >= PATH_MAX || strlcat(published, tail, PATH_MAX) >= PATH_MAX) {
        if (virtual) {
            errno = ENAMETOOLONG;
            return -1;
        }
        return 0;
    }
    char content[PATH_MAX];
    for (char *slash = published + prefix_len; (slash = strchr(slash + 1, '/')) != nullptr; *slash = '/') {
        *slash = '\0';
        HOST_CALL((mkdir)(published, 0700));
    }
    if (S_ISDIR(node.host.st_mode)) {
        int result = HOST_CALL((mkdir)(published, 0700));
        if (result == 0 || result == -EEXIST) {
            return 1;
        }
        if (virtual) {
            errno = -result;
            return -1;
        }
        return 0;
    }
    if (!virtual) {
        if (HOST_CALL(darwin_node_ops(&node)->host_path(&node, content)) == 0) {
            HOST_CALL((unlink)(published));
            return HOST_CALL((symlink)(content, published)) == 0 ? 1 : 0;
        }
        return 0;
    }
    if (!S_ISREG(node.host.st_mode)) {
        errno = ENOTSUP;
        return -1;
    }
    int result = HOST_CALL(darwin_node_ops(&node)->materialize(&node, content));
    if (result != 0) {
        errno = -result;
        return -1;
    }
    HOST_CALL((unlink)(published));
    result = HOST_CALL((symlink)(content, published));
    lease used = {node.mount->options.image_device, node.ino};
    if (result != 0 || !lease_add(&used)) {
        fs_client_lease_release(fs_client_of(used.device), used.ino);
    }
    if (result != 0) {
        errno = -result;
        return -1;
    }
    return 1;
}
DARWIN_ENTRY(darwin_host_path_publish)

void darwin_host_paths_reset(void) {
    os_unfair_lock_lock(&leases_lock);
    lease *released = leases;
    size_t count = lease_count;
    leases = nullptr;
    lease_count = 0;
    os_unfair_lock_unlock(&leases_lock);
    for (size_t i = 0; i < count; ++i) {
        fs_client_lease_release(fs_client_of(released[i].device), released[i].ino);
    }
    runtime_free(released);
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
DARWIN_ENTRY(darwin_temporary_path)

// MARK: - Translation

bool darwin_host_path_to_guest(const char *host, char guest[DARWIN_PATH_MAX]) {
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
DARWIN_ENTRY(darwin_host_path_to_guest)

// MARK: - Paths of the host

static const char *without_private(const char *path) {
    static const char private[] = "/private/";
    return strncmp(path, private, sizeof(private) - 1) == 0 ? path + sizeof(private) - 2 : path;
}

static bool within_directory(const char *path, const char *directory) {
    directory = without_private(directory);
    size_t length = strlen(directory);
    while (length > 0 && directory[length - 1] == '/') {
        --length;
    }
    return length > 0 && path_within(path, directory, length);
}

bool darwin_host_path_is_private(const char *path) {
    const char *standard = without_private(path);
    if (!within_directory(standard, darwin_runtime.run_path) && !within_directory(standard, darwin_host_bundle) &&
        !within_directory(standard, darwin_host_temporary)
#if TARGET_OS_IPHONE
        && !within_directory(standard, "/var/containers/Bundle") &&
        !within_directory(standard, "/var/mobile/Containers")
#endif
    ) {
        return false;
    }
    char guest[DARWIN_PATH_MAX];
    return !darwin_host_path_to_guest(path, guest);
}
DARWIN_ENTRY(darwin_host_path_is_private)
