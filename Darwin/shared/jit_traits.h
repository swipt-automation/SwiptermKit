#pragma once

#include <stdbool.h>
#include <uuid/uuid.h>

typedef struct {
    // The LC_UUID of the executable, which every copy of the same build has, or null.
    uuid_t build;
    // Signed with com.apple.security.cs.allow-jit.
    bool expects_jit;
    // The hardened runtime refuses MAP_JIT to it.
    bool denies_jit;
} darwin_jit_traits;
