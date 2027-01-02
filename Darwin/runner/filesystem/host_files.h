#pragma once

#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __OBJC__
dispatch_source_t darwin_host_file_source_create(dispatch_source_type_t type, uintptr_t handle, uintptr_t mask,
                                                 dispatch_queue_t queue) __attribute__((ns_returns_retained));
bool darwin_host_file_source_handle(dispatch_source_t source, uintptr_t *handle);
#endif
int host_fileport_makefd(mach_port_t port);
