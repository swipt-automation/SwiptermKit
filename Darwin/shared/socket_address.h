#pragma once

#include "shared/common.h"

#include <sys/socket.h>

typedef struct {
    struct sockaddr_storage storage;
    socklen_t length;
    // What a path in `storage` is relative to, unless it is empty.
    char directory[PATH_MAX];
} darwin_socket_address;

// Names the file `host`, whose path may be longer than an address holds.
int darwin_socket_address_set(const char *socket_directory, const char *host, darwin_socket_address *out);
bool darwin_socket_address_enter(const darwin_socket_address *address);
void darwin_socket_address_leave(const darwin_socket_address *address);
