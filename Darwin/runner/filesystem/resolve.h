#pragma once

#include "shared/namespace.h"

bool darwin_node_resolve_at(int dirfd, const char *path, bool follow, darwin_node *node);
bool darwin_node_resolve_at_flags(int dirfd, const char *path, int flags, darwin_node *node);
bool darwin_node_resolve_open_at(int dirfd, const char *path, int flags, darwin_node *node);
bool darwin_node_resolve_pair(int fromfd, const char *from, int tofd, const char *to, bool follow, darwin_node *source,
                              darwin_node *target);
bool darwin_fd_resolve(int fd, darwin_node *node);

dev_t darwin_mount_device(const char *path, int flags);

bool darwin_path_to_guest(const char *host, char guest[DARWIN_PATH_MAX]);
