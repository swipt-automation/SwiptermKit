#include "control/data.h"

#include "control/files.h"
#include "control/mount.h"
#include "shared/container.h"
#include "shared/log.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum : uint64_t { PROGRESS_INTERVAL_NS = 150 * NSEC_PER_MSEC };

// MARK: - Open and close

static void volume_failed(void *context, int error) {
    const darwin_data *data = context;
    char *message = nullptr;
    darwin_error(&message, "store the changes of", data->path, error);
    data->failed(data->context, error, message);
    free(message);
}

static int open_image(darwin_data *data, const darwin_data_options *options) {
    int fd = fcntl(data->fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
        return errno;
    }
    if (options->run_path != nullptr) {
        darwin_fs_server_options server = {
            .run_path = options->run_path,
            .read_only = options->read_only,
            .workers = options->workers,
            .failed = volume_failed,
            .context = data,
        };
        data->failed = options->failed;
        data->context = options->context;
        int error = -darwin_fs_server_create(&server, fd, &data->server);
        data->volume = error == 0 ? darwin_fs_server_volume(data->server) : nullptr;
        return error;
    }
    int error = -darwin_fs_volume_open(fd, &(darwin_fs_volume_options){.read_only = options->read_only}, &data->volume);
    if (error != 0) {
        close(fd);
    }
    return error;
}

int darwin_data_open(const char *path, const darwin_data_options *options, darwin_data **out, char **error_message) {
    darwin_data *data = calloc(1, sizeof(*data));
    bool read_only = options->read_only || options->immutable;
    data->read_only = read_only;
    data->immutable = options->immutable;
    data->fd = open(path, (read_only ? O_RDONLY : O_RDWR) | O_CLOEXEC);
    if (!options->immutable && data->fd < 0 && errno == EISDIR) {
        data->fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    }
    struct stat info;
    int error;
    if (data->fd < 0 || fstat(data->fd, &info) != 0 || (data->path = realpath(path, nullptr)) == nullptr) {
        error = darwin_error(error_message, "open", path, errno);
    } else if (options->immutable && !S_ISREG(info.st_mode)) {
        error = darwin_error(error_message, "open", path, EISDIR);
    } else if (!options->immutable && flock(data->fd, (read_only ? LOCK_SH : LOCK_EX) | LOCK_NB) != 0) {
        error = darwin_error(error_message, "lock", path, errno);
    } else {
        darwin_data_options image_options = *options;
        image_options.read_only = read_only;
        error = S_ISREG(info.st_mode) ? darwin_error(error_message, "open", path, open_image(data, &image_options)) : 0;
    }
    if (error == 0) {
        darwin_mount_options mount = darwin_data_mount_options(data);
        error = darwin_mount_alone(data->volume != nullptr ? "" : data->path, &mount, &data->mounts, error_message);
    }
    if (error != 0) {
        darwin_data_close(data, nullptr);
        return error;
    }
    *out = data;
    return 0;
}

int darwin_data_close(darwin_data *data, char **error_message) {
    darwin_mounts_release(data->mounts);
    int error = data->server != nullptr   ? -darwin_fs_server_destroy(data->server)
                : data->volume != nullptr ? -darwin_fs_volume_close(data->volume)
                                          : 0;
    darwin_error(error_message, "store the changes of", data->path, error);
    if (data->fd >= 0) {
        close(data->fd);
    }
    free(data->path);
    free(data);
    return error;
}

darwin_mount_options darwin_data_mount_options(const darwin_data *data) {
    dev_t device = data->volume != nullptr ? darwin_fs_volume_device(data->volume) : 0;
    return (darwin_mount_options){
        .flags = data->read_only ? MNT_RDONLY : 0,
        .metadata = data->volume != nullptr ? DARWIN_METADATA_NATIVE : DARWIN_METADATA_XATTR,
        .ops = data->volume != nullptr ? &darwin_image_volume : &darwin_host_volume,
        .image = data->volume,
        .image_device = device,
        .owner = DARWIN_DATA_OWNER,
        .group = DARWIN_DATA_GROUP,
        .device = device,
    };
}

darwin_data *darwin_data_of_device(const darwin_container *container, dev_t device) {
    for (darwin_data *data = container->data; data != nullptr; data = data->next) {
        if (data->volume != nullptr && darwin_fs_volume_device(data->volume) == device) {
            return data;
        }
    }
    return nullptr;
}

typedef struct {
    darwin_fs_volume *volume;
    apfs_ino_t ino;
} volume_file;

static int volume_file_stat(void *context, struct stat *status) {
    const volume_file *file = context;
    if (!darwin_fs_volume_lock(file->volume)) {
        return EIO;
    }
    apfs_stat info;
    int error = -darwin_fs_getattr(file->volume, file->ino, &info);
    darwin_fs_volume_unlock(file->volume);
    if (!error) {
        darwin_image_stat(&info, darwin_fs_volume_device(file->volume), status);
    }
    return error;
}

static ssize_t volume_file_read(void *context, off_t offset, void *buffer, size_t size) {
    const volume_file *file = context;
    if (!darwin_fs_volume_lock(file->volume)) {
        return -EIO;
    }
    ssize_t count = darwin_fs_read(file->volume, file->ino, buffer, size, (uint64_t)offset);
    darwin_fs_volume_unlock(file->volume);
    return count;
}

int darwin_data_sign(const darwin_container *container, int source, dev_t device, ino_t inode, off_t offset,
                     size_t size, int *fd_out, uint8_t digest[32], char **error_message) {
    if (container->callbacks.sign == nullptr) {
        darwin_set_error(error_message, "the container has no signer");
        return ENOTSUP;
    }
    volume_file file = {.ino = inode};
    if (source < 0) {
        const darwin_data *data = darwin_data_of_device(container, device);
        if (data == nullptr) {
            return ENODEV;
        }
        file.volume = data->volume;
    }
    darwin_code_source code = {.fd = source, .stat = volume_file_stat, .read = volume_file_read, .context = &file};
    if (file.volume != nullptr) {
        darwin_fs_volume_uuid(file.volume, code.volume_uuid);
    }
    return container->callbacks.sign(container->callbacks.context, &code, offset, size, fd_out, digest, error_message);
}

// MARK: - Files

bool darwin_data_resolve(const darwin_data *data, const char *path, darwin_node *node) {
    return darwin_mounts_resolve(data->mounts, path, false, node);
}

int darwin_data_store(const darwin_data *data, const char *path, mode_t mode, const void *content, size_t size) {
    DARWIN_NODE(node);
    return darwin_data_resolve(data, path, &node)
               ? darwin_node_store(&node, &(darwin_attr){.mode = S_IFREG | mode}, content, size)
               : errno;
}

// MARK: - Lock

int darwin_data_suspend(darwin_data *data, uint64_t deadline, char **error_message) {
    if (data->immutable) {
        if (data->volume != nullptr && deadline != UINT64_MAX) {
            darwin_fs_volume_memory_pressure(data->volume, true);
        }
        return 0;
    }
    int error = data->volume != nullptr ? -darwin_fs_volume_suspend(data->volume, deadline) : 0;
    // iOS terminates apps (0xdead10cc) that hold BSD file locks inside an App Group container while suspended.
    flock(data->fd, LOCK_UN);
    return darwin_error(error_message, "store the changes of", data->path, error);
}

int darwin_data_resume(darwin_data *data, char **error_message) {
    if (data->immutable) {
        return 0;
    }
    if (flock(data->fd, (data->read_only ? LOCK_SH : LOCK_EX) | LOCK_NB) != 0) {
        return darwin_error(error_message, "lock", data->path, errno);
    }
    int error = data->volume != nullptr ? -darwin_fs_volume_resume(data->volume) : 0;
    if (error != 0) {
        flock(data->fd, LOCK_UN);
    }
    return darwin_error(error_message, "continue to use", data->path, error);
}

void darwin_data_stop(darwin_data *data) {
    darwin_data_suspend(data, UINT64_MAX, nullptr);
    if (data->volume != nullptr) {
        darwin_fs_volume_lock_suspended(data->volume);
        darwin_fs_volume_stop(data->volume);
        darwin_fs_volume_unlock(data->volume);
    }
}

// MARK: - Progress

int darwin_progress_report(darwin_progress *progress, double fraction, char **error_message) {
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (progress->handler == nullptr || now < progress->next) {
        return 0;
    }
    int error = darwin_data_suspend(progress->data, UINT64_MAX, error_message);
    if (error == 0 && !progress->handler(progress->context, fraction)) {
        error = ECANCELED;
    }
    progress->next = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + PROGRESS_INTERVAL_NS;
    int failed = darwin_data_resume(progress->data, error == 0 ? error_message : nullptr);
    if (failed != 0) {
        darwin_data_stop(progress->data);
    }
    return error ?: failed;
}

// MARK: - Users

// Returns the first of the errors.
static int close_after(darwin_data *data, int error, char **error_message) {
    int failed = darwin_data_close(data, error == 0 ? error_message : nullptr);
    return error ?: failed;
}

int swipterm_darwin_data_create_home(const char *data_path, const char *path, uid_t uid, gid_t gid,
                                     char **error_message) {
    darwin_data *data;
    int error = darwin_data_open(data_path, &(darwin_data_options){}, &data, error_message);
    if (error != 0) {
        return error;
    }
    char guest[DARWIN_PATH_MAX];
    darwin_attr attr = {.uid = uid, .gid = gid, .mode = S_IFDIR | 0750};
    {
        DARWIN_NODE(node);
        const darwin_volume_ops *ops = darwin_data_mount_options(data).ops;
        if (snprintf(guest, sizeof(guest), "/%s", path) >= (int)sizeof(guest)) {
            error = ENAMETOOLONG;
        } else if (!darwin_data_resolve(data, guest, &node)) {
            error = errno;
        } else if (node.exists && !S_ISDIR(node.host.st_mode)) {
            error = ENOTDIR;
        } else if ((node.exists ? ops->set_attr(&node, -1, &attr) : ops->make(&node, &attr)) != 0) {
            error = errno;
        }
    }
    darwin_error(error_message, "create", path, error);
    return close_after(data, error, error_message);
}

int swipterm_darwin_data_create_user(const char *data_path, const char *name, const char *real_name, uid_t uid,
                                     gid_t primary_gid, const char *home, const char *shell, const char *password,
                                     bool administrator, char **error_message) {
    if (name[0] == '\0' || name[0] == '.' || strchr(name, '/') != nullptr || strlen(name) > NAME_MAX - 6) {
        darwin_set_error(error_message, "%s: invalid user name", name);
        return EINVAL;
    }
    darwin_data *data;
    int error = darwin_data_open(data_path, &(darwin_data_options){}, &data, error_message);
    if (error != 0) {
        return error;
    }
    error = darwin_users_add(data, name, real_name, uid, primary_gid, home, shell, password, administrator);
    if (error == 0 && administrator && password == nullptr) {
        char path[PATH_MAX];
        char rule[NAME_MAX + 32];
        snprintf(path, sizeof(path), "/private/etc/sudoers.d/%s", name);
        int length = snprintf(rule, sizeof(rule), "%s\tALL = (ALL) NOPASSWD: ALL\n", name);
        error = darwin_data_store(data, path, 0440, rule, (size_t)length);
    }
    error = error == EEXIST ? 0 : darwin_error(error_message, "add the user", name, error);
    return close_after(data, error, error_message);
}
