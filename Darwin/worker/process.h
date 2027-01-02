#pragma once

#include "darwin_broker.h"
#include "shared/common.h"
#include "shared/program.h"

#include <signal.h>
#include <sys/resource.h>

// Attributes of posix_spawn(2) that take effect once the program is loaded. If the calling process goes on with it, a
// failure ends the process.
typedef struct {
    bool set_group;
    bool set_session;
    bool suspended;
    pid_t group;
} process_attributes;

// The virtual process that the worker runs.
typedef struct {
    pid_t id;
    // The proxy thread updates these when the broker reports a change.
    _Atomic pid_t parent;
    _Atomic pid_t group;
    _Atomic pid_t session;
    _Atomic uint32_t pty;
    mach_port_t broker;
    bool signals_published;
    // Those that the program that starts still has to get.
    process_attributes attributes;
    // What the worker used before the process started, and what the process used in other workers.
    struct rusage unrelated;
    struct rusage previous;
} worker_process_state;

extern worker_process_state worker_process;

void process_attach(const darwin_assignment *assignment);
// Fetches the group, session and terminal again.
void process_refresh(void);

// Ends the program without running handlers or flushing streams.
[[noreturn]] void worker_exit(int status);
[[noreturn]] void worker_terminate(int signal);

// Forgets the locks that the threads of a program left behind.
void worker_reset_locks(void);

// Ends the process, whose other threads are gone if it is `alone`. Returns if the worker can run another one.
void process_end(int status, bool alone);
// Ends the worker as well, by the signal. For a thread that crashed in the kernel layer, where it may hold what others
// wait for.
[[noreturn]] void process_crash(int signal);

pid_t guest_getpid(void);
pid_t guest_getppid(void);
pid_t guest_getpgrp(void);
pid_t guest_getpgid(pid_t process);
pid_t guest_getsid(pid_t process);
pid_t guest_setsid(void);
int guest_setpgid(pid_t process, pid_t group);
int guest_kill(pid_t process, int signal);
pid_t guest_waitpid(pid_t process, int *status, int options);
void process_usage(struct rusage *usage);
