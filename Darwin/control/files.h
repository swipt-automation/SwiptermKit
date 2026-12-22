#pragma once

#include "shared/common.h"

int darwin_file_provide(int directory, const char *rel, const void *content, size_t size, mode_t mode);
int darwin_link_copy(const char *source, int directory, const char *name);
int darwin_remove_tree(const char *path);
int darwin_path_error(char **error_message, const char *path, int error);
