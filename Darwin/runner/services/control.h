#pragma once

#include "shared/ipc.h"

// Returns the ID of the reply, or errno if none comes.
uint64_t darwin_control_request(ipc_packet *request);
