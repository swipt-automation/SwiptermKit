#include "control/system.h"

#include "control/data.h"
#include "control/files.h"
#include "control/mount.h"
#include "control/server.h"
#include "shared/container.h"
#include "shared/metadata.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int mount_devices(darwin_container *container, int root) {
    if (symlinkat("fd/0", root, "dev/stdin") != 0 || symlinkat("fd/1", root, "dev/stdout") != 0 ||
        symlinkat("fd/2", root, "dev/stderr") != 0) {
        return errno;
    }
    if (mkdirat(container->run_lock, "fd", 0555) != 0) {
        return errno;
    }
    char directory[PATH_MAX];
    if (snprintf(directory, sizeof(directory), "%s/fd", container->run_path) >= PATH_MAX) {
        return ENAMETOOLONG;
    }
    darwin_mount_options fd_options = {
        .flags = MNT_NOSUID | MNT_IGNORE_OWNERSHIP,
        .metadata = DARWIN_METADATA_NONE,
        .fd_directory = DARWIN_FD_DIR_PROCESS,
    };
    int code = darwin_mount_add(container, directory, "/dev/fd", &fd_options);
    if (code != 0) {
        return code;
    }
    static const char *const paths[] = {
        "/dev/null", "/dev/ptmx", "/dev/random", "/dev/tty", "/dev/urandom", "/dev/zero",
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
        const char *path = paths[i];
        darwin_mount_options options = {
            .flags = MNT_NOSUID,
            .metadata = DARWIN_METADATA_NONE,
        };
        if (strcmp(path, "/dev/tty") == 0) {
            options.flags |= MNT_IGNORE_OWNERSHIP;
        }
        code = darwin_mount_add(container, path, path, &options);
        if (code != 0) {
            return code;
        }
    }
    return 0;
}

static int mount_root(darwin_container *container, int root, const char *root_path) {
    darwin_mount_options root_options = {
        .flags = MNT_RDONLY,
        .metadata = DARWIN_METADATA_MANIFEST,
        .mount_points = true,
    };
    int code = darwin_mount_add(container, root_path, "/", &root_options);
    if (code != 0) {
        return code;
    }
    const darwin_manifest *manifest = container->vfs.manifest;
    const char *strings = (const char *)&manifest->entries[manifest->count];
    for (uint32_t i = 0; i < manifest->count; ++i) {
        const darwin_manifest_entry *entry = &manifest->entries[i];
        const char *name = strings + entry->path;
        if (*name == '\0' || strchr(name, '/') != nullptr) {
            continue;
        }
        char host[PATH_MAX];
        if (snprintf(host, sizeof(host), "%s/%s", container->system_path, name) >= PATH_MAX) {
            return ENAMETOOLONG;
        }
        if (S_ISLNK(entry->mode)) {
            code = darwin_link_copy(host, root, name);
        } else if (mkdirat(root, name, 0755) != 0) {
            return errno;
        } else if (strcmp(name, "dev") == 0) {
            code = mount_devices(container, root);
        } else {
            char guest[PATH_MAX];
            snprintf(guest, sizeof(guest), "/%s", name);
            darwin_mount_options options = {
                .flags = MNT_RDONLY,
                .metadata = DARWIN_METADATA_MANIFEST,
                .manifest_prefix = name,
                .root_volume = true,
            };
            code = darwin_mount_add(container, host, guest, &options);
        }
        if (code != 0) {
            return code;
        }
    }
    return 0;
}

static int mount_firmlinks(darwin_container *container) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/usr/share/firmlinks", container->system_path) >= PATH_MAX) {
        return ENAMETOOLONG;
    }
    FILE *file = fopen(path, "re");
    if (file == nullptr) {
        return errno;
    }
    darwin_mount_options options = {
        .metadata = DARWIN_METADATA_XATTR,
        .owner = DARWIN_DATA_OWNER,
        .group = DARWIN_DATA_GROUP,
    };
    int code = 0;
    char *line = nullptr;
    size_t capacity = 0;
    while (code == 0 && getline(&line, &capacity, file) > 0) {
        char *relative = strchr(line, '\t');
        if (line[0] != '/' || relative == nullptr) {
            code = EINVAL;
            break;
        }
        *relative++ = '\0';
        relative[strcspn(relative, "\n")] = '\0';
        if (snprintf(path, sizeof(path), "%s/%s", container->data_path, relative) >= PATH_MAX) {
            code = ENAMETOOLONG;
            break;
        }
        code = darwin_mount_add(container, path, line, &options);
    }
    if (code == 0 && ferror(file)) {
        code = EIO;
    }
    free(line);
    fclose(file);
    return code;
}

static int mount_identity(darwin_container *container) {
    static const char *const names[] = {"SystemVersion.plist", "SystemVersionCompat.plist"};
    if (mkdirat(container->run_lock, "identity", 0700) != 0) {
        return errno;
    }
    darwin_mount_options options = {
        .flags = MNT_RDONLY,
        .metadata = DARWIN_METADATA_NONE,
        .root_volume = true,
    };
    int code = 0;
    for (size_t i = 0; code == 0 && i < sizeof(names) / sizeof(names[0]); ++i) {
        char relative[NAME_MAX];
        char host[PATH_MAX];
        char guest[PATH_MAX];
        snprintf(relative, sizeof(relative), "identity/%s", names[i]);
        snprintf(guest, sizeof(guest), "/System/Library/CoreServices/%s", names[i]);
        if (snprintf(host, sizeof(host), "%s/%s", container->run_path, relative) >= PATH_MAX) {
            return ENAMETOOLONG;
        }
        const char *content = darwin_system_version_plist(i != 0);
        code = darwin_file_provide(container->run_lock, relative, content, strlen(content), 0644);
        if (code == 0) {
            code = darwin_mount_add(container, host, guest, &options);
        }
    }
    return code;
}

int darwin_system_mount(darwin_container *container, char **error_message) {
    int code = darwin_data_prepare(container, error_message);
    if (code != 0) {
        return code;
    }
    char root_path[PATH_MAX];
    if (snprintf(root_path, sizeof(root_path), "%s/root", container->run_path) >= PATH_MAX) {
        return darwin_path_error(error_message, container->run_path, ENAMETOOLONG);
    }
    if (mkdirat(container->run_lock, "root", 0755) != 0) {
        return darwin_path_error(error_message, root_path, errno);
    }
    int root = openat(container->run_lock, "root", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (root < 0) {
        return darwin_path_error(error_message, root_path, errno);
    }
    code = mount_root(container, root, root_path);
    close(root);
    if (code != 0) {
        return darwin_path_error(error_message, root_path, code);
    }
    code = mount_firmlinks(container);
    if (code != 0) {
        return darwin_path_error(error_message, "firmlinks", code);
    }
    code = mount_identity(container);
    if (code != 0) {
        return darwin_path_error(error_message, "identity", code);
    }
    code = darwin_storage_mount(container);
    if (code) {
        return darwin_path_error(error_message, "storage", code);
    }
    code = darwin_mounts_publish(container);
    return code == 0 ? 0 : darwin_path_error(error_message, "mounts", code);
}
