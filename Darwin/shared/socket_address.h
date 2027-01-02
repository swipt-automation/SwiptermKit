#pragma once

#include "shared/common.h"

#include <sys/socket.h>

// As long as XNU takes an address (xnu-12377.1.9, bsd/kern/uipc_syscalls.c, getsockaddr).
typedef union {
    struct sockaddr_storage storage;
    uint8_t bytes[SOCK_MAXADDRLEN];
} darwin_address_buffer;

typedef struct {
    union {
        struct sockaddr_storage storage;
        darwin_address_buffer buffer;
    };

    socklen_t length;
    // What a path in `storage` is relative to, unless it is empty.
    char directory[PATH_MAX];
} darwin_socket_address;

// Names the file `host`, whose path may be longer than an address holds.
int darwin_socket_address_set(const char *socket_directory, const char *host, darwin_socket_address *out);
bool darwin_socket_address_enter(const darwin_socket_address *address);
void darwin_socket_address_leave(const darwin_socket_address *address);
