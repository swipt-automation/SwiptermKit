#pragma once

#include "shared/common.h"

#include <sys/ucontext.h>

bool darwin_jit_fault(const ucontext_t *context);
