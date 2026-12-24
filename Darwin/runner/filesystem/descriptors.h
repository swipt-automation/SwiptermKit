#pragma once

#include "shared/descriptors.h"
#include "shared/proc_info.h"

#include <sys/resource.h>

int darwin_fd_init(void);
int darwin_fd_enter(void);
void darwin_fd_limit_updated(const struct rlimit *limit);
bool darwin_fd_public(int fd);
int darwin_fd_lift(int fd);
int darwin_fd_created(int fd);
int darwin_fd_created_from(int fd, int source, bool allow_lift);
// Copies the descriptor to a number that the program does not see.
int darwin_fd_reserve(int fd);
int darwin_fd_list(darwin_fd_info **out);

int shim_getdtablesize(void);
int shim_getrlimit(int resource, struct rlimit *limit);
int shim_setrlimit(int resource, const struct rlimit *limit);
