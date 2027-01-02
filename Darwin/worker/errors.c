#include "worker/handlers.h"
#include "worker/libc.h"
#include "worker/shim.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The functions of libc that end the process.

[[noreturn]] void guest_exit(int status);

static void print_message(int error, const char *format, va_list arguments) {
    fprintf(__stderrp, "%s: ", getprogname());
    if (format) {
        vfprintf(__stderrp, format, arguments);
        if (error >= 0) {
            fputs(": ", __stderrp);
        }
    }
    fprintf(__stderrp, "%s\n", error >= 0 ? strerror(error) : "");
}

[[noreturn]] static void shim_verrc(int status, int code, const char *format, va_list arguments) {
    print_message(code, format, arguments);
    guest_exit(status);
}
WORKER_SHIM(verrc)

[[noreturn]] static void shim_verr(int status, const char *format, va_list arguments) {
    shim_verrc(status, errno, format, arguments);
}
WORKER_SHIM(verr)

[[noreturn]] static void shim_verrx(int status, const char *format, va_list arguments) {
    print_message(-1, format, arguments);
    guest_exit(status);
}
WORKER_SHIM(verrx)

[[noreturn]] static void shim_errc(int status, int code, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    shim_verrc(status, code, format, arguments);
}
WORKER_SHIM(errc)

[[noreturn]] static void shim_err(int status, const char *format, ...) {
    int code = errno;
    va_list arguments;
    va_start(arguments, format);
    shim_verrc(status, code, format, arguments);
}
WORKER_SHIM(err)

[[noreturn]] static void shim_errx(int status, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    shim_verrx(status, format, arguments);
}
WORKER_SHIM(errx)

[[noreturn]] static void shim___assert_rtn(const char *function, const char *file, int line, const char *expression) {
    if (function == (const char *)-1) {
        fprintf(__stderrp, "Assertion failed: %s, file %s, line %d.\n", expression, file, line);
    } else {
        fprintf(__stderrp, "Assertion failed: (%s), function %s, file %s, line %d.\n", expression, function, file,
                line);
    }
    signals_abort();
}
WORKER_SHIM(__assert_rtn)

[[noreturn]] static void shim___stack_chk_fail(void) {
    signals_abort();
}
WORKER_SHIM(__stack_chk_fail)
