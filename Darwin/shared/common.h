#pragma once

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

enum {
    DARWIN_PAGE_SIZE = 16384,
    DARWIN_PATH_MAX = 1024,
    DARWIN_PROCESS_NAME_SIZE = 33,
};

#define DARWIN_PAGE_ROUND(x) (((x) + DARWIN_PAGE_SIZE - 1) & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1))

typedef struct swipterm_darwin_container darwin_container;
