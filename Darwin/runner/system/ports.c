#include "runner/system/ports.h"

#include "runner/filesystem/descriptors.h"
#include "runner/kernel.h"
#include "runner/runtime.h"
#include "shared/allocation.h"
#include "shared/gate.h"
#include "shared/lock.h"
#include "shared/ports.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static _Atomic bool tracked[DARWIN_MAX_FILES];
static int connection = -1;
static int handoff_connection = -1;

void darwin_ports_update(void) {
    int saved = errno;
    os_unfair_lock_lock(&darwin_kernel_locks.ports);
    ipc_packet request = {.header.kind = IPC_LISTENERS};
    darwin_fd_info *files;
    int count = darwin_fd_list(&files);
    memset((void *)tracked, 0, sizeof(tracked));
    for (int index = 0; index < count; ++index) {
        ipc_listener listener;
        if (files[index].type == XNU_PROX_FDTYPE_SOCKET && !(darwin_udp_flags(files[index].fd) & DARWIN_UDP_NATIVE) &&
            darwin_port_describe(&darwin_runtime, files[index].fd, &listener)) {
            tracked[files[index].fd] = true;
            ipc_append(&request, &listener, sizeof(listener));
        }
    }
    runtime_free(files);
    if (request.header.size != 0 && connection < 0) {
        darwin_fd_unlimited_enter();
        connection = ipc_socket(&darwin_runtime, "control.sock", false);
        darwin_fd_unlimited_leave();
    }
    if (connection >= 0) {
        // The host reads what the program may rely on once this returns.
        ipc_packet reply;
        bool replied = ipc_send(connection, &request) && ipc_receive(connection, &reply);
        if (replied) {
            ipc_dispose(&reply);
        }
        if (!replied || request.header.size == 0) {
            (close)(connection);
            connection = -1;
        }
    }
    process_free(request.data);
    os_unfair_lock_unlock(&darwin_kernel_locks.ports);
    errno = saved;
}

int darwin_port_claim_handoff(const darwin_container *container, const uint8_t token[16],
                              struct sockaddr_storage *peer_out, socklen_t *peer_len_out) {
    (void)container;
    int result = -1;
    int error = ENOENT;
    os_unfair_lock_lock(&darwin_kernel_locks.handoff);
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (handoff_connection < 0) {
            darwin_fd_unlimited_enter();
            handoff_connection = ipc_socket(&darwin_runtime, "control.sock", false);
            darwin_fd_unlimited_leave();
            if (handoff_connection < 0) {
                error = errno;
                break;
            }
        }
        ipc_packet request = {
            .header = {.kind = IPC_HANDOFF_CLAIM, .size = 16},
            .data = (uint8_t *)token,
        };
        ipc_packet reply;
        bool sent = ipc_send(handoff_connection, &request);
        bool received = false;
        if (sent) {
            darwin_fd_unlimited_enter();
            received = ipc_receive(handoff_connection, &reply);
            darwin_fd_unlimited_leave();
        }
        if (!sent || !received) {
            error = errno;
            (close)(handoff_connection);
            handoff_connection = -1;
            continue;
        }
        if (reply.header.kind == IPC_HANDOFF_CLAIM && reply.header.id == 0 && reply.count == 1 && reply.fds[0] >= 0) {
            result = reply.fds[0];
            reply.fds[0] = -1;
            if (peer_out && peer_len_out && reply.header.size > 0 && reply.header.size <= sizeof(*peer_out)) {
                memcpy(peer_out, reply.data, reply.header.size);
                *peer_len_out = (socklen_t)reply.header.size;
            }
            error = 0;
        } else {
            error = reply.header.id ? (int)reply.header.id : ENOENT;
        }
        ipc_dispose(&reply);
        break;
    }
    os_unfair_lock_unlock(&darwin_kernel_locks.handoff);
    if (result < 0) {
        errno = error;
    }
    return result;
}

int darwin_port_replace_fd(int source_fd, int target_fd) {
    return darwin_fd_replace(source_fd, target_fd);
}

bool darwin_ports_tracked(int fd) {
    return (unsigned)fd < DARWIN_MAX_FILES && atomic_load_explicit(&tracked[fd], memory_order_relaxed);
}

void darwin_ports_start(void) {
    if (darwin_runtime.registry->ports.used) {
        for (int fd = 0; fd <= STDERR_FILENO; ++fd) {
            darwin_port_adopt_socket(fd);
        }
        darwin_ports_update();
    }
}
DARWIN_ENTRY(darwin_ports_start)

void darwin_ports_forked(void) {
    if (handoff_connection >= 0) {
        (close)(handoff_connection);
        handoff_connection = -1;
    }
    if (connection >= 0) {
        // It belongs to the parent, whose listeners the host forgets once every copy is closed.
        (close)(connection);
        connection = -1;
        darwin_ports_update();
    }
}
DARWIN_ENTRY(darwin_ports_forked)

void darwin_ports_reset(void) {
    if (handoff_connection >= 0) {
        (close)(handoff_connection);
        handoff_connection = -1;
    }
    if (connection >= 0) {
        (close)(connection);
        connection = -1;
    }
    memset((void *)tracked, 0, sizeof(tracked));
}
DARWIN_ENTRY(darwin_ports_reset)
