// Host code creates files as the user of the app, which stands for the owner of the container. The guest libraries in
// front of host libraries call these functions around such code, to give the files to the current user.
#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/nodes.h"
#include "runner/filesystem/resolve.h"
#include "runner/filesystem/vfd.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/gate.h"
#include "shared/metadata.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    // The length of the part of the path that existed before, and the file if it was the whole path.
    size_t existing;
    dev_t device;
    ino_t inode;
    char path[PATH_MAX];
} creation;

// Whether the files that host code creates at the host path `host` already belong to whom they should.
static bool owned(const char *host) {
    char guest[DARWIN_PATH_MAX];
    DARWIN_NODE(node);
    if (!darwin_path_to_guest(host, guest) || !darwin_node_resolve_at(AT_FDCWD, guest, false, &node)) {
        return true;
    }
    const darwin_mount_options *options = &node.mount->options;
    return options->metadata == DARWIN_METADATA_NONE ||
           (darwin_cred_current()->uid == options->owner && node.has_parent && node.parent.gid == options->group);
}

void *darwin_creation_begin(const char *host) {
    // The program itself creates what is on an image.
    if (host == nullptr || *host != '/' || strnlen(host, PATH_MAX) == PATH_MAX || darwin_host_path_alias(host)) {
        return nullptr;
    }
    DARWIN_HOST_BYPASS;
    creation created = {};
    strlcpy(created.path, host, sizeof(created.path));
    struct stat info;
    int result = HOST_CALL(lstat(host, &info));
    if (result == 0) {
        created.device = info.st_dev;
        created.inode = info.st_ino;
    }
    // The first part of the path that is missing, or all of it.
    char missing[PATH_MAX], prefix[PATH_MAX];
    strlcpy(missing, host, sizeof(missing));
    strlcpy(prefix, host, sizeof(prefix));
    while (result == -ENOENT) {
        char *slash = strrchr(prefix, '/');
        if (slash == prefix) {
            break;
        }
        strlcpy(missing, prefix, sizeof(missing));
        *slash = '\0';
        result = HOST_CALL(lstat(prefix, &info));
    }
    created.existing = strlen(prefix);
    creation *token = nullptr;
    if (result == 0 && !HOST_CALL((int)owned(missing)) &&
        HOST_CALL((token = runtime_malloc(sizeof(*token))) ? 0 : -1) == 0) {
        *token = created;
    }
    return token;
}
DARWIN_SHIM_AS(swipterm_creation_begin, darwin_creation_begin)

void darwin_host_created(const char *host) {
    char guest[DARWIN_PATH_MAX];
    DARWIN_NODE(node);
    // What moved here can carry the record of its owner.
    if (!darwin_path_to_guest(host, guest) || !darwin_node_resolve_at(AT_FDCWD, guest, false, &node) || !node.exists ||
        (node.host.st_flags & darwin_meta_hidden_flags()) != 0) {
        return;
    }
    darwin_attr attr = {.uid = darwin_cred_current()->uid, .gid = node.parent.gid, .mode = node.host.st_mode};
    darwin_node_set_attr(&node, -1, &attr);
}

static void give_tree(char *host) {
    char *const roots[] = {host, nullptr};
    FTS *tree = fts_open(roots, FTS_PHYSICAL | FTS_NOCHDIR | FTS_NOSTAT, nullptr);
    if (tree == nullptr) {
        return;
    }
    for (FTSENT *entry; (entry = fts_read(tree)) != nullptr;) {
        if (entry->fts_info != FTS_DP) {
            darwin_host_created(entry->fts_path);
        }
    }
    fts_close(tree);
}

void darwin_creation_end(void *token) {
    creation *created = token;
    if (created == nullptr) {
        return;
    }
    DARWIN_HOST_BYPASS;
    struct stat info;
    if (HOST_CALL(lstat(created->path, &info)) == 0 &&
        (info.st_dev != created->device || info.st_ino != created->inode)) {
        size_t end = created->existing;
        for (char *slash; created->path[end] == '/' && (slash = strchr(created->path + end + 1, '/')) != nullptr;) {
            *slash = '\0';
            HOST_CALL((darwin_host_created(created->path), 0));
            *slash = '/';
            end = (size_t)(slash - created->path);
        }
        HOST_CALL((give_tree(created->path), 0));
    }
    HOST_CALL((runtime_free(created), 0));
}
DARWIN_SHIM_AS(swipterm_creation_end, darwin_creation_end)
