#pragma once

#include <dispatch/dispatch.h>
#include <mach/mach.h>

dispatch_source_t darwin_crash_receiver(pid_t owner, mach_port_t *port);
