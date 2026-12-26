#pragma once

#include "runner/loader/image.h"

#include <xpc/xpc.h>

// The entitlements of a process of the container, 0 being the current one.
xpc_object_t darwin_entitlements(pid_t pid) XPC_RETURNS_RETAINED;
// These answer csops.
int darwin_entitlements_blob(pid_t pid, bool der, void *buffer, size_t size);
int darwin_identifier_blob(pid_t pid, bool team, void *buffer, size_t size);
