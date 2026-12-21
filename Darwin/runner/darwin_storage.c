#include "darwin_ipc.h"

#include <errno.h>
#include <unistd.h>

static int storage_request(const void *data, size_t length, void (^progress)(uint64_t),
                           void (^result)(const void *, size_t)) {
    int fd = ipc_socket(&darwin_runtime, "control.sock", false);
    if (fd < 0) return errno;
    ipc_packet request = {.header = {.kind = IPC_STORAGE, .size = (uint32_t)length}, .data = (uint8_t *)data};
    int error = 0;
    if (!ipc_send(fd, &request)) {
        error = errno;
    } else {
        for (;;) {
            ipc_packet reply;
            if (!ipc_receive(fd, &reply)) {
                error = errno;
                break;
            }
            bool more = reply.header.kind == IPC_PROGRESS;
            if (more) {
                if (progress) progress(reply.header.id);
            } else {
                error = (int)reply.header.id;
                if (!error && result && reply.header.size) result(reply.data, reply.header.size);
            }
            ipc_dispose(&reply);
            if (!more) break;
        }
    }
    close(fd);
    return error;
}
DARWIN_SHIM_AS(swipterm_storage_request, storage_request)
