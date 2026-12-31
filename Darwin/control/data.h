#pragma once

#include "LibSwiptermDarwin.h"
#include "control/fs_server.h"
#include "shared/volume.h"

// A volume that this process uses, and keeps others from using: a disk image, or a directory of the host whose files
// carry their owners as extended attributes. The data volume of a container is one.
typedef struct darwin_data darwin_data;

struct darwin_data {
    darwin_data *next;
    char *path;
    int fd;
    bool read_only;
    bool immutable;
    darwin_mounts *mounts;
    // For the programs of a container. NULL without one, and for a directory.
    darwin_fs_server *server;
    // NULL for a directory.
    darwin_fs_volume *volume;
    void (*failed)(void *context, int error, const char *message);
    void *context;
};

typedef struct {
    bool read_only;
    bool immutable;
    const char *run_path;
    bool workers;
    // Called at most once, from any thread, when the volume can no longer store changes. Requires `run_path`.
    void (*failed)(void *context, int error, const char *message);
    void *context;
} darwin_data_options;

// These return an error code.

int darwin_data_open(const char *path, const darwin_data_options *options, darwin_data **out, char **error_message);
// Stores all changes unless the volume is suspended.
int darwin_data_close(darwin_data *data, char **error_message);
// What the mounts that show a part of the volume have in common.
darwin_mount_options darwin_data_mount_options(const darwin_data *data);
bool darwin_data_resolve(const darwin_data *data, const char *path, darwin_node *node);
// Creates or replaces a file that belongs to root.
int darwin_data_store(const darwin_data *data, const char *path, mode_t mode, const void *content, size_t size);

// Does what darwin_fs_volume_suspend does, and lets go of the lock.
int darwin_data_suspend(darwin_data *data, uint64_t deadline, char **error_message);
// Fails when another process uses the volume or has changed it, which leaves the volume suspended.
int darwin_data_resume(darwin_data *data, char **error_message);
// Makes all uses fail until the volume resumes.
void darwin_data_stop(darwin_data *data);

// The volume of the container that `image_device` of a mount identifies, or NULL.
darwin_data *darwin_data_of_device(const darwin_container *container, dev_t device);

typedef int (*darwin_sign_fn)(void *context, const darwin_code_source *source, off_t slice_offset, size_t slice_size,
                              int *fd_out, uint8_t digest_out[32], char **error_message);

int darwin_data_sign(const darwin_container *container, int source, dev_t device, ino_t inode, off_t offset,
                     size_t size, darwin_sign_fn sign, void *context, int *fd_out, uint8_t digest[32],
                     char **error_message);

// Tells the app how far an operation on a volume is.
typedef struct {
    darwin_data *data;
    swipterm_darwin_progress_handler handler;
    void *context;
    uint64_t next;
} darwin_progress;

// Suspends the volume for the call of the handler, which can take as long as the app is suspended. When the volume
// cannot resume, all further uses fail.
int darwin_progress_report(darwin_progress *progress, double fraction, char **error_message);

int darwin_users_add(const darwin_data *data, const char *name, const char *real_name, uid_t uid, gid_t primary_gid,
                     const char *home, const char *shell, const char *password, bool administrator);
