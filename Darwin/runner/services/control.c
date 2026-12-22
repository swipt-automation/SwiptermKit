#include "runner/services/control.h"

#include "runner/runtime.h"
#include "runner/shim.h"

#include <errno.h>
#include <unistd.h>

int darwin_control_request(ipc_kind kind, uint64_t id, const void *data, size_t length, void (^progress)(uint64_t),
                           void (^result)(const void *, size_t)) {
    int fd = ipc_socket(&darwin_runtime, "control.sock", false);
    if (fd < 0) {
        return errno;
    }
    ipc_packet request = {.header = {.kind = kind, .size = (uint32_t)length, .id = id}, .data = (uint8_t *)data};
    int error = 0;
    bool waiting = ipc_send(fd, &request);
    if (!waiting) {
        error = errno;
    }
    while (waiting) {
        ipc_packet reply;
        if (!ipc_receive(fd, &reply)) {
            error = errno;
            break;
        }
        waiting = reply.header.kind == IPC_PROGRESS;
        if (!waiting) {
            error = (int)reply.header.id;
            if (error == 0 && result != nullptr && reply.header.size != 0) {
                result(reply.data, reply.header.size);
            }
        } else if (progress != nullptr) {
            progress(reply.header.id);
        }
        ipc_dispose(&reply);
    }
    close(fd);
    return error;
}

static int storage_request(const void *data, size_t length, void (^progress)(uint64_t),
                           void (^result)(const void *, size_t)) {
    return darwin_control_request(IPC_STORAGE, 0, data, length, progress, result);
}
DARWIN_SHIM_AS(swipterm_storage_request, storage_request)
