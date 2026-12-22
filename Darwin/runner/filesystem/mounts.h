#pragma once

#include "shared/common.h"

int darwin_mounts_attach(void);
void darwin_mounts_lock(void);
void darwin_mounts_unlock(bool child);
