#pragma once

#include "darwin_internal.h"

pid_t darwin_visible_parent(pid_t pid);
const char *darwin_proc_name(const char *path);
int darwin_proc_program(const darwin_slot *slot, pid_t pid, darwin_program *program);

typedef struct {
    void *old;
    size_t capacity;
    size_t index;
} darwin_sysctl_request;

int darwin_sysctl_out(darwin_sysctl_request *request, const void *data, size_t size);
int darwin_sysctl_procs(int selector, const int *name, u_int length, darwin_sysctl_request *request);
int darwin_sysctl_procargs(const int *name, u_int length, bool with_argc, darwin_sysctl_request *request);
