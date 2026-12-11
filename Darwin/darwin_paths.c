#include "darwin_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

char *shim_getcwd(char *buffer, size_t size);

// MARK: - Synthetic files

// Host copies of synthetic files (SystemVersion.plist), which host libraries can only read from a host path.
typedef struct synthetic_copy {
    char guest[DARWIN_PATH_MAX];
    char host[PATH_MAX];
    struct synthetic_copy *next;
} synthetic_copy;

static synthetic_copy *synthetic_copies;
static pthread_mutex_t synthetic_lock = PTHREAD_MUTEX_INITIALIZER;

static bool synthetic_materialize(darwin_process *process, const darwin_node *node, char host[PATH_MAX]) {
    char guest[DARWIN_PATH_MAX];
    snprintf(guest, sizeof(guest), "/%s", node->guest);
    darwin_file *file = darwin_node_open(process, node, O_RDONLY, 0);
    if (file == nullptr) {
        return false;
    }
    size_t capacity = 4096, used = 0;
    uint8_t *contents = malloc(capacity);
    for (;;) {
        if (used == capacity) {
            capacity *= 2;
            contents = realloc(contents, capacity);
        }
        ssize_t count = darwin_file_read(file, contents + used, capacity - used);
        if (count <= 0) {
            break;
        }
        used += (size_t)count;
    }
    darwin_file_release(file);
    char directory[PATH_MAX];
    size_t length = confstr(_CS_DARWIN_USER_TEMP_DIR, directory, sizeof(directory));
    if (length == 0 || length > sizeof(directory)) {
        strlcpy(directory, "/tmp/", sizeof(directory));
    }
    char name[PATH_MAX];
    snprintf(name, sizeof(name), "%sswipterm-synthetic", directory);
    mkdir(name, 0700);
    uint64_t hash = 1469598103934665603ULL;
    for (const char *cursor = guest; *cursor != '\0'; ++cursor) {
        hash = (hash ^ (uint8_t)*cursor) * 1099511628211ULL;
    }
    const char *leaf = strrchr(guest, '/') + 1;
    snprintf(host, PATH_MAX, "%s/%016llx-%s", name, (unsigned long long)hash, leaf);
    char temporary[PATH_MAX];
    snprintf(temporary, sizeof(temporary), "%s.%d", host, getpid());
    int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    bool written = fd >= 0 && write(fd, contents, used) == (ssize_t)used;
    if (fd >= 0) {
        close(fd);
    }
    free(contents);
    if (!written || rename(temporary, host) != 0) {
        unlink(temporary);
        return false;
    }
    pthread_mutex_lock(&synthetic_lock);
    bool known = false;
    for (synthetic_copy *copy = synthetic_copies; copy != nullptr && !known; copy = copy->next) {
        known = strcmp(copy->host, host) == 0;
    }
    if (!known) {
        synthetic_copy *copy = calloc(1, sizeof(*copy));
        strlcpy(copy->guest, guest, sizeof(copy->guest));
        strlcpy(copy->host, host, sizeof(copy->host));
        copy->next = synthetic_copies;
        synthetic_copies = copy;
    }
    pthread_mutex_unlock(&synthetic_lock);
    return true;
}

static bool synthetic_guest(const char *host, char guest[DARWIN_PATH_MAX]) {
    pthread_mutex_lock(&synthetic_lock);
    bool found = false;
    for (synthetic_copy *copy = synthetic_copies; copy != nullptr && !found; copy = copy->next) {
        if (strcmp(copy->host, host) == 0) {
            strlcpy(guest, copy->guest, DARWIN_PATH_MAX);
            found = true;
        }
    }
    pthread_mutex_unlock(&synthetic_lock);
    return found;
}

// MARK: - Translation

// Host paths on iOS live under /private/var, which host libraries also spell /var.
static bool guest_of_host(darwin_container *container, const char *host, char guest[DARWIN_PATH_MAX]) {
    if (darwin_guest_path_from_host(container, host, guest) || synthetic_guest(host, guest)) {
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
    case DARWIN_NODE_SYNTHETIC:
        return synthetic_materialize(process, &node, host);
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
        snprintf(host, PATH_MAX, "/%s", node.guest);
        return true;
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

bool darwin_path_to_host(const char *path, char host[PATH_MAX]) {
    return path_to_host(path, true, host);
}

bool darwin_path_to_host_nofollow(const char *path, char host[PATH_MAX]) {
    return path_to_host(path, false, host);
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
