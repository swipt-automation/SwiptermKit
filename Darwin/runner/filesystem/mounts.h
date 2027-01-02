#pragma once

#include "shared/common.h"

int darwin_mounts_attach(char **error_message);
void darwin_mounts_fork_child(void);
// Forgets what threads that no longer run were doing.
void darwin_mounts_reset(void);
