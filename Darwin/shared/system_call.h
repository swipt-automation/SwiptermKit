#pragma once

#include <stdint.h>

enum : uint32_t {
    DARWIN_SYSTEM_CALL = 0xd4001001,
    // Takes the place of DARWIN_SYSTEM_CALL in the signed copies of programs. It is undefined, so that it raises
    // SIGILL.
    DARWIN_SYSTEM_CALL_TRAP = 0x00005ca1,
};
