#pragma once

#include "shared/jit_traits.h"
#include "shared/registry.h"

#include <sys/resource.h>

// What a service starts with in place of what the host has.
typedef struct {
    bool present;
    mode_t umask;
    int priority;
    // The resources whose limits to set, one bit each.
    uint32_t soft;
    uint32_t hard;
    struct rlimit limits[RLIM_NLIMITS];
} darwin_program_attributes;

typedef struct {
    char *path;
    char *exec_path;
    char **argv;
    char **envp;
    char *sandbox;
    // The directory that chroot(2) set.
    char *root;
    bool session;
    bool proxy;
    bool prepared;
    darwin_jit_traits jit;
    darwin_program_attributes attributes;
} darwin_program;

int darwin_program_read(darwin_container *container, const darwin_slot *slot, darwin_program *program);
int darwin_program_write(darwin_container *container, darwin_slot *slot, const darwin_program *program);
int darwin_program_link(darwin_container *container, const darwin_slot *from, darwin_slot *to);
void darwin_program_free(darwin_program *program);
