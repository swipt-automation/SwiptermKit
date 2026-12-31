#pragma once

#include "shared/credentials.h"
#include "shared/mounts.h"

#include <string.h>

struct darwin_node {
    darwin_mounts *mounts;
    darwin_mount *mount;
    // How to reach the directory of the file with host files. The name of the file starts at `base_offset` in `rel`,
    // and is empty for the directory of `base_fd` itself.
    directory_entry *directory;
    int base_fd;
    size_t base_offset;
    bool has_base_fd;
    // The file, if it exists, and its directory on a volume without host files.
    apfs_ino_t ino;
    apfs_ino_t parent_ino;
    char rel[DARWIN_PATH_MAX];
    bool exists;
    // The attributes that the volume keeps, which darwin_node_attr completes.
    struct stat host;
    bool has_parent;
    darwin_attr parent;
    char guest[DARWIN_PATH_MAX];
};

#define DARWIN_NODE(name) darwin_node name __attribute__((cleanup(darwin_node_release))) = {}

typedef struct {
    int fd;
    const char *name;
} darwin_at;

typedef enum {
    LOOKUP_NOFOLLOW,
    LOOKUP_NOFOLLOW_ANY,
    LOOKUP_NOFOLLOW_ANCESTORS,
    LOOKUP_FOLLOW,
    LOOKUP_EXCLUSIVE,
} darwin_lookup;

// `root` is the directory that absolute paths start from, as its path in the container without a trailing slash.
bool darwin_node_resolve(darwin_container *container, const darwin_cred *cred, const char *root, int dirfd,
                         const char *path, darwin_lookup lookup, darwin_node *node);
// Resolves an absolute path without a container.
bool darwin_mounts_resolve(darwin_mounts *mounts, const char *path, bool follow, darwin_node *node);
bool darwin_node_sibling(const darwin_node *source, const char *name, darwin_node *target);
bool darwin_node_child(const darwin_node *directory, const char *name, darwin_node *target);
bool darwin_node_locate(int fd, darwin_node *node);
// Fills in where `guest` is on `mount`.
void darwin_node_place(darwin_node *node, darwin_mount *mount);
void darwin_node_release(darwin_node *node);
void darwin_cwd_invalidate(darwin_mounts *mounts);

bool darwin_namespace_resolve(darwin_container *container, const char *path, bool follow, darwin_node *node);
int darwin_namespace_open(darwin_container *container, const char *path, int flags);

void darwin_node_attr(const darwin_node *node, darwin_attr *attr);
// Returns an error code. The content ends with a zero that `size` does not count.
int darwin_node_load(const darwin_node *node, void **content, size_t *size);

static inline const char *darwin_node_name(const darwin_node *node) {
    const char *slash = strrchr(node->guest, '/');
    return slash == nullptr ? node->guest : slash + 1;
}

// For host files only.
static inline darwin_at darwin_node_location(const darwin_node *node) {
    if (node->directory != nullptr) {
        const char *slash = strrchr(node->rel, '/');
        return (darwin_at){.fd = node->directory->fd, .name = slash == nullptr ? node->rel : slash + 1};
    }
    if (node->has_base_fd) {
        const char *name = node->rel + node->base_offset;
        return (darwin_at){.fd = node->base_fd, .name = *name == '\0' ? "." : name};
    }
    return (darwin_at){.fd = node->mount->fd, .name = node->rel};
}

static inline const char *guest_display(const char *guest) {
    return guest[0] == '\0' ? "/" : guest;
}

static inline bool path_within(const char *path, const char *prefix, size_t prefix_length) {
    return strncmp(path, prefix, prefix_length) == 0 && (path[prefix_length] == '\0' || path[prefix_length] == '/');
}

// FNV-1a
static inline uint64_t path_inode(const char *guest) {
    uint64_t hash = 0xcbf29ce484222325;
    for (const char *cursor = guest; *cursor != '\0'; ++cursor) {
        hash = (hash ^ (uint8_t)*cursor) * 0x100000001b3;
    }
    return hash | 1;
}
