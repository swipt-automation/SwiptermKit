#pragma once

#include "shared/common.h"

// Where host libraries create temporary files, as _dirhelper of the host returns it.
extern char darwin_host_temporary[];

// Makes host libraries use the temporary directory of the user. Only the first call in a process has an effect.
void darwin_host_temporary_init(void);

char **darwin_environment_find(const char *name, size_t length);
// Returns the variables of the program after undoing the changes of host libraries. Has to follow every change that the
// program makes.
char **darwin_environment(void);
