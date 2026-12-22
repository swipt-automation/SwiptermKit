#pragma once

#include "shared/common.h"

#include <objc/objc.h>

bool darwin_is_class_symbol(const char *symbol);
uintptr_t darwin_host_class(const char *library, const char *symbol);
uintptr_t darwin_missing_class(const char *library, const char *symbol);
Class darwin_provided_class(Class cls);
