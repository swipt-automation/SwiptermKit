#ifndef DARWIN_WORKER_H
#define DARWIN_WORKER_H

#include <mach/mach.h>

// Runs container processes for the broker that launched this process with `bootstrap`, using
// Frameworks/libdarwin_runner.dylib next to the main executable. The calling thread becomes the main thread of each
// process, so it has to be the main thread, outside of any block of the main queue.
#ifdef __cplusplus
extern "C"
#endif
    __attribute__((noreturn)) void darwin_worker_run(mach_port_t bootstrap);

#endif
