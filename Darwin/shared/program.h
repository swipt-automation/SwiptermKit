#pragma once

#include "shared/descriptors.h"
#include "shared/fs_protocol.h"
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
    // Runs with the priority of PRIO_DARWIN_BG.
    bool background;
    bool low_priority_io;
    bool low_priority_background_io;
    // Ignores SIGTERM.
    bool ignores_termination;
    // Stops before the program starts, until a debugger continues it.
    bool suspended;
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
    fs_transfer_ref transfer;
    launch_fd *fds;
    uint32_t fd_count;
    darwin_jit_traits jit;
    darwin_program_attributes attributes;
} darwin_program;

int darwin_program_read(darwin_container *container, const darwin_slot *slot, darwin_program *program);
int darwin_program_write(darwin_container *container, darwin_slot *slot, const darwin_program *program);
int darwin_program_link(darwin_container *container, const darwin_slot *from, darwin_slot *to);
void darwin_program_free(darwin_program *program);
