#ifndef DARWIN_WORKER

#include "runner/services/control.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/vfd.h"
#include "runner/runtime.h"
#include "shared/fs_client.h"
#include "shared/ipc.h"
#include "shared/log.h"

#include <errno.h>
#include <pthread.h>
#include <unistd.h>

static int sign_connection = -1;

void darwin_control_sign_close(void) {
    pthread_mutex_lock(&darwin_locks.sign);
    if (sign_connection >= 0) {
        (close)(sign_connection);
        sign_connection = -1;
    }
    pthread_mutex_unlock(&darwin_locks.sign);
}

void darwin_control_forked(void) {
    if (sign_connection >= 0) {
        (close)(sign_connection);
        sign_connection = -1;
    }
}

int darwin_control_prepare_mapping(const darwin_image *image, int source_fd, darwin_mapping *out,
                                   char **error_message) {
    ipc_sign_request body = {
        .offset = image->slice - image->file,
        .size = image->slice_size,
    };
    bool is_virtual = darwin_vfd_is_virtual(source_fd);
    if (is_virtual) {
        darwin_vfd_file file;
        if (!darwin_vfd_get_file(source_fd, &file)) {
            return EBADF;
        }
        body.device = (uint64_t)fs_client_device(file.client);
        body.inode = file.ino;
    }
    ipc_packet request = {
        .header = {.kind = IPC_SIGN, .size = sizeof(body)},
        .data = (uint8_t *)&body,
        .fds = is_virtual ? nullptr : &source_fd,
        .count = is_virtual ? 0 : 1,
    };
    ipc_packet reply;
    pthread_mutex_lock(&darwin_locks.sign);
    darwin_fd_unlimited_enter();
    if (sign_connection < 0) {
        sign_connection = ipc_socket(&darwin_runtime, "control.sock", false);
    }
    int error =
        sign_connection >= 0 && ipc_send(sign_connection, &request) && ipc_receive(sign_connection, &reply) ? 0 : errno;
    if (error && sign_connection >= 0) {
        (close)(sign_connection);
        sign_connection = -1;
    }
    darwin_fd_unlimited_leave();
    pthread_mutex_unlock(&darwin_locks.sign);
    if (error) {
        return error;
    }
    error = (int)reply.header.id;
    if (error) {
        darwin_set_error(error_message, "%s", ipc_string(&reply));
    } else {
        out->fd = reply.fds[0];
        reply.fds[0] = -1;
    }
    ipc_dispose(&reply);
    return error;
}

#endif
