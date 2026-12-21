#pragma once

#include "darwin_internal.h"

#include <mach/message.h>
#include <sys/socket.h>
#include <sys/un.h>

typedef enum : mach_msg_id_t {
    PORT_RELAY_PUT = 1,
    PORT_RELAY_GET = 2,
    PORT_RELAY_DROP = 3,
} port_relay_op;

#pragma pack(push, 4)
typedef struct {
    mach_msg_header_t header;
    uint64_t token;
} port_relay_simple;

typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t port;
    uint64_t token;
} port_relay_complex;

typedef union {
    mach_msg_header_t header;
    struct {
        port_relay_simple simple;
        mach_msg_trailer_t trailer;
    } in_simple;
    struct {
        port_relay_complex complex;
        mach_msg_trailer_t trailer;
    } in_complex;
} port_relay_buffer;
#pragma pack(pop)

typedef enum : uint32_t {
    IPC_COMMAND,
    IPC_TERMINAL_RAW,
    IPC_TERMINAL_SIZE,
    IPC_FINISH,
    IPC_LOOKUP,
    IPC_REGISTER,
    IPC_VERSION,
    IPC_MESSAGE,
    IPC_REPLY,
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

int ipc_socket(darwin_container *container, const char *name, bool listen);
int ipc_accept(int listener);
pid_t ipc_peer(int socket);
bool ipc_send(int fd, const ipc_packet *packet);
bool ipc_receive(int fd, ipc_packet *packet);
void ipc_dispose(ipc_packet *packet);
void ipc_append(ipc_packet *packet, const void *data, size_t length);
void ipc_add_string(ipc_packet *packet, const char *string);
void ipc_add_strings(ipc_packet *packet, char *const *strings);
void ipc_add_fd(ipc_packet *packet, int fd);
const void *ipc_take(ipc_packet *packet, size_t length);
const char *ipc_string(ipc_packet *packet);
const char **ipc_strings(ipc_packet *packet, size_t *count);
