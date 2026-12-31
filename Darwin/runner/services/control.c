#include "runner/services/control.h"

#ifndef DARWIN_WORKER
#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/vfd.h"
#include "shared/fs_client.h"
#include "shared/hold.h"
#endif
#include "runner/runtime.h"

#include <errno.h>
#include <unistd.h>

uint64_t darwin_control_request(ipc_packet *request) {
    int fd = ipc_socket(&darwin_runtime, "control.sock", false);
    if (fd < 0) {
        return (uint64_t)errno;
    }
    ipc_packet reply;
    uint64_t result;
    if (ipc_send(fd, request) && ipc_receive(fd, &reply)) {
        result = reply.header.id;
        ipc_dispose(&reply);
    } else {
        result = (uint64_t)errno;
    }
    close(fd);
    return result;
}

#ifndef DARWIN_WORKER
static int sign_connection = -1;
static bool sign_unsupported;

void darwin_control_sign_close(void) {
    darwin_mutex_lock(&darwin_locks.sign);
    if (sign_connection >= 0) {
        (close)(sign_connection);
        sign_connection = -1;
    }
    darwin_mutex_unlock(&darwin_locks.sign);
}

void darwin_control_forked(void) {
    if (sign_connection >= 0) {
        (close)(sign_connection);
        sign_connection = -1;
    }
}

int darwin_control_prepare_mapping(const darwin_image *image, int source_fd, darwin_mapping *out,
                                   char **error_message) {
    (void)error_message;
    ipc_sign_request body = {
        .offset = image->slice - image->file,
        .size = image->slice_size,
    };
    int send_fd = -1;
    if (darwin_vfd_is_virtual(source_fd)) {
        darwin_vfd_file file;
        if (!darwin_vfd_get_file(source_fd, &file)) {
            return ENOTSUP;
        }
        body.device = (uint64_t)fs_client_device(file.client);
        body.inode = file.ino;
    } else {
        send_fd = source_fd;
    }

    int signed_fd = -1;
    darwin_mutex_lock(&darwin_locks.sign);
    if (!sign_unsupported) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (sign_connection < 0) {
                darwin_fd_unlimited_enter();
                sign_connection = ipc_socket(&darwin_runtime, "control.sock", false);
                darwin_fd_unlimited_leave();
                if (sign_connection < 0) {
                    break;
                }
            }
            ipc_packet request = {
                .header = {.kind = IPC_SIGN, .size = sizeof(body)},
                .data = (uint8_t *)&body,
                .fds = send_fd >= 0 ? &send_fd : nullptr,
                .count = send_fd >= 0 ? 1 : 0,
            };
            ipc_packet reply;
            bool sent = ipc_send(sign_connection, &request);
            bool received = false;
            if (sent) {
                darwin_fd_unlimited_enter();
                received = ipc_receive(sign_connection, &reply);
                darwin_fd_unlimited_leave();
            }
            if (!sent || !received) {
                (close)(sign_connection);
                sign_connection = -1;
                continue;
            }
            if (reply.header.kind == IPC_SIGN && reply.header.id == 0 && reply.count == 1 && reply.fds[0] >= 0) {
                signed_fd = reply.fds[0];
                reply.fds[0] = -1;
            } else if (reply.header.kind == IPC_SIGN && reply.header.id == ENOTSUP) {
                sign_unsupported = true;
                (close)(sign_connection);
                sign_connection = -1;
            }
            ipc_dispose(&reply);
            break;
        }
    }
    darwin_mutex_unlock(&darwin_locks.sign);

    if (signed_fd < 0) {
        return ENOTSUP;
    }
    *out = (darwin_mapping){
        .fd = signed_fd,
        .slice_offset = 0,
        .allow_anonymous = true,
    };
    return 0;
}
#endif
