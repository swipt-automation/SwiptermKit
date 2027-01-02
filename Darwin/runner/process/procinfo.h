#pragma once

#include "shared/proc_info.h"
#include "shared/program.h"

#include <mach/message.h>

pid_t darwin_visible_parent(pid_t pid);
const char *darwin_proc_name(const char *path);
// The process of a worker that the kernel knows as `host_pid`, or 0.
pid_t darwin_member_of_host(pid_t host_pid);
// Host frameworks such as NSXPCConnection expose audit tokens carrying the host pid.
pid_t darwin_token_member(const audit_token_t *token);
#ifdef DARWIN_WORKER
#include "darwin_broker.h"

// The process that the kernel knows a virtual one as.
pid_t darwin_host_pid(const darwin_slot *slot, pid_t pid);
bool darwin_describe_process(pid_t pid, darwin_process_info *info);
#else
static inline pid_t darwin_host_pid(const darwin_slot *slot, pid_t pid) {
    (void)slot;
    return pid;
}
#endif
// Returns the number of descriptors that are visible in the process, or a negative error code.
int darwin_member_fds(pid_t host_pid, darwin_fd_info **out);
int darwin_proc_program(const darwin_slot *slot, pid_t pid, darwin_program *program);

typedef struct {
    void *old;
    size_t capacity;
    size_t index;
} darwin_sysctl_request;

int darwin_sysctl_out(darwin_sysctl_request *request, const void *data, size_t size);
int darwin_sysctl_procs(int selector, const int *name, u_int length, darwin_sysctl_request *request);
int darwin_sysctl_procargs(const int *name, u_int length, bool with_argc, darwin_sysctl_request *request);
