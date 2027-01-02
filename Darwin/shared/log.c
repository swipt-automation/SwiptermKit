#include "shared/log.h"

#include "shared/allocation.h"
#include "shared/gate.h"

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
    process_free(*error_message);
    if (process_vasprintf(error_message, format, arguments) < 0) {
        *error_message = nullptr;
    }
    va_end(arguments);
}
DARWIN_ENTRY(darwin_set_error)

int darwin_error(char **error_message, const char *op, const char *path, int error) {
    if (error && error_message && !*error_message) {
        char description[DARWIN_ERROR_MAX];
        strerror_r(error, description, sizeof(description));
        darwin_set_error(error_message, "%s %s: %s", op, path, description);
    }
    return error;
}
DARWIN_ENTRY(darwin_error)

void darwin_log(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vdprintf(STDERR_FILENO, format, arguments);
    va_end(arguments);
}
DARWIN_ENTRY(darwin_log)
