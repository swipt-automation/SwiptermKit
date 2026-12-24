#pragma once

#include "LibSwiptermDarwin.h"
#include "shared/mounts.h"
#include "shared/registry.h"

struct swipterm_darwin_container {
    const char *run_path;
    const char *system_path;
    const char *data_path;
    const char *runner_path;
    darwin_registry *registry;
    darwin_vfs vfs;
    struct darwin_directory *directory;
    pthread_mutex_t directory_lock;
    struct darwin_services *services;
    struct darwin_usb *usb;
    swipterm_darwin_callbacks callbacks;
    // NULL when the runner runs the processes.
    const struct darwin_backend *backend;
    void *backend_context;
    int data_lock;
    int run_lock;
};
