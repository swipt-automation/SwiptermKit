#include "shared/log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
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

void darwin_log(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vdprintf(STDERR_FILENO, format, arguments);
    va_end(arguments);
}
