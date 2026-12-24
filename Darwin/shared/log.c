#include "shared/log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void darwin_set_error(char **error_message, const char *format, ...) {
    if (error_message == nullptr) {
        return;
    }
    va_list arguments;
    va_start(arguments, format);
    free(*error_message);
    if (vasprintf(error_message, format, arguments) < 0) {
        *error_message = nullptr;
    }
    va_end(arguments);
}

int darwin_error(char **error_message, const char *op, const char *path, int error) {
    if (error && error_message && !*error_message) {
        darwin_set_error(error_message, "%s %s: %s", op, path, strerror(error));
    }
    return error;
}

void darwin_log(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vdprintf(STDERR_FILENO, format, arguments);
    va_end(arguments);
}
