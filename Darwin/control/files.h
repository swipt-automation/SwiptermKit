#pragma once

#include "shared/volume.h"

// For files that only the host has.
int darwin_file_provide(int directory, const char *rel, const void *content, size_t size, mode_t mode);
int darwin_remove_tree(const char *path);

// For files of a volume. They return an error code.

int darwin_node_write(const darwin_node *node, const void *content, size_t size, off_t offset);
int darwin_node_fill(const darwin_node *node, int fd, int (^copied)(size_t size));
int darwin_node_copy(const darwin_node *from, const darwin_node *to, int (^copied)(size_t size));
// Puts the file that `make` makes in the place of the node at once.
int darwin_node_replace(const darwin_node *node, int (^make)(darwin_node *temporary));
// Creates or replaces the file.
int darwin_node_store(const darwin_node *node, const darwin_attr *attr, const void *content, size_t size);
int darwin_node_import(const darwin_node *node, const darwin_attr *attr, const char *host_path);
// Makes `path` and the directories that lead to it unless they exist. Those that it makes belong to the owner of the
// directory that they are in.
int darwin_directories_make(darwin_mounts *mounts, const char *path, mode_t mode);
int darwin_node_remove_tree(const darwin_node *node);

// Whether a mount shows the file under its own path, which therefore cannot change.
static inline bool darwin_node_is_mount_point(const darwin_node *node) {
    return node->guest[node->mount->guest_length] == '\0';
}

// That of a file which the app makes for the owner of the directory.
static inline darwin_attr darwin_node_inherited(const darwin_node *node, mode_t mode) {
    return node->has_parent ? (darwin_attr){.uid = node->parent.uid, .gid = node->parent.gid, .mode = mode}
                            : (darwin_attr){.mode = mode};
}
