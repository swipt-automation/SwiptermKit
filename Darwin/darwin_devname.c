#include "darwin_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

int shim_lstat(const char *path, struct stat *info);

typedef struct {
    char **names;
    size_t count;
    size_t capacity;
} name_list;

static void collect_name(void *context, const char *name, uint8_t type, ino_t inode) {
    (void)type;
    (void)inode;
    name_list *list = context;
    if (list->count == list->capacity) {
        list->capacity = list->capacity == 0 ? 32 : list->capacity * 2;
        list->names = realloc(list->names, list->capacity * sizeof(char *));
    }
    list->names[list->count++] = strdup(name);
}

// Apple's Libc finds the name by reading /dev and comparing what lstat(2) reports for each entry.
char *shim_devname_r(dev_t dev, mode_t type, char *buffer, int length) {
    darwin_process *process = darwin_process_current();
    darwin_node node;
    if (!darwin_node_resolve_at(process, AT_FDCWD, "/dev", true, &node)) {
        return nullptr;
    }
    darwin_file *directory = darwin_node_open(process, &node, O_RDONLY | O_DIRECTORY, 0);
    if (directory == nullptr) {
        return nullptr;
    }
    name_list list = {};
    bool listed = darwin_directory_list(process, directory, collect_name, &list);
    darwin_file_release(directory);
    char *found = nullptr;
    for (size_t index = 0; listed && index < list.count && found == nullptr; ++index) {
        char path[sizeof("/dev/") + MAXNAMLEN];
        snprintf(path, sizeof(path), "/dev/%s", list.names[index]);
        struct stat info;
        if (shim_lstat(path, &info) != 0 || info.st_rdev != dev || (info.st_mode & S_IFMT) != type) {
            continue;
        }
        if (strlen(list.names[index]) + 1 > (size_t)length) {
            break;
        }
        strcpy(buffer, list.names[index]);
        found = buffer;
    }
    for (size_t index = 0; index < list.count; ++index) {
        free(list.names[index]);
    }
    free(list.names);
    return found;
}
DARWIN_SHIM(devname_r)

char *shim_devname(dev_t dev, mode_t type) {
    static _Thread_local char buffer[MAXNAMLEN];
    return shim_devname_r(dev, type, buffer, sizeof(buffer));
}
DARWIN_SHIM(devname)
