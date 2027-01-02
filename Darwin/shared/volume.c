#include "shared/volume.h"

#include "shared/allocation.h"
#include "shared/gate.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

int darwin_node_fstat(const darwin_node *node, int fd, struct stat *info) {
    return darwin_node_ops(node)->stat(node, fd, info);
}
DARWIN_ENTRY(darwin_node_fstat)

int darwin_node_set_attr(const darwin_node *node, int fd, const darwin_attr *attr) {
    return darwin_node_ops(node)->set_attr(node, fd, attr);
}
DARWIN_ENTRY(darwin_node_set_attr)

int darwin_node_set_times(const darwin_node *node, int fd, const struct timespec times[2]) {
    return darwin_node_ops(node)->set_times(node, fd, times);
}
DARWIN_ENTRY(darwin_node_set_times)

int darwin_node_set_flags(const darwin_node *node, int fd, uint32_t flags) {
    return darwin_node_ops(node)->set_flags(node, fd, flags);
}
DARWIN_ENTRY(darwin_node_set_flags)

ssize_t darwin_node_getxattr(const darwin_node *node, int fd, const char *name, void *value, size_t size) {
    return darwin_node_ops(node)->getxattr(node, fd, name, value, size, 0, 0);
}
DARWIN_ENTRY(darwin_node_getxattr)

int darwin_node_setxattr(const darwin_node *node, int fd, const char *name, const void *value, size_t size) {
    return darwin_node_ops(node)->setxattr(node, fd, name, value, size, 0, 0);
}
DARWIN_ENTRY(darwin_node_setxattr)

ssize_t darwin_node_listxattr(const darwin_node *node, int fd, char *names, size_t size) {
    return darwin_node_ops(node)->listxattr(node, fd, names, size, 0);
}
DARWIN_ENTRY(darwin_node_listxattr)

ssize_t darwin_node_read(const darwin_node *node, void *buffer, size_t size, off_t offset) {
    return darwin_node_ops(node)->read_at(node, buffer, size, offset);
}
DARWIN_ENTRY(darwin_node_read)

ssize_t darwin_node_readlink(const darwin_node *node, char *target, size_t size) {
    return darwin_node_ops(node)->readlink(node, -1, target, size);
}
DARWIN_ENTRY(darwin_node_readlink)

int darwin_node_make(darwin_node *node, const darwin_attr *attr) {
    return darwin_node_ops(node)->make(node, attr);
}
DARWIN_ENTRY(darwin_node_make)

int darwin_node_open(const darwin_node *node, int flags) {
    return darwin_node_ops(node)->open(node, flags, nullptr);
}
DARWIN_ENTRY(darwin_node_open)

int darwin_node_host_path(const darwin_node *node, char host[PATH_MAX]) {
    return darwin_node_ops(node)->host_path(node, host);
}
DARWIN_ENTRY(darwin_node_host_path)

int darwin_node_materialize(const darwin_node *node, bool writable, char host[PATH_MAX]) {
    return darwin_node_ops(node)->materialize(node, writable, host);
}
DARWIN_ENTRY(darwin_node_materialize)

void darwin_node_dematerialize(const darwin_node *node, bool writable) {
    darwin_node_ops(node)->release(node, writable);
}
DARWIN_ENTRY(darwin_node_dematerialize)

static int name_order(const void *left, const void *right) {
    return strcmp(*(char *const *)left, *(char *const *)right);
}

int darwin_node_names(const darwin_node *directory, char ***names_out, size_t *count_out) {
    __block char **names = nullptr;
    __block size_t count = 0;
    __block size_t capacity = 0;
    __block bool complete = true;
    int result = darwin_node_ops(directory)->list(directory, ^bool(const char *name, uint8_t) {
        if (count == capacity) {
            size_t next = capacity == 0 ? 64 : capacity * 2;
            char **grown = process_realloc(names, next * sizeof(*names));
            if (grown == nullptr) {
                complete = false;
                return false;
            }
            names = grown;
            capacity = next;
        }
        names[count] = process_strdup(name);
        complete = names[count++] != nullptr;
        return complete;
    });
    int error = result != 0 ? errno : complete ? 0 : ENOMEM;
    if (error != 0) {
        darwin_names_free(names, count);
        return error;
    }
    if (count > 1) {
        qsort(names, count, sizeof(*names), name_order);
    }
    *names_out = names;
    *count_out = count;
    return 0;
}
DARWIN_ENTRY(darwin_node_names)

void darwin_names_free(char **names, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        process_free(names[i]);
    }
    process_free(names);
}
DARWIN_ENTRY(darwin_names_free)
