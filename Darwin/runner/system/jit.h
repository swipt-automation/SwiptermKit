#pragma once

#include "shared/common.h"

#include <sys/ucontext.h>

#include <sys/types.h>

bool darwin_jit_fault(const ucontext_t *context);

// mmap(2) for everything but code from files, and for that from a signed file.
void *darwin_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset);
void *darwin_mmap_code(void *address, size_t size, int protection, int flags, int fd, off_t offset);
