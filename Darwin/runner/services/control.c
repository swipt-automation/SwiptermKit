#include "runner/services/control.h"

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
