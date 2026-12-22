#pragma once

#include <stdbool.h>

int darwin_sandbox_load(const char *profile);
const char *darwin_sandbox_profile(void);
bool darwin_sandbox_permits(const char *operation, const char *guest);
