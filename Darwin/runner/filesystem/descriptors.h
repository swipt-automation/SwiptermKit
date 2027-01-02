#pragma once

#include "shared/descriptors.h"
#include "shared/proc_info.h"

#include <poll.h>
#include <sys/resource.h>

enum : uint8_t {
    DARWIN_UDP_SOCKET = 1,
    DARWIN_UDP_JOINED = 2,
    DARWIN_UDP_SENT_MULTICAST = 4,
    DARWIN_UDP_NATIVE = 8,
};

uint8_t darwin_udp_flags(int fd);
void darwin_udp_mark(int fd, uint8_t flags);

darwin_fd_state darwin_fd_state_export(int fd);
// Finds the open descriptors that the kernel knows and that have a state.
uint32_t darwin_fd_states_collect(launch_fd fds[]);
void darwin_fd_states_import(const launch_fd *fds, size_t count);
void darwin_fd_state_reset(void);

int darwin_fd_init(void);
int darwin_fd_enter(void);
// Whether poll(2) takes this many files, or else fails with EINVAL.
bool darwin_fd_poll_permitted(nfds_t count);
void darwin_fd_limit_updated(const struct rlimit *limit);
bool darwin_fd_public(int fd);
bool darwin_fd_accessible(int fd);
int darwin_fd_limit(void);
int darwin_limit_get(int resource, struct rlimit *limit);
int darwin_limit_set(int resource, const struct rlimit *limit);

// Whether the descriptor is known to belong to the program. Those of host code are never known.
bool darwin_fd_claimed(int fd);
void darwin_fd_claim(int fd);
// darwin_fd_visible for a descriptor of this type that the kernel just listed. Corrects what is known about it.
bool darwin_fd_listed(int fd, uint32_t type);

// Completes what is known about a descriptor before others learn about it. Returns a negative error code to close it.
typedef int (^darwin_fd_setup)(int fd);
int darwin_fd_created_with(int fd, darwin_fd_setup setup);
int darwin_fd_imported_with(int fd, darwin_fd_setup setup);
// For a new open file whose number host code relies on.
void darwin_fd_created_at(int fd);
// Copies the descriptor to a free number. `fd_flags` are those of F_SETFD.
int darwin_fd_duplicate(int source, int minimum, int fd_flags);
// Copies the descriptor to `target`. The source can be one that the program does not see, about which nothing is known.
int darwin_fd_copy(int source, int target, int fd_flags);
// The same for an open file that `setup` puts in place of the one that the kernel has.
int darwin_fd_placed_with(int source, int target, int fd_flags, darwin_fd_setup setup);
// shim_close for a descriptor that is known to be visible, without telling the host about listeners.
int darwin_fd_discard(int fd);

int darwin_fd_replace(int source_fd, int target_fd);
void darwin_fd_unlimited_enter(void);
void darwin_fd_unlimited_leave(void);
void darwin_fd_unlimited_restored(void);
// Runs what the limit of the program would not permit for such a number, and returns its result.
int darwin_fd_unlimited(int (^operation)(void));
int darwin_fd_list(darwin_fd_info **out);

int shim_getdtablesize(void);
int shim_getrlimit(int resource, struct rlimit *limit);
int shim_setrlimit(int resource, const struct rlimit *limit);
