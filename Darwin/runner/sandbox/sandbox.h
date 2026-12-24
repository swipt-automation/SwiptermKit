#pragma once

#include "shared/namespace.h"

int darwin_sandbox_load(const char *profile);
const char *darwin_sandbox_profile(void);
// Issues the extension com.apple.sandbox.pty for a slave terminal to the sandbox of the process.
void darwin_sandbox_issue_pty(const struct stat *slave);
// Called after a program asked for access to the slave of a terminal with ioctl(2).
void darwin_terminal_granted(int master);
// A value that tells the terminal apart from others that get the same device number. Returns false without a master.
bool darwin_terminal_identity(const struct stat *slave, uint32_t *identity);
bool darwin_sandbox_permits(const char *operation, const darwin_node *node, mode_t type);
