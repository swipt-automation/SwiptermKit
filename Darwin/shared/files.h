#pragma once

#include "shared/common.h"

int darwin_map_file(const char *path, void **data, size_t *size);
// The path of the working directory, which getcwd(3) uses malloc for. Returns -1 with errno on failure.
int darwin_host_directory(char path[PATH_MAX]);
// Like lchflags(2), which is no system call.
int darwin_host_lchflags(const char *path, uint32_t flags);
int darwin_write_all(int fd, const void *bytes, size_t length);
