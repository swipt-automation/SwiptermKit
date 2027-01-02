#pragma once

#include "darwin_broker.h"
#include "shared/registry.h"
#include "worker/launch.h"

typedef struct {
    mach_port_t *items;
    size_t count;
    size_t capacity;
} payload_ports;

// Takes over the right.
void payload_add_port(payload_ports *ports, mach_port_t port);
void payload_ports_free(payload_ports *ports);
void payload_state(launch_state *state, const darwin_slot *slot, sigset_t mask);
int payload_add_file(payload_ports *ports, int fd);
int payload_directory(payload_ports *ports, int fd);
// Adds the descriptors of the program that a fork or an execve(2) passes on.
int payload_open_files(payload_ports *ports, launch_fd **fds_out, uint32_t *count_out, bool forking);
// Changes to the directory and puts the descriptors in place.
int payload_take_files(const mach_port_t *ports, const launch_fd *fds, size_t count, bool has_virtual_cwd,
                       char **error_message);
void payload_apply_state(const launch_state *state);

int program_init(char **error_message);
void program_end_session(void);
// Starts the program of a slot on its own stack.
int program_launch(darwin_assignment *assignment, char **error_message);
[[noreturn]] void program_replace(void);
// Removes everything that belongs to the program.
void program_discard(void);
void program_close_files(bool only_close_on_exec);
void program_reset_limits(void);
// The limits of the process, and whether the program changed one.
extern struct rlimit program_limits[RLIM_NLIMITS];
extern bool program_limits_changed;
void program_limit_changed(int resource, const struct rlimit *limit);
// Descriptors that the system opened in the process before the first program.
extern fd_set program_host_files;
// Remembers the descriptors that belong to the process instead of a program.
void program_record_files(void);
uint64_t program_host_fd_mask(void);
uint64_t program_idle_fd_mask(void);
bool program_host_file(int fd);
void program_host_file_closed(int fd);
bool program_guarded_fd_type(int fd, uint32_t type);
bool program_guarded_fd(int fd);
bool program_has_guarded_files(void);
