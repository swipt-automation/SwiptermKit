#pragma once

#include <stdbool.h>

int darwin_command_lookup(const char *path, bool *found);
[[noreturn]] void darwin_command_proxy(void);
