#pragma once

#include "shared/namespace.h"

#include <sys/attr.h>
#include <time.h>

// One step of resolving a path.
typedef struct {
    // Whether the node still describes the directory that contains the file, on the same mount. Otherwise the file is
    // the one at `rel` of the mount.
    bool from_parent;
    bool last;
    // Whether the caller is about to make the last file, so that it does not matter yet whether it exists.
    bool creating;
    bool link;
    char target[DARWIN_PATH_MAX];
    directory_entry *directory;
    int base_fd;
    size_t base_offset;
    bool has_base_fd;
} darwin_walk;

typedef struct {
    int protection_class;
    int flags;
} darwin_protection;

// What the files of a mount are on. This is the only way to them, for programs and for the app alike. The operations
// return -1 with errno on failure, and leave permissions, the sandbox and read-only mounts to the caller. `fd` is the
// descriptor that the file was reached through, or -1. Where a process has no use for an operation it is NULL.
struct darwin_volume_ops {
    // Whether the `host` of a mount is a path of the host.
    bool host_files;
    int (*attach)(darwin_mount *mount, char **error_message);
    int (*find)(darwin_node *node, darwin_walk *walk);

    // Completes the attributes, unlike `node->host`.
    int (*stat)(const darwin_node *node, int fd, struct stat *info);
    int (*set_attr)(const darwin_node *node, int fd, const darwin_attr *attr);
    int (*set_times)(const darwin_node *node, int fd, const struct timespec times[2]);
    int (*set_flags)(const darwin_node *node, int fd, uint32_t flags);
    // The paths in the result are those of the volume where the host has the file, and otherwise those of the
    // container.
    int (*get_attributes)(const darwin_node *node, int fd, struct attrlist *list, void *buffer, size_t size,
                          uint32_t options);
    int (*set_attributes)(const darwin_node *node, int fd, struct attrlist *list, void *buffer, size_t size,
                          uint32_t options);
    long (*pathconf)(const darwin_node *node, int fd, int name);
    int (*statfs)(const darwin_mount *mount, struct statfs *info);

    // They hide what the volume itself keeps in extended attributes.
    ssize_t (*getxattr)(const darwin_node *node, int fd, const char *name, void *value, size_t size, uint32_t position,
                        int options);
    int (*setxattr)(const darwin_node *node, int fd, const char *name, const void *value, size_t size,
                    uint32_t position, int options);
    int (*removexattr)(const darwin_node *node, int fd, const char *name, int options);
    ssize_t (*listxattr)(const darwin_node *node, int fd, char *names, size_t size, int options);

    ssize_t (*read_at)(const darwin_node *node, void *buffer, size_t size, off_t offset);
    ssize_t (*write_at)(const darwin_node *node, const void *buffer, size_t size, off_t offset);
    ssize_t (*append)(const darwin_node *node, const void *buffer, size_t size);
    int (*truncate)(const darwin_node *node, off_t size);
    // Calls `locked` with an exclusive lock on the file from `start` on, as programs take with F_SETLKW.
    int (*lock)(const darwin_node *node, off_t start, void (^locked)(void));
    ssize_t (*readlink)(const darwin_node *node, int fd, char *target, size_t size);
    // Calls `entry` with the names in the directory, but without "." and "..", until it returns false.
    int (*list)(const darwin_node *node, bool (^entry)(const char *name, uint8_t type));

    // Make the file that the node names, which does not exist, and complete the node. The mode has the type. `make`
    // makes regular files, directories and pipes.
    int (*make)(darwin_node *node, const darwin_attr *attr);
    // `bind` gets the host path for the socket.
    int (*make_socket)(darwin_node *node, const darwin_attr *attr, int (^bind)(const char *host));
    int (*symlink)(darwin_node *node, const char *target, const darwin_attr *attr);
    // Both nodes are on volumes of the same device.
    int (*link)(const darwin_node *from, const darwin_node *to);
    int (*clone)(const darwin_node *from, int fd, darwin_node *to, const darwin_attr *attr, uint32_t flags);
    int (*rename)(const darwin_node *from, const darwin_node *to, unsigned flags);
    int (*remove)(const darwin_node *node, bool directory);

    // Return a descriptor for the program, which can be one that only this process knows.
    int (*open)(const darwin_node *node, int flags, const darwin_protection *protection);
    int (*create)(darwin_node *node, int flags, const darwin_attr *attr, const darwin_protection *protection);

    // Fails with ENOTSUP when the host has no such file.
    int (*host_path)(const darwin_node *node, char host[PATH_MAX]);
    // Gives host code a host file with the content of the file, until `release`. What it writes there reaches the
    // file, for which it has to ask with `writable`.
    int (*materialize)(const darwin_node *node, bool writable, char host[PATH_MAX]);
    void (*release)(const darwin_node *node, bool writable);
    // The host path of a socket.
    int (*endpoint)(const darwin_node *node, char host[PATH_MAX]);
    int (*path_of_inode)(const darwin_mounts *mounts, const darwin_mount *mount, uint64_t inode,
                         char guest[DARWIN_PATH_MAX]);
};

extern const darwin_volume_ops darwin_host_volume;
// Its implementation differs between the app, which has the image, and the programs, which ask the app.
extern const darwin_volume_ops darwin_image_volume;

// Reads the `image` of a mount.
typedef struct {
    int (*lookup)(void *image, apfs_ino_t dir, const char *name, size_t length, apfs_ino_t *ino, uint8_t *type,
                  apfs_stat *stat);
    int (*getattr)(void *image, apfs_ino_t ino, apfs_stat *stat);
} darwin_image_reader;

int darwin_image_find(darwin_node *node, darwin_walk *walk, const darwin_image_reader *reader);
// Completes the node with what is known about its file.
void darwin_image_found(darwin_node *node, const apfs_stat *stat);
// Return APFS_SETATTR_* for the times of utimensat(2), which they put into `stat`, and APFS_RENAME_* for the flags of
// renameatx_np(2).
uint32_t darwin_image_times(const struct timespec times[2], apfs_stat *stat);
uint32_t darwin_image_rename_flags(unsigned flags);

static inline uint64_t darwin_image_time(struct timespec time) {
    return time.tv_sec < 0 ? 0 : (uint64_t)time.tv_sec * 1000000000 + (uint64_t)time.tv_nsec;
}

// A file that is not in the container has no mount, and the host has it.
static inline const darwin_volume_ops *darwin_node_ops(const darwin_node *node) {
    return node->mount == nullptr ? &darwin_host_volume : node->mount->ops;
}

// The operations for what is above the kernel layer, which `darwin_node_ops` does not serve.
int darwin_node_fstat(const darwin_node *node, int fd, struct stat *info);
int darwin_node_set_attr(const darwin_node *node, int fd, const darwin_attr *attr);
int darwin_node_set_times(const darwin_node *node, int fd, const struct timespec times[2]);
int darwin_node_set_flags(const darwin_node *node, int fd, uint32_t flags);
ssize_t darwin_node_getxattr(const darwin_node *node, int fd, const char *name, void *value, size_t size);
int darwin_node_setxattr(const darwin_node *node, int fd, const char *name, const void *value, size_t size);
ssize_t darwin_node_listxattr(const darwin_node *node, int fd, char *names, size_t size);
ssize_t darwin_node_read(const darwin_node *node, void *buffer, size_t size, off_t offset);
ssize_t darwin_node_readlink(const darwin_node *node, char *target, size_t size);
int darwin_node_make(darwin_node *node, const darwin_attr *attr);
int darwin_node_open(const darwin_node *node, int flags);
int darwin_node_host_path(const darwin_node *node, char host[PATH_MAX]);
int darwin_node_materialize(const darwin_node *node, bool writable, char host[PATH_MAX]);
void darwin_node_dematerialize(const darwin_node *node, bool writable);
// Lists what a directory contains in the order of the names, until darwin_names_free. Returns an error code.
int darwin_node_names(const darwin_node *directory, char ***names, size_t *count);
void darwin_names_free(char **names, size_t count);
