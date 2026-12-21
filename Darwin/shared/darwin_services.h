#pragma once

#include <mach/mach_types.h>

#if !DARWIN_RUNNER
int darwin_services_start(darwin_container *container);
void darwin_services_stop(darwin_container *container);
mach_port_t darwin_services_port(const darwin_container *container);
#else
int darwin_command_lookup(darwin_container *container, const char *path, bool *found);
[[noreturn]] void darwin_command_proxy(void);
#endif
