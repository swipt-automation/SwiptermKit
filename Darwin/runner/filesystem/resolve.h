#pragma once

#include "shared/namespace.h"

struct darwin_vfd_file;

bool darwin_node_resolve_at(int dirfd, const char *path, bool follow, darwin_node *node);
bool darwin_node_resolve_at_flags(int dirfd, const char *path, int flags, darwin_node *node);
bool darwin_node_resolve_open_at(int dirfd, const char *path, int flags, darwin_node *node);
bool darwin_node_resolve_pair(int fromfd, const char *from, int tofd, const char *to, bool follow, darwin_node *source,
                              darwin_node *target);
// Fails when the file is not in the container. Without `need_path` the node does not have to say where it is.
bool darwin_fd_resolve(int fd, darwin_node *node, bool need_path);
// Also finds the file when it is not in the container. Fails when the program has no such descriptor.
bool darwin_fd_find(int fd, darwin_node *node, bool need_path);
// Whether there is a file at the node by now, which resolving a path for a new file can leave open.
bool darwin_node_occupied(const darwin_node *node);

dev_t darwin_mount_device(const char *path, int flags);

// Finds the socket or pipe of an image that the host file stands for.
bool darwin_endpoint_find(const darwin_mounts *mounts, const char *host, struct darwin_vfd_file *file);

// The first one also knows the names that SQLite of the host uses, which are not paths of files.
bool darwin_path_to_guest(const char *host, char guest[DARWIN_PATH_MAX]);
bool darwin_host_path_to_guest(const char *host, char guest[DARWIN_PATH_MAX]);
bool darwin_path_to_host(const char *path, char host[PATH_MAX], bool follow);
// Whether an absolute path that host code has is one of the host itself, and not one in the container.
bool darwin_host_path_is_private(const char *path);
// Whether `path` is one of the files of the system that host code needs and that the container can lack. Host code may
// only read them.
bool darwin_host_path_is_system_resource(const char *path);

static inline const char *darwin_volume_relative_path(const darwin_node *node) {
    const darwin_mount *volume = node->mount->volume;
    const char *path = node->guest;
    if (path_within(path, volume->guest, volume->guest_length)) {
        path += volume->guest_length;
    }
    return path + (path[0] == '/');
}

// Gives host code a path for `rest` below the node, which is empty for the node itself.
bool darwin_node_translate(const darwin_node *node, const char *rest, char host[PATH_MAX]);
// Where the path in the container starts in a path that host code has for a file of an image, or null.
const char *darwin_host_path_alias(const char *host);
// The path that host code can use for `guest`, whatever volume has it.
bool darwin_guest_path_alias(const char *guest, char host[PATH_MAX]);
// Puts the file of such a path, or of one in the container, where another process finds it as well, until the program
// ends. Returns 1 when `published` is filled, 0 for a path that the host has already, and -1 with errno when rejected
// or failed.
int darwin_host_path_publish(const char *extension, const char *host, char published[PATH_MAX]);
void darwin_host_paths_reset(void);
// A path in the run directory for a file that no one has made yet.
bool darwin_temporary_path(const char *name, char host[PATH_MAX]);
