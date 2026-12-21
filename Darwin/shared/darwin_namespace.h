#pragma once

#include "darwin_internal.h"
#include <stdlib.h>
#include <string.h>

static inline const char *guest_display(const char *guest) {
    return guest[0] == '\0' ? "/" : guest;
}

static inline bool path_within(const char *path, const char *prefix, size_t prefix_length) {
    return strncmp(path, prefix, prefix_length) == 0 && (path[prefix_length] == '\0' || path[prefix_length] == '/');
}

#if DARWIN_RUNNER
static inline int darwin_fd_number(const char *name) {
    if (*name < '0' || *name > '9') {
        return -1;
    }
    char *end;
    long fd = strtol(name, &end, 10);
    return *end == '\0' && fd <= INT_MAX ? (int)fd : -1;
}
#endif

// MARK: - Mount table

enum { DIRECTORY_BUCKETS = 8, DIRECTORY_WAYS = 4 };

typedef struct {
    dev_t device;
    uint32_t generation;
    ino_t inode;
    struct timespec birth;
    struct timespec change;
} directory_id;

typedef struct directory_entry {
    darwin_mount *mount;
    directory_id parent;
    uint64_t used;
    _Atomic unsigned readers;
    int fd;
    char name[NAME_MAX + 1];
    char target[DARWIN_PATH_MAX];
} directory_entry;

static inline darwin_at darwin_node_location(const darwin_node *node) {
    if (node->directory == nullptr) {
        return (darwin_at){.fd = node->mount->fd, .name = node->rel};
    }
    const char *slash = strrchr(node->rel, '/');
    return (darwin_at){.fd = node->directory->fd, .name = slash == nullptr ? node->rel : slash + 1};
}

typedef struct {
    _Atomic bool busy;
    uint64_t clock;
    directory_entry entries[DIRECTORY_WAYS];
} directory_bucket;

struct darwin_mounts {
    void *mapping;
    size_t mapping_size;
    _Atomic uint32_t refs;
    size_t count;
    uint64_t path_lengths;
    directory_bucket directories[DIRECTORY_BUCKETS];
    darwin_mount *entries[];
};

darwin_mounts *darwin_mounts_acquire(darwin_container *container);
void darwin_mounts_release(darwin_mounts *mounts);
darwin_mount *darwin_mount_covering(const darwin_mounts *mounts, const char *guest);
darwin_mount *darwin_mount_of_host(const darwin_mounts *mounts, const char *host, char guest[DARWIN_PATH_MAX]);
int darwin_mount_open(darwin_mount *mount);
int darwin_mount_replace(darwin_container *container, const char *guest, darwin_mount *mount);
void darwin_mount_release(darwin_mount *mount);

bool darwin_guest_in_mount(const darwin_mount *mount, const char *host, char guest[DARWIN_PATH_MAX]);

static inline uint64_t path_inode(const char *guest) {
    uint64_t hash = 0xcbf29ce484222325;
    for (const char *cursor = guest; *cursor != '\0'; ++cursor) {
        hash = (hash ^ (uint8_t)*cursor) * 0x100000001b3;
    }
    return hash | 1;
}
