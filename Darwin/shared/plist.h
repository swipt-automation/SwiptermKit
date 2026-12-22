#pragma once

#include <xpc/xpc.h>

xpc_object_t xpc_create_from_plist(const void *bytes, size_t length) XPC_RETURNS_RETAINED;

xpc_object_t darwin_plist_read(int fd);
