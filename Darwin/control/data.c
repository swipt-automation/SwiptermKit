#include "control/data.h"

#include "control/files.h"
#include "control/system.h"
#include "shared/container.h"
#include "shared/log.h"
#include "shared/metadata.h"

#include <CommonCrypto/CommonDigest.h>
#include <copyfile.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

int darwin_data_lock(const char *path) {
    int code = mkpath_np(path, 0755);
    if (code != 0 && code != EEXIST) {
        errno = code;
        return -1;
    }
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0) {
        code = errno;
        close(fd);
        errno = code;
        return -1;
    }
    return fd;
}

int darwin_data_mount_open(const char *data_path, darwin_mount *mount, char **error_message) {
    char host[PATH_MAX];
    *mount = (darwin_mount){.fd = -1};
    if (realpath(data_path, host) == nullptr) {
        return darwin_error(error_message, "resolve", data_path, errno);
    }
    *mount = (darwin_mount){
        .fd = -1,
        .host = strdup(host),
        .host_length = strlen(host),
        .directory = true,
        .guest = strdup(""),
        .options = {.metadata = DARWIN_METADATA_XATTR, .owner = DARWIN_DATA_OWNER, .group = DARWIN_DATA_GROUP},
    };
    return darwin_mount_open(mount, error_message);
}

void darwin_data_mount_close(darwin_mount *mount) {
    if (mount->fd >= 0) {
        close(mount->fd);
    }
    free((char *)mount->guest);
    free((char *)mount->host);
    darwin_meta_cache_free(mount->metadata_cache);
}

int swipterm_darwin_data_set_attributes(const char *data_path, const char *path, uid_t uid, gid_t gid, mode_t mode) {
    darwin_mount mount;
    struct stat info;
    int error = darwin_data_mount_open(data_path, &mount, nullptr);
    if (error == 0 && fstatat(mount.fd, path, &info, AT_SYMLINK_NOFOLLOW) != 0) {
        error = errno;
    }
    if (error == 0) {
        darwin_attr attr = {.uid = uid, .gid = gid, .mode = (info.st_mode & S_IFMT) | (mode & ~S_IFMT)};
        error = darwin_meta_set(&mount, -1, path, &info, &attr) == 0 ? 0 : errno;
    }
    darwin_data_mount_close(&mount);
    return error;
}

int swipterm_darwin_data_get_attributes(const char *data_path, const char *path, uid_t *uid, gid_t *gid, mode_t *mode) {
    darwin_mount mount;
    struct stat info;
    int error = darwin_data_mount_open(data_path, &mount, nullptr);
    if (error == 0 && fstatat(mount.fd, path, &info, AT_SYMLINK_NOFOLLOW) != 0) {
        error = errno;
    }
    if (error == 0) {
        darwin_attr attr;
        darwin_meta_get(&mount, -1, path, &info, &attr);
        *uid = attr.uid;
        *gid = attr.gid;
        *mode = attr.mode;
    }
    darwin_data_mount_close(&mount);
    return error;
}

// MARK: - Template

static const char template_root[] = "System/Library/Templates/Data/";
static const char template_state_name[] = ".swipterm-template";

typedef char sha256_digest[2 * CC_SHA256_DIGEST_LENGTH + 1];

typedef struct {
    FILE *file;
    char *line;
    size_t capacity;
    const char *path;
} template_state;

static const char *state_find(template_state *state, const char *relative) {
    if (state->file == nullptr) {
        return nullptr;
    }
    while (state->path == nullptr || strcmp(state->path, relative) < 0) {
        ssize_t length = getline(&state->line, &state->capacity, state->file);
        if (length < 0) {
            return nullptr;
        }
        if (length <= (ssize_t)sizeof(sha256_digest) || state->line[sizeof(sha256_digest) - 1] != ' ') {
            state->path = nullptr;
            continue;
        }
        if (state->line[length - 1] == '\n') {
            state->line[length - 1] = '\0';
        }
        state->line[sizeof(sha256_digest) - 1] = '\0';
        state->path = state->line + sizeof(sha256_digest);
    }
    return !strcmp(state->path, relative) ? state->line : nullptr;
}

static int node_digest(const char *path, mode_t mode, sha256_digest digest) {
    struct stat info;
    if (lstat(path, &info) != 0) {
        return errno;
    }
    if ((info.st_mode & S_IFMT) != (mode & S_IFMT)) {
        return EEXIST;
    }
    CC_SHA256_CTX context;
    CC_SHA256_Init(&context);
    if (S_ISLNK(info.st_mode)) {
        char target[PATH_MAX];
        ssize_t length = readlink(path, target, sizeof(target));
        if (length < 0) {
            return errno;
        }
        CC_SHA256_Update(&context, target, (CC_LONG)length);
    } else {
        int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            return errno;
        }
        uint8_t buffer[16384];
        ssize_t length;
        while ((length = read(fd, buffer, sizeof(buffer))) > 0) {
            CC_SHA256_Update(&context, buffer, (CC_LONG)length);
        }
        int error = length < 0 ? errno : 0;
        close(fd);
        if (error != 0) {
            return error;
        }
    }
    uint8_t bytes[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(bytes, &context);
    for (size_t index = 0; index < sizeof(bytes); ++index) {
        snprintf(digest + 2 * index, 3, "%02x", bytes[index]);
    }
    return 0;
}

static int install_node(darwin_container *container, const darwin_manifest_entry *entry, const char *from,
                        const char *relative) {
    int data = container->data_lock;
    char temporary[32];
    snprintf(temporary, sizeof(temporary), ".swipterm-%08x%08x", arc4random(), arc4random());
    if (S_ISLNK(entry->mode)) {
        int code = darwin_link_copy(from, data, temporary);
        if (code != 0) {
            return code;
        }
    } else {
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/%s", container->data_path, temporary) >= PATH_MAX) {
            return ENAMETOOLONG;
        }
        if (copyfile(from, path, nullptr, COPYFILE_DATA | COPYFILE_EXCL) != 0) {
            return errno;
        }
    }
    int code = swipterm_darwin_data_set_attributes(container->data_path, temporary, entry->uid, entry->gid,
                                                   entry->mode & ALLPERMS);
    if (code == 0 && renameat(data, temporary, data, relative) != 0) {
        code = errno;
    }
    if (code != 0) {
        unlinkat(data, temporary, 0);
    }
    return code;
}

static int merge_entry(darwin_container *container, const darwin_manifest_entry *entry, const char *path,
                       template_state *previous, FILE *next) {
    const char *relative = path + sizeof(template_root) - 1;
    if (S_ISDIR(entry->mode)) {
        struct stat info;
        if (fstatat(container->data_lock, relative, &info, AT_SYMLINK_NOFOLLOW) == 0) {
            return S_ISDIR(info.st_mode) ? 0 : ENOTDIR;
        }
        if (errno != ENOENT || mkdirat(container->data_lock, relative, 0755) != 0) {
            return errno;
        }
        return swipterm_darwin_data_set_attributes(container->data_path, relative, entry->uid, entry->gid,
                                                   entry->mode & ALLPERMS);
    }
    char from[PATH_MAX];
    char to[PATH_MAX];
    if (snprintf(from, sizeof(from), "%s/%s", container->system_path, path) >= PATH_MAX ||
        snprintf(to, sizeof(to), "%s/%s", container->data_path, relative) >= PATH_MAX) {
        return ENAMETOOLONG;
    }
    sha256_digest wanted;
    int code = node_digest(from, entry->mode, wanted);
    if (code != 0) {
        return code;
    }
    const char *record = state_find(previous, relative);
    sha256_digest current;
    int found = node_digest(to, entry->mode, current);
    if (found == 0 && !strcmp(current, wanted)) {
        record = wanted;
    } else if ((found == ENOENT && record == nullptr) ||
               (found == 0 && record != nullptr && !strcmp(current, record))) {
        code = install_node(container, entry, from, relative);
        if (code != 0) {
            return code;
        }
        record = wanted;
    } else if (found != 0 && found != ENOENT && found != EEXIST) {
        return found;
    }
    if (record != nullptr && fprintf(next, "%s %s\n", record, relative) < 0) {
        return errno;
    }
    return 0;
}

int darwin_data_prepare(darwin_container *container, char **error_message) {
    char digest[DARWIN_SYSTEM_DIGEST_SIZE];
    int code = darwin_system_digest(container, digest);
    if (code != 0) {
        return darwin_error(error_message, "read the digest of", container->system_path, code);
    }
    int data = container->data_lock;
    template_state previous = {};
    int fd = openat(data, template_state_name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd >= 0) {
        previous.file = fdopen(fd, "r");
        if (previous.file == nullptr) {
            code = errno;
            close(fd);
            return darwin_error(error_message, "open", template_state_name, code);
        }
        ssize_t length = getline(&previous.line, &previous.capacity, previous.file);
        size_t digest_length = strlen(digest);
        if (length == (ssize_t)digest_length + 1 && previous.line[digest_length] == '\n' &&
            memcmp(previous.line, digest, digest_length) == 0) {
            fclose(previous.file);
            free(previous.line);
            return 0;
        }
        rewind(previous.file);
    } else if (errno != ENOENT) {
        return darwin_error(error_message, "open", template_state_name, errno);
    }
    char temporary[] = ".swipterm-template.XXXXXX";
    fd = mkostempsat_np(data, temporary, 0, O_CLOEXEC);
    FILE *next = fd < 0 ? nullptr : fdopen(fd, "w");
    code = next == nullptr || fprintf(next, "%s\n", digest) < 0 ? errno : 0;
    const char *failed = template_state_name;
    const darwin_manifest *manifest = container->vfs.manifest;
    const char *strings = (const char *)&manifest->entries[manifest->count];
    for (uint32_t i = 0; code == 0 && i < manifest->count; ++i) {
        const darwin_manifest_entry *entry = &manifest->entries[i];
        const char *path = strings + entry->path;
        if (strncmp(path, template_root, sizeof(template_root) - 1) == 0) {
            code = merge_entry(container, entry, path, &previous, next);
            if (code != 0) {
                failed = path;
            }
        }
    }
    if (previous.file != nullptr) {
        if (code == 0 && ferror(previous.file)) {
            code = EIO;
        }
        fclose(previous.file);
    }
    free(previous.line);
    if (next != nullptr) {
        if (fclose(next) != 0 && code == 0) {
            code = errno;
        }
    } else if (fd >= 0) {
        close(fd);
    }
    if (code == 0 && renameat(data, temporary, data, template_state_name) != 0) {
        code = errno;
    }
    if (code != 0) {
        if (fd >= 0) {
            unlinkat(data, temporary, 0);
        }
        return darwin_error(error_message, "install", failed, code);
    }
    return 0;
}

// MARK: - Users

static int sudoers_nopasswd(darwin_container *container, const char *name) {
    char relative[PATH_MAX];
    char rule[NAME_MAX + 32];
    snprintf(relative, sizeof(relative), "private/etc/sudoers.d/%s", name);
    int length = snprintf(rule, sizeof(rule), "%s\tALL = (ALL) NOPASSWD: ALL\n", name);
    int code = darwin_file_provide(container->data_lock, relative, rule, (size_t)length, 0600);
    if (code != 0) {
        return code;
    }
    return swipterm_darwin_data_set_attributes(container->data_path, relative, 0, 0, 0440);
}

int swipterm_darwin_data_create_home(const char *data_path, const char *path, uid_t uid, gid_t gid,
                                     char **error_message) {
    char full[PATH_MAX];
    if (snprintf(full, sizeof(full), "%s/%s", data_path, path) >= PATH_MAX) {
        return darwin_error(error_message, "create", path, ENAMETOOLONG);
    }
    if (mkdir(full, 0750) != 0 && errno != EEXIST) {
        return darwin_error(error_message, "create", full, errno);
    }
    return darwin_error(error_message, "set the owner of", full,
                        swipterm_darwin_data_set_attributes(data_path, path, uid, gid, 0750));
}

int swipterm_darwin_data_create_user(const char *system_path, const char *data_path, const char *name,
                                     const char *real_name, uid_t uid, gid_t primary_gid, const char *home,
                                     const char *shell, const char *password, bool administrator,
                                     char **error_message) {
    if (name[0] == '\0' || name[0] == '.' || strchr(name, '/') != nullptr || strlen(name) > NAME_MAX - 6) {
        darwin_set_error(error_message, "%s: invalid user name", name);
        return EINVAL;
    }
    darwin_container container = {
        .system_path = system_path,
        .data_path = data_path,
        .data_lock = darwin_data_lock(data_path),
    };
    if (container.data_lock < 0) {
        return darwin_error(error_message, "lock", data_path, errno);
    }
    int code = darwin_mounts_init(&container, error_message) ?: darwin_data_prepare(&container, error_message);
    if (code == 0) {
        code = darwin_users_add(&container, name, real_name, uid, primary_gid, home, shell, password, administrator);
        if (code == 0 && administrator && password == nullptr) {
            code = sudoers_nopasswd(&container, name);
        }
        code = code == EEXIST ? 0 : darwin_error(error_message, "add the user", name, code);
    }
    darwin_mounts_free(&container);
    close(container.data_lock);
    return code;
}
