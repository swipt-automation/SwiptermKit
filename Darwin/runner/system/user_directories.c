#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/resolve.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "runner/system/environment.h"
#include "runner/system/users.h"
#include "shared/metadata.h"
#include "shared/namespace.h"

#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

// The directory under /var/folders that macOS gives a user, derived from its UUID and user ID.
static void user_folder(uid_t uid, char *out, size_t size) {
    static const char alphabet[] = "0123456789_bcdfghjklmnpqrstvwxyz";
    uuid_t uuid;
    shim_mbr_uid_to_uuid(uid, uuid);
    uint8_t bytes[20];
    memcpy(bytes, uuid, 16);
    bytes[16] = (uint8_t)(uid >> 24);
    bytes[17] = (uint8_t)(uid >> 16);
    bytes[18] = (uint8_t)(uid >> 8);
    bytes[19] = (uint8_t)uid;
    char encoded[33];
    for (size_t index = 0; index < 32; ++index) {
        size_t bit = index * 5;
        unsigned value = (unsigned)(bytes[bit / 8] << 8 | (bit / 8 + 1 < 20 ? bytes[bit / 8 + 1] : 0));
        encoded[index] = alphabet[(value >> (11 - bit % 8)) & 31];
    }
    encoded[32] = '\0';
    snprintf(out, size, "/var/folders/%.2s/%.30s", encoded, encoded + 2);
}

static int folder_create(const char *path, const darwin_attr *attr) {
    DARWIN_NODE(node);
    if (!darwin_namespace_resolve(&darwin_runtime, path, true, &node)) {
        return errno;
    }
    if (node.exists) {
        return 0;
    }
    if ((node.mount->options.flags & MNT_RDONLY) != 0) {
        return EROFS;
    }
    if (mkdirat(node.mount->fd, node.rel, darwin_meta_host_mode(attr->mode)) != 0) {
        return errno;
    }
    struct stat info;
    if (fstatat(node.mount->fd, node.rel, &info, AT_SYMLINK_NOFOLLOW) == 0) {
        darwin_meta_set(node.mount, -1, node.rel, &info, attr);
    }
    return 0;
}

static char directory_suffix[NAME_MAX + 1];

static bool shim__set_user_dir_suffix(const char *suffix) {
    if (!suffix || strchr(suffix, '/') || !strcmp(suffix, ".") || !strcmp(suffix, "..") ||
        strlen(suffix) >= sizeof(directory_suffix)) {
        errno = EINVAL;
        return false;
    }
    pthread_mutex_lock(&darwin_runtime.directory_lock);
    strlcpy(directory_suffix, suffix, sizeof(directory_suffix));
    pthread_mutex_unlock(&darwin_runtime.directory_lock);
    return true;
}
DARWIN_SHIM(_set_user_dir_suffix)

static size_t shim_confstr(int name, char *buffer, size_t size) {
    const char *leaf;
    switch (name) {
    case _CS_DARWIN_USER_DIR:
        leaf = "0";
        break;
    case _CS_DARWIN_USER_TEMP_DIR:
        leaf = "T";
        break;
    case _CS_DARWIN_USER_CACHE_DIR:
        leaf = "C";
        break;
    default:
        return confstr(name, buffer, size);
    }
    const darwin_cred *cred = darwin_cred_current();
    char folder[DARWIN_PATH_MAX];
    user_folder(cred->uid, folder, sizeof(folder));
    char path[DARWIN_PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", folder, leaf);
    darwin_attr attr = {.uid = cred->uid, .gid = cred->groups[0], .mode = S_IFDIR | 0700};
    if (folder_create(path, &attr) == ENOENT) {
        char parent[DARWIN_PATH_MAX];
        snprintf(parent, sizeof(parent), "%.*s", (int)(strrchr(folder, '/') - folder), folder);
        folder_create(parent, &(darwin_attr){.mode = S_IFDIR | 0755});
        folder_create(folder, &(darwin_attr){.uid = attr.uid, .gid = attr.gid, .mode = S_IFDIR | 0755});
        folder_create(path, &attr);
    }
    pthread_mutex_lock(&darwin_runtime.directory_lock);
    bool suffixed = directory_suffix[0] != 0;
    if (suffixed) {
        strlcat(path, "/", sizeof(path));
        strlcat(path, directory_suffix, sizeof(path));
    }
    pthread_mutex_unlock(&darwin_runtime.directory_lock);
    if (suffixed) {
        folder_create(path, &attr);
    }
    return (size_t)snprintf(buffer, size, "%s/", path) + 1;
}
DARWIN_SHIM(confstr)

// The first call of _dirhelper decides for the process: it takes TMPDIR, or the home directory of the host.
void darwin_host_temporary_init(void) {
    if (darwin_host_temporary[0]) {
        return;
    }
    char ***environment = _NSGetEnviron(), **previous = *environment;
    char path[DARWIN_PATH_MAX], host[PATH_MAX], variable[PATH_MAX + sizeof("TMPDIR=")];
    char *variables[] = {variable, nullptr};
    DARWIN_NODE(node);
    shim_confstr(_CS_DARWIN_USER_TEMP_DIR, path, sizeof(path));
    if (darwin_node_resolve_at(AT_FDCWD, path, true, &node) && node.exists && darwin_node_host_path(&node, host) == 0) {
        snprintf(variable, sizeof(variable), "TMPDIR=%s", host);
        *environment = variables;
    } else {
        *environment = darwin_host_env;
    }
    confstr(_CS_DARWIN_USER_TEMP_DIR, darwin_host_temporary, PATH_MAX);
    *environment = previous;
}
