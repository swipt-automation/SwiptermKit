#include "control/files.h"

#include "shared/files.h"

#include <errno.h>
#include <fcntl.h>
#include <removefile.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int darwin_file_provide(int directory, const char *rel, const void *content, size_t size, mode_t mode) {
    char temporary[PATH_MAX];
    if (snprintf(temporary, sizeof(temporary), "%s.%08x%08x", rel, arc4random(), arc4random()) >= PATH_MAX) {
        return ENAMETOOLONG;
    }
    int fd = openat(directory, temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd < 0) {
        return errno;
    }
    int error = fchmod(fd, mode) == 0 ? darwin_write_all(fd, content, size) : errno;
    close(fd);
    if (error == 0 && renameat(directory, temporary, directory, rel) != 0) {
        error = errno;
    }
    if (error != 0) {
        unlinkat(directory, temporary, 0);
    }
    return error;
}

int darwin_remove_tree(const char *path) {
    return removefile(path, nullptr, REMOVEFILE_RECURSIVE) == 0 || errno == ENOENT ? 0 : errno;
}

// MARK: - Files of a volume

enum { COPY_SIZE = 1 << 20 };

int darwin_node_write(const darwin_node *node, const void *content, size_t size, off_t offset) {
    for (size_t done = 0; done < size;) {
        ssize_t written =
            darwin_node_ops(node)->write_at(node, (const uint8_t *)content + done, size - done, offset + (off_t)done);
        if (written < 0) {
            return errno;
        }
        done += (size_t)written;
    }
    return 0;
}

int darwin_node_fill(const darwin_node *node, int fd, int (^copied)(size_t size)) {
    void *buffer = malloc(COPY_SIZE);
    if (buffer == nullptr) {
        return ENOMEM;
    }
    int error = 0;
    off_t offset = 0;
    for (ssize_t length; error == 0 && (length = read(fd, buffer, COPY_SIZE)) != 0; offset += length) {
        if (length < 0) {
            error = errno;
            break;
        }
        error = darwin_node_write(node, buffer, (size_t)length, offset);
        if (error == 0 && copied != nullptr) {
            error = copied((size_t)length);
        }
    }
    free(buffer);
    return error;
}

int darwin_node_copy(const darwin_node *from, const darwin_node *to, int (^copied)(size_t size)) {
    void *buffer = malloc(COPY_SIZE);
    if (buffer == nullptr) {
        return ENOMEM;
    }
    int error = 0;
    off_t offset = 0;
    for (ssize_t length; error == 0 && (length = darwin_node_ops(from)->read_at(from, buffer, COPY_SIZE, offset)) != 0;
         offset += length) {
        if (length < 0) {
            error = errno;
            break;
        }
        error = darwin_node_write(to, buffer, (size_t)length, offset);
        if (error == 0 && copied != nullptr) {
            error = copied((size_t)length);
        }
    }
    free(buffer);
    return error;
}

int darwin_node_replace(const darwin_node *node, int (^make)(darwin_node *temporary)) {
    if (node->exists && S_ISDIR(node->host.st_mode)) {
        return EISDIR;
    }
    if (darwin_node_is_mount_point(node)) {
        return EBUSY;
    }
    char name[32];
    snprintf(name, sizeof(name), ".swipterm-%08x%08x", arc4random(), arc4random());
    DARWIN_NODE(temporary);
    if (!darwin_node_sibling(node, name, &temporary)) {
        return errno;
    }
    const darwin_volume_ops *ops = darwin_node_ops(node);
    int error = make(&temporary);
    if (error == 0 && ops->rename(&temporary, node, 0) != 0) {
        error = errno;
    }
    if (error != 0 && temporary.exists) {
        ops->remove(&temporary, false);
    }
    return error;
}

static int make_file(darwin_node *node, const darwin_attr *attr, int (^fill)(const darwin_node *file)) {
    return darwin_node_ops(node)->make(node, attr) == 0 ? fill(node) : errno;
}

// A file that is mounted on its own stays the same one.
static int store(const darwin_node *node, const darwin_attr *attr, int (^fill)(const darwin_node *file)) {
    if (node->exists && darwin_node_is_mount_point(node) && S_ISREG(node->host.st_mode)) {
        return darwin_node_ops(node)->truncate(node, 0) == 0 ? fill(node) : errno;
    }
    return darwin_node_replace(node, ^(darwin_node *temporary) { return make_file(temporary, attr, fill); });
}

int darwin_node_store(const darwin_node *node, const darwin_attr *attr, const void *content, size_t size) {
    return store(node, attr, ^(const darwin_node *file) { return darwin_node_write(file, content, size, 0); });
}

int darwin_node_import(const darwin_node *node, const darwin_attr *attr, const char *host_path) {
    int fd = open(host_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return errno;
    }
    int error = ENOTSUP;
    const darwin_volume_ops *ops = darwin_node_ops(node);
    if (ops->host_files) {
        error = darwin_node_replace(
            node, ^(darwin_node *temporary) { return ops->clone(nullptr, fd, temporary, attr, 0) == 0 ? 0 : errno; });
    }
    // The volume can be another one than that of the file.
    if (error != 0) {
        error = store(node, attr, ^(const darwin_node *file) { return darwin_node_fill(file, fd, nullptr); });
    }
    close(fd);
    return error;
}

int darwin_directories_make(darwin_mounts *mounts, const char *path, mode_t mode) {
    char current[DARWIN_PATH_MAX];
    for (const char *end = path;;) {
        end += strspn(end, "/");
        end += strcspn(end, "/");
        if (snprintf(current, sizeof(current), "%.*s", (int)(end - path), path) >= (int)sizeof(current)) {
            return ENAMETOOLONG;
        }
        DARWIN_NODE(node);
        if (!darwin_mounts_resolve(mounts, current, true, &node)) {
            return errno;
        }
        bool last = end[strspn(end, "/")] == '\0';
        if (!node.exists) {
            darwin_attr attr = darwin_node_inherited(&node, S_IFDIR | (mode & ALLPERMS));
            if ((node.mount->options.flags & MNT_RDONLY) != 0) {
                return EROFS;
            }
            if (darwin_node_ops(&node)->make(&node, &attr) != 0) {
                return errno;
            }
        } else if (!S_ISDIR(node.host.st_mode)) {
            return last ? EEXIST : ENOTDIR;
        }
        if (last) {
            return 0;
        }
    }
}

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
            char **grown = realloc(names, next * sizeof(*names));
            if (grown == nullptr) {
                complete = false;
                return false;
            }
            names = grown;
            capacity = next;
        }
        names[count] = strdup(name);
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

void darwin_names_free(char **names, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        free(names[i]);
    }
    free(names);
}

int darwin_node_remove_tree(const darwin_node *node) {
    if (darwin_node_is_mount_point(node)) {
        return EBUSY;
    }
    bool directory = S_ISDIR(node->host.st_mode);
    char **names = nullptr;
    size_t count = 0;
    int error = directory ? darwin_node_names(node, &names, &count) : 0;
    // Directories can be nested deeper than the stack of a thread allows for.
    darwin_node *child = count == 0 ? nullptr : calloc(1, sizeof(*child));
    if (count != 0 && child == nullptr) {
        error = ENOMEM;
    }
    for (size_t i = 0; error == 0 && i < count; ++i) {
        error = !darwin_node_child(node, names[i], child) ? errno : child->exists ? darwin_node_remove_tree(child) : 0;
    }
    if (child != nullptr) {
        darwin_node_release(child);
        free(child);
    }
    darwin_names_free(names, count);
    if (error == 0 && darwin_node_ops(node)->remove(node, directory) != 0 && errno != ENOENT) {
        error = errno;
    }
    return error;
}
