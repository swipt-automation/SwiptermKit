#pragma once

#include "runner/filesystem/resolve.h"

typedef enum {
    DARWIN_ACCESS_READ,
    DARWIN_ACCESS_WRITE,
    DARWIN_ACCESS_OWNER,
    DARWIN_ACCESS_REMOVE,
} darwin_access;

bool darwin_node_permits(const darwin_node *node, darwin_access access);
bool darwin_node_permits_create(const darwin_node *node, mode_t type);
bool darwin_node_at(const darwin_node *node, darwin_access access, darwin_at *at);
bool darwin_node_lookup(int dirfd, const char *path, bool follow, darwin_access access, darwin_node *node,
                        darwin_at *at);
bool darwin_node_lookup_create(int dirfd, const char *path, mode_t type, darwin_node *node, darwin_at *at);
bool darwin_node_lookup_host(int dirfd, const char *path, bool follow, darwin_access access, darwin_node *node,
                             char host[PATH_MAX]);

bool darwin_node_writable(const darwin_node *node, const char *operation);
bool darwin_fd_writable(int fd, const char *operation, darwin_node *node);

int darwin_node_stat(const darwin_node *node, struct stat *info);
int darwin_node_access(const darwin_node *node, int mode, bool effective);
void darwin_node_created(const darwin_node *node, mode_t mode);
// Gives the file at the host path `host`, which host code created, to the current user.
void darwin_host_created(const char *host);
