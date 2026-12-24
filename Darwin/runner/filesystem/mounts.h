#pragma once

#include "shared/common.h"

int darwin_mounts_attach(char **error_message);
void darwin_mounts_lock(void);
void darwin_mounts_unlock(bool child);
// Forgets what threads that no longer run were doing.
void darwin_mounts_reset(void);
