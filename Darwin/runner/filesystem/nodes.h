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
bool darwin_node_lookup(int dirfd, const char *path, bool follow, darwin_access access, darwin_node *node);
bool darwin_node_lookup_create(int dirfd, const char *path, mode_t type, darwin_node *node);

// Finds a file that has to exist, and whether `operation` may change it.
bool darwin_node_lookup_writable(int dirfd, const char *path, int flags, const char *operation, darwin_node *node);
// Changes the owner, unless `uid` and `gid` are -1, and with `set_mode` the mode, as far as the current user may.
int darwin_node_change_owner(const darwin_node *node, int fd, bool set_mode, mode_t mode, uid_t uid, gid_t gid);
bool darwin_node_writable(const darwin_node *node, const char *operation);
bool darwin_fd_writable(int fd, const char *operation, darwin_node *node);

int darwin_node_stat(const darwin_node *node, struct stat *info);
int darwin_node_access(const darwin_node *node, int mode, bool effective);
// What a new file at the node belongs to and allows. `mode` has the type.
darwin_attr darwin_node_new_attr(const darwin_node *node, mode_t mode);
// Gives the file at the host path `host`, which host code created, to the current user.
void darwin_host_created(const char *host);
// Around host code that can create a file or a directory at the host path `host`.
void *darwin_creation_begin(const char *host);
void darwin_creation_end(void *creation);
