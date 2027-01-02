#pragma once

#include <stddef.h>

// Enough for the text of strerror_r(3).
enum : size_t {
    DARWIN_ERROR_MAX = 128,
};

void darwin_set_error(char **error_message, const char *format, ...) __attribute__((format(printf, 2, 3)));
// Describes `error`, which it returns, unless it is 0 or something closer to the cause already did.
int darwin_error(char **error_message, const char *op, const char *path, int error);
void darwin_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
