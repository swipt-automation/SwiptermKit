#pragma once

#include "shared/common.h"

int darwin_map_file(const char *path, void **data, size_t *size);
int darwin_write_all(int fd, const void *bytes, size_t length);
void darwin_close(int fd);
