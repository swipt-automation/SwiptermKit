#pragma once

#include "shared/ipc.h"

#include <sys/socket.h>

enum : uint16_t {
    // Below the ports that XNU hands out itself (49152..65535).
    DARWIN_PRIVATE_PORTS = 40000,
    DARWIN_PRIVATE_PORTS_END = 47104,
    DARWIN_DOORBELL_PORTS = 47104,
    DARWIN_DOORBELL_PORTS_END = 49152,
};

enum : uint64_t {
    DARWIN_DOORBELL_MAGIC = 0x5357505444424C31ULL,
};

typedef struct {
    uint64_t magic;
    uint8_t token[16];
} darwin_doorbell_frame;

enum { DARWIN_MDNS_PORT = 5353 };

bool darwin_port_multicast(const struct sockaddr *address, socklen_t length);
int darwin_port_bind(const darwin_container *container, int fd, struct sockaddr *address, socklen_t length,
                     bool *native_udp);
int darwin_port_listen(const darwin_container *container, int fd, int backlog);
// Private ports only accept connections from this device. XNU lets others reach them, even when IP_BOUND_IF limits the
// listener to the loopback interface.
int darwin_port_accept(const darwin_container *container, int fd, struct sockaddr_storage *peer, socklen_t *length);
// Changes the port of a listener of the container to its private port.
void darwin_port_to_device(const darwin_container *container, int fd, struct sockaddr *address, socklen_t length);
// Changes a private port to the port that the container knows. `local` is whether the address is known to be one of
// this device.
void darwin_port_to_guest(const darwin_container *container, struct sockaddr *address, socklen_t length, bool local,
                          uint8_t proto);
// The port behind a private port, or the port itself.
uint16_t darwin_port_guest(const darwin_container *container, uint16_t port, uint8_t proto);
uint8_t darwin_port_socket_proto(int fd);
// Returns false unless the socket is bound to a private port and receives connections or datagrams.
bool darwin_port_describe(const darwin_container *container, int fd, ipc_listener *listener);
bool darwin_port_is_local(const struct sockaddr *address);
void darwin_port_adopt_socket(int fd);
void darwin_port_sync_options(int source_fd, int target_fd);

bool darwin_port_udp_is_private(const darwin_container *container, int fd, uint16_t *device_port_out);
bool darwin_port_udp_from_relay(const darwin_container *container, uint16_t device_port, struct sockaddr_storage *peer,
                                socklen_t *peer_len, struct sockaddr_storage *local_out, socklen_t *local_len_out);
bool darwin_port_udp_to_relay(const darwin_container *container, int fd, struct sockaddr_storage *dest,
                              socklen_t *dest_len);

// Returns a descriptor or a negative error code. Replacing the destination consumes the source in either case.
int darwin_port_claim_handoff(const darwin_container *container, const uint8_t token[16],
                              struct sockaddr_storage *peer_out, socklen_t *peer_len_out);
int darwin_port_replace_fd(int source_fd, int target_fd);
