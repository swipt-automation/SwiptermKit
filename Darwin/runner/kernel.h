#pragma once

#include <os/lock.h>

// The locks of the kernel layer that several of its files share. The first keeps the identity of the process, and the
// second its descriptors.
extern struct darwin_kernel_locks {
    os_unfair_lock exec;
    os_unfair_lock fd;
    os_unfair_lock ports;
    os_unfair_lock handoff;
} darwin_kernel_locks;
