#include "control/system.h"

#include "control/data.h"
#include "control/files.h"
#include "control/mount.h"
#include "shared/container.h"
#include "shared/log.h"
#include "shared/metadata.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Workers provide the terminals themselves, whose devices the sandbox of an app extension does not let them open.
static int terminal_placeholder(darwin_container *container, const char *name, char host[PATH_MAX],
                                char **error_message) {
    if (snprintf(host, PATH_MAX, "%s/%s", container->run_path, name) >= PATH_MAX) {
        return darwin_error(error_message, "create", host, ENAMETOOLONG);
    }
    int fd = openat(container->run_lock, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        return darwin_error(error_message, "create", host, errno);
    }
    close(fd);
    return 0;
}

static int mount_devices(darwin_container *container, int root, char **error_message) {
    if (symlinkat("fd/0", root, "dev/stdin") != 0 || symlinkat("fd/1", root, "dev/stdout") != 0 ||
        symlinkat("fd/2", root, "dev/stderr") != 0) {
        return darwin_error(error_message, "create", "/dev/std*", errno);
    }
    char directory[PATH_MAX];
    if (snprintf(directory, sizeof(directory), "%s/fd", container->run_path) >= PATH_MAX) {
        return darwin_error(error_message, "create", directory, ENAMETOOLONG);
    }
    if (mkdirat(container->run_lock, "fd", 0555) != 0) {
        return darwin_error(error_message, "create", directory, errno);
    }
    darwin_mount_options fd_options = {
        .flags = MNT_NOSUID | MNT_IGNORE_OWNERSHIP,
        .metadata = DARWIN_METADATA_NONE,
        .fd_directory = DARWIN_FD_DIR_PROCESS,
    };
    int code = darwin_mount_add(container, directory, "/dev/fd", &fd_options, error_message);
    if (code != 0) {
        return code;
    }

    static const struct {
        const char *path;
        uint32_t flags;
        bool terminal;
        bool console;
    } devices[] = {
        {.path = "/dev/console", .console = true},
        {.path = "/dev/null"},
        {.path = "/dev/ptmx", .terminal = true},
        {.path = "/dev/random"},
        {.path = "/dev/tty", .flags = MNT_IGNORE_OWNERSHIP, .terminal = true},
        {.path = "/dev/urandom"},
        {.path = "/dev/zero"},
    };

    for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); ++i) {
        const char *path = devices[i].path;
        const char *host = path;
        char placeholder[PATH_MAX];
        if (devices[i].console || (container->backend != nullptr && devices[i].terminal)) {
            code = terminal_placeholder(container, strrchr(path, '/') + 1, placeholder, error_message);
            if (code != 0) {
                return code;
            }
            host = placeholder;
        }
        darwin_mount_options options = {
            .flags = MNT_NOSUID | devices[i].flags,
            .metadata = DARWIN_METADATA_NONE,
            // The console belongs to the user who logged in.
            .owner = devices[i].console ? DARWIN_DATA_OWNER : 0,
            .group = devices[i].console ? DARWIN_DATA_GROUP : 0,
        };
        code = darwin_mount_add(container, host, path, &options, error_message);
        if (code != 0) {
            return code;
        }
    }
    return 0;
}

static int mount_root(darwin_container *container, int root, const char *root_path, char **error_message) {
    darwin_mount_options root_options = {
        .flags = MNT_RDONLY,
        .metadata = DARWIN_METADATA_MANIFEST,
        .mount_points = true,
    };
    int code = darwin_mount_add(container, root_path, "/", &root_options, error_message);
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
            return darwin_error(error_message, "mount", host, ENAMETOOLONG);
        }
        if (S_ISLNK(entry->mode)) {
            code = darwin_error(error_message, "copy the link", host, darwin_link_copy(host, root, name));
        } else if (mkdirat(root, name, 0755) != 0) {
            snprintf(host, sizeof(host), "%s/%s", root_path, name);
            return darwin_error(error_message, "create", host, errno);
        } else if (strcmp(name, "dev") == 0) {
            code = mount_devices(container, root, error_message);
        } else {
            char guest[PATH_MAX];
            snprintf(guest, sizeof(guest), "/%s", name);
            darwin_mount_options options = {
                .flags = MNT_RDONLY,
                .metadata = DARWIN_METADATA_MANIFEST,
                .manifest_prefix = name,
                .volume = "",
            };
            code = darwin_mount_add(container, host, guest, &options, error_message);
        }
        if (code != 0) {
            return code;
        }
    }
    return 0;
}

static int mount_firmlinks(darwin_container *container, char **error_message) {
    char list[PATH_MAX];
    if (snprintf(list, sizeof(list), "%s/usr/share/firmlinks", container->system_path) >= PATH_MAX) {
        return darwin_error(error_message, "open", list, ENAMETOOLONG);
    }
    FILE *file = fopen(list, "re");
    if (file == nullptr) {
        return darwin_error(error_message, "open", list, errno);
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
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s%s%s", container->data_path, *relative == '\0' ? "" : "/", relative) >=
            PATH_MAX) {
            code = darwin_error(error_message, "mount", path, ENAMETOOLONG);
            break;
        }
        code = darwin_mount_add(container, path, line, &options, error_message);
        // The list starts with the volume.
        if (strcmp(line, DARWIN_DATA_VOLUME) == 0) {
            options.volume = DARWIN_DATA_VOLUME;
        }
    }
    if (code == 0 && ferror(file)) {
        code = EIO;
    }
    free(line);
    fclose(file);
    return darwin_error(error_message, "read", list, code);
}

static int mount_identity(darwin_container *container, char **error_message) {
    static const char *const names[] = {"SystemVersion.plist", "SystemVersionCompat.plist"};
    if (mkdirat(container->run_lock, "identity", 0700) != 0) {
        return darwin_error(error_message, "create the identity in", container->run_path, errno);
    }
    darwin_mount_options options = {
        .flags = MNT_RDONLY,
        .metadata = DARWIN_METADATA_NONE,
        .volume = "",
    };
    char digest[DARWIN_SYSTEM_DIGEST_SIZE];
    int code = darwin_error(error_message, "read the digest of", container->system_path,
                            darwin_system_digest(container, digest));
    for (size_t i = 0; code == 0 && i < sizeof(names) / sizeof(names[0]); ++i) {
        char relative[NAME_MAX];
        char host[PATH_MAX];
        char guest[PATH_MAX];
        snprintf(relative, sizeof(relative), "identity/%s", names[i]);
        snprintf(guest, sizeof(guest), "/System/Library/CoreServices/%s", names[i]);
        if (snprintf(host, sizeof(host), "%s/%s", container->run_path, relative) >= PATH_MAX) {
            return darwin_error(error_message, "write", host, ENAMETOOLONG);
        }
        const char *content = darwin_system_version_plist(digest, i != 0);
        code = darwin_error(error_message, "write", host,
                            darwin_file_provide(container->run_lock, relative, content, strlen(content), 0644));
        if (code == 0) {
            code = darwin_mount_add(container, host, guest, &options, error_message);
        }
    }
    return code;
}

// Only iOS has them. The base system links the alert sounds of macOS to them.
static int mount_sounds(darwin_container *container, char **error_message) {
    static const char path[] = "/System/Library/Audio/UISounds";
    if (access(path, F_OK) != 0) {
        return 0;
    }
    darwin_mount_options options = {
        .flags = MNT_RDONLY,
        .metadata = DARWIN_METADATA_NONE,
        .volume = "",
    };
    return darwin_mount_add(container, path, path, &options, error_message);
}

int darwin_system_mount(darwin_container *container, char **error_message) {
    int code = darwin_data_prepare(container, error_message);
    if (code != 0) {
        return code;
    }
    char root_path[PATH_MAX];
    if (snprintf(root_path, sizeof(root_path), "%s/root", container->run_path) >= PATH_MAX) {
        return darwin_error(error_message, "create", root_path, ENAMETOOLONG);
    }
    if (mkdirat(container->run_lock, "root", 0755) != 0) {
        return darwin_error(error_message, "create", root_path, errno);
    }
    int root = openat(container->run_lock, "root", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (root < 0) {
        return darwin_error(error_message, "open", root_path, errno);
    }
    code = mount_root(container, root, root_path, error_message);
    close(root);
    return code ?: mount_firmlinks(container, error_message) ?: mount_identity(container, error_message)
                       ?: mount_sounds(container, error_message) ?: darwin_mounts_publish(container, error_message);
}
