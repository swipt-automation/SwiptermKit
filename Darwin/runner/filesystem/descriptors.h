#pragma once

#include "shared/descriptors.h"
#include "shared/proc_info.h"

int darwin_fd_init(void);
int darwin_fd_enter(void);
bool darwin_fd_public(int fd);
int darwin_fd_created(int fd);
int darwin_fd_list(darwin_fd_info **out);

int shim_getdtablesize(void);
