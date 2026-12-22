#pragma once

#include "shared/ipc.h"

int darwin_control_request(ipc_kind kind, uint64_t id, const void *data, size_t length, void (^progress)(uint64_t),
                           void (^result)(const void *, size_t));
