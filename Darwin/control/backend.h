#pragma once

#include "shared/container.h"

#include <termios.h>

// The host side of a terminal. `master` is a descriptor where the kernel provides it.
typedef struct {
    int master;
    uint32_t number;
} darwin_terminal;

typedef struct {
    int (*create)(darwin_container *container, darwin_terminal *terminal);
    void (*close)(darwin_container *container, const darwin_terminal *terminal);
    // Opens the side that belongs to processes.
    int (*open)(darwin_container *container, const darwin_terminal *terminal, int *fd);
    // Returns 0 while no process has the terminal open, and otherwise -EAGAIN when there is nothing to read.
    ssize_t (*read)(darwin_container *container, const darwin_terminal *terminal, void *buffer, size_t size);
    ssize_t (*write)(darwin_container *container, const darwin_terminal *terminal, const void *buffer, size_t size);
    int (*get_attributes)(darwin_container *container, const darwin_terminal *terminal, struct termios *attributes);
    int (*set_attributes)(darwin_container *container, const darwin_terminal *terminal,
                          const struct termios *attributes);
} darwin_terminals;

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
    darwin_terminals terminals;
} darwin_backend;

int darwin_container_create(const swipterm_darwin_options *options, const darwin_backend *backend,
                            darwin_container **out, char **error_message);
