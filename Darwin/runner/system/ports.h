#pragma once

#include "shared/common.h"

#include <sys/socket.h>

// Binds a TCP or UDP socket to the private port of the port in `address`, and other sockets to `address` itself.
int darwin_port_bind(int fd, struct sockaddr *address, socklen_t length);
int darwin_port_listen(int fd, int backlog);
// Readies a socket and the address that it is about to reach.
void darwin_port_connect(int fd, struct sockaddr *address, socklen_t length);
// Changes the port of a listener of the container to its private port.
void darwin_port_to_device(struct sockaddr *address, socklen_t length);
// Changes a private port to the port that the container knows. `local` is whether the address is known to be one of
// this device.
void darwin_port_to_guest(struct sockaddr *address, socklen_t length, bool local);
// The port behind a private port, or the port itself.
uint16_t darwin_port_guest(uint16_t port);

// Tells the host which sockets of this process receive connections or datagrams.
void darwin_ports_update(void);
bool darwin_ports_tracked(int fd);
// Reports the sockets that the program was started with.
void darwin_ports_start(void);
void darwin_ports_forked(void);
void darwin_ports_reset(void);
