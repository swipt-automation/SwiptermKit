#pragma once

#include "shared/common.h"

// The directory that chroot(2) made the root of this process, as its path in the container. The root of the container
// is the empty string.
const char *darwin_root(void);
int darwin_root_set(const char *guest);

// Turns a path in the container into the one that the process sees.
void darwin_root_strip(char guest[DARWIN_PATH_MAX]);
