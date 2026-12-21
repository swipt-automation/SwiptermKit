#pragma once

#include "darwin_internal.h"
#include <xpc/xpc.h>

xpc_object_t darwin_image_entitlements(const darwin_image *image) XPC_RETURNS_RETAINED;
int darwin_self_entitlements(bool der, void *buffer, size_t size);
