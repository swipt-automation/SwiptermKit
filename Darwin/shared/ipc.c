#include "shared/ipc.h"

#include "shared/allocation.h"
#include "shared/container.h"
#include "shared/descriptors.h"
#include "shared/files.h"
#include "shared/gate.h"
#include "shared/host_call.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int private_socket(int fd) {
    if (fd < 0) {
        return fd;
    }
    int enabled = 1;
    HOST_CALL(setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)));
    HOST_CALL(fcntl(fd, F_SETFD, FD_CLOEXEC));
    return darwin_fd_private(fd);
}

extern int __pthread_chdir(const char *path);
extern int __pthread_fchdir(int fd);

typedef enum { IPC_LISTENER, IPC_SERVICE, IPC_PEER } socket_role;

static int open_socket(darwin_container *container, const char *name, socket_role role) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    // No short path to the directory exists that app extensions could use as well.
    bool relative = !*container->registry->socket_dir;
    int length =
        relative ? snprintf(address.sun_path, sizeof(address.sun_path), "%s", name)
                 : snprintf(address.sun_path, sizeof(address.sun_path), "%s/%s", container->registry->socket_dir, name);
    if (length >= (int)sizeof(address.sun_path)) {
        return -ENAMETOOLONG;
    }
    address.sun_len = (uint8_t)SUN_LEN(&address);
    int fd = private_socket(HOST_CALL(socket(AF_UNIX, SOCK_STREAM, 0)));
    if (fd < 0) {
        return fd;
    }
    int result = relative ? HOST_CALL(__pthread_chdir(container->run_path)) : 0;
    if (!result) {
        if (role == IPC_PEER) {
            darwin_gate_rest();
        }
        result = HOST_CALL(role == IPC_LISTENER ? bind(fd, (struct sockaddr *)&address, address.sun_len)
                                                : connect(fd, (struct sockaddr *)&address, address.sun_len));
        if (role == IPC_PEER) {
            darwin_gate_resume();
        }
        if (relative) {
            HOST_CALL(__pthread_fchdir(-1));
        }
        if (!result && role == IPC_LISTENER) {
            result = HOST_CALL(listen(fd, SOMAXCONN));
        }
    }
    if (result < 0) {
        HOST_CALL((close)(fd));
        return result;
    }
    return fd;
}

int ipc_socket(darwin_container *container, const char *name, bool listening) {
    int fd = open_socket(container, name, listening ? IPC_LISTENER : IPC_SERVICE);
    if (fd < 0) {
        errno = -fd;
        return -1;
    }
    return fd;
}
DARWIN_ENTRY(ipc_socket)

int ipc_post(darwin_container *container, const char *name, const void *bytes, size_t length) {
    int fd = open_socket(container, name, IPC_PEER);
    if (fd < 0) {
        return -fd;
    }
    darwin_gate_rest();
    int error = darwin_write_all(fd, bytes, length);
    darwin_gate_resume();
    HOST_CALL((close)(fd));
    return error;
}
DARWIN_ENTRY(ipc_post)

int ipc_accept(int listener) {
    bool gated = darwin_gate_inside();
    if (gated) {
        darwin_gate_rest();
    }
    int fd = HOST_CALL(accept(listener, nullptr, nullptr));
    if (gated) {
        darwin_gate_resume();
    }
    fd = private_socket(fd);
    if (fd < 0) {
        errno = -fd;
        return -1;
    }
    return fd;
}
DARWIN_ENTRY(ipc_accept)

pid_t ipc_peer(int fd) {
    pid_t pid;
    socklen_t size = sizeof(pid);
    return getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &size) == 0 ? pid : -1;
}

static int transfer(int fd, uint8_t *data, size_t size, bool sending) {
    while (size != 0) {
        ssize_t bytes = HOST_CALL(sending ? (write)(fd, data, size) : (read)(fd, data, size));
        if (bytes == -EINTR) {
            continue;
        }
        if (bytes <= 0) {
            return bytes ? (int)bytes : -ECONNRESET;
        }
        data += bytes;
        size -= (size_t)bytes;
    }
    return 0;
}

bool ipc_send(int fd, const ipc_packet *packet) {
    if (packet->failed || packet->count > IPC_MESSAGE_FDS) {
        errno = EMSGSIZE;
        return false;
    }
    struct iovec header = {(void *)&packet->header, sizeof(packet->header)};
    struct msghdr message = {.msg_iov = &header, .msg_iovlen = 1};
    _Alignas(struct cmsghdr) char control[CMSG_SPACE(IPC_MESSAGE_FDS * sizeof(int))];
    if (packet->count > 0) {
        size_t size = packet->count * sizeof(int);
        message.msg_control = control;
        message.msg_controllen = (socklen_t)CMSG_SPACE(size);
        struct cmsghdr *rights = CMSG_FIRSTHDR(&message);
        *rights =
            (struct cmsghdr){.cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS, .cmsg_len = (socklen_t)CMSG_LEN(size)};
        memcpy(CMSG_DATA(rights), packet->fds, size);
    }
    ssize_t bytes;
    do {
        bytes = HOST_CALL(sendmsg(fd, &message, 0));
    } while (bytes == -EINTR);
    int result = bytes <= 0 ? ((int)bytes ?: -ECONNRESET)
                            : transfer(fd, (uint8_t *)header.iov_base + bytes, header.iov_len - (size_t)bytes, true);
    result = result ?: transfer(fd, packet->data, packet->header.size, true);
    if (result < 0) {
        errno = -result;
        return false;
    }
    return true;
}
DARWIN_ENTRY(ipc_send)

bool ipc_receive(int fd, ipc_packet *packet) {
    *packet = (ipc_packet){};
    struct iovec header = {&packet->header, sizeof(packet->header)};
    _Alignas(struct cmsghdr) char control[CMSG_SPACE(IPC_MESSAGE_FDS * sizeof(int))];
    struct msghdr message = {
        .msg_iov = &header, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    ssize_t bytes;
    do {
        bytes = HOST_CALL(recvmsg(fd, &message, 0));
    } while (bytes == -EINTR);
    if (bytes <= 0) {
        errno = bytes ? (int)-bytes : ECONNRESET;
        return false;
    }
    int result = message.msg_flags & MSG_CTRUNC ? -EMSGSIZE : 0;
    for (struct cmsghdr *rights = CMSG_FIRSTHDR(&message); rights; rights = CMSG_NXTHDR(&message, rights)) {
        size_t count = ipc_control_fds(&message, rights);
        const int *fds = (const int *)CMSG_DATA(rights);
        for (size_t index = 0; index < count; ++index) {
            HOST_CALL(fcntl(fds[index], F_SETFD, FD_CLOEXEC));
            int received = darwin_fd_private(fds[index]);
            if (received < 0) {
                result = result ?: received;
            } else {
                ipc_add_fd(packet, received);
            }
        }
    }
    result = result ?: transfer(fd, (uint8_t *)header.iov_base + bytes, header.iov_len - (size_t)bytes, false);
    if (!result && packet->header.size) {
        HOST_CALL((packet->data = process_malloc(packet->header.size)) ? 0 : -1);
        result = packet->data ? transfer(fd, packet->data, packet->header.size, false) : -ENOMEM;
    }
    if (!result) {
        return true;
    }
    ipc_dispose(packet);
    errno = -result;
    return false;
}
DARWIN_ENTRY(ipc_receive)

uint64_t ipc_request(darwin_container *container, const ipc_packet *request) {
    int fd = HOST_CALL(ipc_socket(container, "control.sock", false));
    if (fd < 0) {
        return (uint64_t)-fd;
    }
    ipc_packet reply;
    int result = HOST_CALL(ipc_send(fd, request) && ipc_receive(fd, &reply) ? 0 : -1);
    HOST_CALL((close)(fd));
    if (result < 0) {
        return (uint64_t)-result;
    }
    ipc_dispose(&reply);
    return reply.header.id;
}

void ipc_dispose(ipc_packet *packet) {
    for (size_t index = 0; index < packet->count; ++index) {
        if (packet->fds[index] >= 0) {
            HOST_CALL((close)(packet->fds[index]));
        }
    }
    process_free(packet->fds);
    process_free(packet->data);
}
DARWIN_ENTRY(ipc_dispose)

void ipc_append(ipc_packet *packet, const void *data, size_t length) {
    if (length > UINT32_MAX - packet->header.size) {
        packet->failed = true;
        return;
    }
    size_t end = packet->header.size + length;
    if (end > packet->capacity) {
        packet->capacity = end * 2 + 128;
        packet->data = process_realloc(packet->data, packet->capacity);
    }
    if (length) {
        memcpy(packet->data + packet->header.size, data, length);
    }
    packet->header.size = (uint32_t)end;
}

void ipc_add_string(ipc_packet *packet, const char *string) {
    ipc_append(packet, string ? string : "", string ? strlen(string) + 1 : 1);
}
DARWIN_ENTRY(ipc_add_string)

void ipc_add_strings(ipc_packet *packet, char *const *strings) {
    uint32_t count = 0;
    while (strings && strings[count]) {
        ++count;
    }
    ipc_append(packet, &count, sizeof(count));
    for (size_t index = 0; index < count; ++index) {
        ipc_add_string(packet, strings[index]);
    }
}
DARWIN_ENTRY(ipc_add_strings)

void ipc_add_fd(ipc_packet *packet, int fd) {
    packet->fds = process_realloc(packet->fds, (packet->count + 1) * sizeof(int));
    packet->fds[packet->count++] = fd;
}

const void *ipc_take(ipc_packet *packet, size_t length) {
    if (length > packet->header.size - packet->offset) {
        packet->failed = true;
        return nullptr;
    }
    packet->offset += length;
    return packet->data + packet->offset - length;
}

const char *ipc_string(ipc_packet *packet) {
    const char *start = (const char *)packet->data + packet->offset;
    const char *end = memchr(start, 0, packet->header.size - packet->offset);
    if (!end) {
        packet->failed = true;
        return nullptr;
    }
    packet->offset += (size_t)(end - start) + 1;
    return start;
}
DARWIN_ENTRY(ipc_string)

const char **ipc_strings(ipc_packet *packet, size_t *count) {
    uint32_t length;
    const void *raw = ipc_take(packet, sizeof(length));
    if (!raw) {
        return nullptr;
    }
    memcpy(&length, raw, sizeof(length));
    if (length > packet->header.size - packet->offset) {
        packet->failed = true;
        return nullptr;
    }
    const char **strings = process_calloc((size_t)length + 1, sizeof(char *));
    for (size_t index = 0; index < length && !packet->failed; ++index) {
        strings[index] = ipc_string(packet);
    }
    if (count) {
        *count = length;
    }
    return strings;
}
