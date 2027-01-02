#pragma once

#include "shared/common.h"

// Where host libraries create temporary files, as _dirhelper of the host returns it.
extern char darwin_host_temporary[];
// The bundle of the app or extension that this process belongs to, or empty.
extern char darwin_host_bundle[];

// Makes host libraries use the temporary directory of the user. Only the first call in a process has an effect.
void darwin_host_temporary_init(void);

char **darwin_environment_find(const char *name, size_t length);
// Undoes what host libraries changed in the variables of the program. Has to follow every change that the program
// makes.
void darwin_environment(void);
// The variables of the program in one allocation.
char **darwin_environment_copy(void);
