#pragma once

#include "shared/container.h"

// What runs the processes of a container in place of the runner.
typedef struct darwin_backend {
    int (*spawn)(darwin_container *container, const swipterm_darwin_spawn_options *options, darwin_slot *slot,
                 pid_t *pid_out, char **error_message);
    int (*spawn_service)(darwin_container *container, const swipterm_darwin_spawn_options *options, darwin_slot *slot,
                         pid_t *pid_out, char **error_message);
    // Finds the process that runs in the host process `peer`, or 0.
    pid_t (*process_of)(darwin_container *container, pid_t peer);
    int (*kill)(darwin_container *container, pid_t process, int signal);
    void (*kill_all)(darwin_container *container);
    // Brings `usage` of the registry up to date.
    void (*count_usage)(darwin_container *container);
    void (*destroy)(darwin_container *container);
} darwin_backend;

int darwin_container_create(const swipterm_darwin_options *options, const darwin_backend *backend,
                            darwin_container **out, char **error_message);
