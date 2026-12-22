#pragma once

#include "shared/common.h"

int darwin_missing_init(void);

uintptr_t darwin_missing_symbol(const char *library, const char *name, uint32_t minimum_version);
void darwin_missing_symbol_check(uintptr_t address);
