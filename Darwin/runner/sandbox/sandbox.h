#pragma once

#include "shared/namespace.h"

#include <sys/socket.h>

int darwin_sandbox_load(const char *profile);
const char *darwin_sandbox_profile(void);
// Puts the process into a sandbox with the profile, inside of the one that it may have. Returns an error code, with a
// message in `error` if the profile is not valid.
int darwin_sandbox_apply(const char *source, const char *const *parameters, char **error);
// Returns 1 if the sandbox of `pid` denies the operation, or without one if there is a sandbox. Only `path` is a
// pointer of the program.
int darwin_sandbox_check(pid_t pid, const char *operation, bool names_path, const char *path);
// Issues the extension com.apple.sandbox.pty for a slave terminal to the sandbox of the process.
void darwin_sandbox_issue_pty(const struct stat *slave);
// Called after a program asked for access to the slave of a terminal with ioctl(2).
void darwin_terminal_granted(int master);
// Called after a program opened the slave of a terminal without open(2).
void darwin_terminal_opened(int slave);
// A value that tells the terminal apart from others that get the same device number. Returns false without a master.
bool darwin_terminal_identity(const struct stat *slave, uint32_t *identity);
// Whether the process may perform a network operation with the socket. `path` is that of a socket in the container.
bool darwin_sandbox_permits_network(const char *operation, int fd, const struct sockaddr *local,
                                    const struct sockaddr *remote, const char *path);
bool darwin_sandbox_permits(const char *operation, const darwin_node *node, mode_t type);
