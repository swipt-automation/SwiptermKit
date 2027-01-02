#pragma once

#include "shared/host_call.h"

// Include last. Only HOST_CALL, defined before these identifiers are poisoned, can access the thread error.
#undef errno
#pragma GCC poison errno __error
