#pragma once

#include "shared/common.h"

typedef struct {
    uint16_t udp_socket;
    uint8_t udp_flags;
    bool non_terminal;
} darwin_fd_state;

typedef struct {
    alignas(uint64_t) int32_t fd;
    uint8_t fd_flags;
    darwin_fd_state state;
} launch_fd;

// Takes ownership, preserving negative errors. The result is above the program's soft limit. Use blocking I/O
// directly. Registering it with poll, select or kevent requires raising the limit first.
int darwin_fd_private(int fd);
bool darwin_fd_visible(int fd);
// These hand a descriptor to the program, which can give it another number.
// For an open file that this process just made.
int darwin_fd_created(int fd);
// For an open file that came from elsewhere, which can be of any kind.
int darwin_fd_imported(int fd);
