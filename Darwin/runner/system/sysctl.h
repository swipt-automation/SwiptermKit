#pragma once

#include <stddef.h>
#include <sys/types.h>

int shim_sysctl(int *name, u_int length, void *old, size_t *old_size, void *new_value, size_t new_size);
int shim_sysctlbyname(const char *name, void *old, size_t *old_size, void *new_value, size_t new_size);
