#include "control/files.h"

#include "shared/files.h"
#include "shared/log.h"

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

int darwin_link_copy(const char *source, int directory, const char *name) {
    char target[PATH_MAX];
    ssize_t length = readlink(source, target, sizeof(target) - 1);
    if (length < 0) {
        return errno;
    }
    target[length] = '\0';
    return symlinkat(target, directory, name) == 0 ? 0 : errno;
}

int darwin_remove_tree(const char *path) {
    return removefile(path, nullptr, REMOVEFILE_RECURSIVE) == 0 || errno == ENOENT ? 0 : errno;
}

int darwin_path_error(char **error_message, const char *path, int error) {
    darwin_set_error(error_message, "%s: %s", path, strerror(error));
    return error;
}
