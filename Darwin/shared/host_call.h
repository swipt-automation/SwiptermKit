#pragma once

#include <errno.h>

// Evaluate a signed host result once, converting -1 to a negative error without changing the caller's errno.
// A -1 without an error gives zero, so readdir can report an entry, end of directory, or an error.
#define HOST_CALL(...)                                                                                                 \
    ({                                                                                                                 \
        int *const host_errno = __error();                                                                             \
        int host_saved = *host_errno;                                                                                  \
        *host_errno = 0;                                                                                               \
        __auto_type host_result = (__VA_ARGS__);                                                                       \
        if (host_result == -1) {                                                                                       \
            host_result = -*host_errno;                                                                                \
        }                                                                                                              \
        *host_errno = host_saved;                                                                                      \
        host_result;                                                                                                   \
    })
