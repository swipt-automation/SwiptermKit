#pragma once

#include "shared/common.h"

#include <sys/param.h>
#include <sys/socket.h>
#include <sys/un.h>

// XNU takes no more descriptors in one message, so that a buffer for this many never gets less than all of them
// (xnu-12377.1.9, bsd/kern/uipc_syscalls.c, sockargs).
enum : size_t { IPC_MESSAGE_FDS = 254 };

typedef enum : uint32_t {
    IPC_COMMAND,
    IPC_TERMINAL_RAW,
    IPC_TERMINAL_SIZE,
    IPC_FINISH,
    IPC_MOUNT,
    IPC_UNMOUNT,
    IPC_LISTENERS,
    IPC_HANDOFF_CLAIM,
    IPC_CRASH,
    IPC_SIGN,
} ipc_kind;

typedef struct {
    ipc_kind kind;
    uint32_t size;
    uint64_t id;
} ipc_header;

typedef struct {
    ipc_header header;
    uint8_t *data;
    size_t capacity;
    size_t offset;
    int *fds;
    size_t count;
    bool failed;
} ipc_packet;

typedef struct {
    int error;
    unsigned short columns, rows;
} ipc_terminal;

typedef struct {
    bool udp;
    bool inet6;
    bool v6only;
    uint16_t port;
    uint32_t scope_id;
    uint8_t address[16];
} ipc_listener;

typedef struct {
    uint64_t device;
    uint64_t inode;
    int64_t offset;
    uint64_t size;
} ipc_sign_request;

// The length in the header is that of the whole data, of which the buffer can have less.
static inline size_t ipc_control_size(const struct msghdr *message, const struct cmsghdr *header) {
    size_t offset = (size_t)((const uint8_t *)header - (const uint8_t *)message->msg_control);
    return MIN((size_t)header->cmsg_len, message->msg_controllen - offset);
}

// How many descriptors the buffer has behind the header.
static inline size_t ipc_control_fds(const struct msghdr *message, const struct cmsghdr *header) {
    size_t size = ipc_control_size(message, header);
    bool rights = header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS && size >= CMSG_LEN(0);
    return rights ? (size - CMSG_LEN(0)) / sizeof(int) : 0;
}

int ipc_socket(darwin_container *container, const char *name, bool listen);
int ipc_post(darwin_container *container, const char *name, const void *bytes, size_t length);
int ipc_accept(int listener);
pid_t ipc_peer(int socket);
bool ipc_send(int fd, const ipc_packet *packet);
bool ipc_receive(int fd, ipc_packet *packet);
// Asks the app. Returns the ID of the reply, or errno if none comes.
uint64_t ipc_request(darwin_container *container, const ipc_packet *request);
void ipc_dispose(ipc_packet *packet);
void ipc_append(ipc_packet *packet, const void *data, size_t length);
void ipc_add_string(ipc_packet *packet, const char *string);
void ipc_add_strings(ipc_packet *packet, char *const *strings);
void ipc_add_fd(ipc_packet *packet, int fd);
const void *ipc_take(ipc_packet *packet, size_t length);
const char *ipc_string(ipc_packet *packet);
const char **ipc_strings(ipc_packet *packet, size_t *count);
