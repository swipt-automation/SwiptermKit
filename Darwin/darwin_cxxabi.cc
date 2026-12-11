#include <cxxabi.h>
#include <exception>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <typeinfo>

extern "C" {
#include "darwin_libc.h"
}

namespace std {
using unexpected_handler = void (*)();
unexpected_handler set_unexpected(unexpected_handler handler) noexcept;
} // namespace std

namespace {

using handler = void (*)();

handler host_terminate;
std::unexpected_handler host_unexpected;

darwin_libc *guest_libc() {
    darwin_domain *domain = darwin_domain_current();
    return domain == nullptr ? nullptr : domain->libc;
}

// libc++abi's abort_message, on the guest's standard error and abort.
[[gnu::format(printf, 1, 2)]] void guest_message(const char *format, ...) {
    FILE *file = darwin_libc_current()->stderr_file;
    shim_fputs("libc++abi: ", file);
    va_list arguments;
    va_start(arguments, format);
    shim_vfprintf(file, format, arguments);
    va_end(arguments);
    shim_fputc('\n', file);
}

[[noreturn]] void guest_abort_message(const char *message) {
    guest_message("%s", message);
    shim_abort();
}

void terminate_dispatch() {
    darwin_libc *libc = guest_libc();
    if (libc == nullptr) {
        host_terminate();
        return;
    }
    handler current = __atomic_load_n(&libc->terminate_handler, __ATOMIC_ACQUIRE);
    if (current == nullptr) {
        darwin_cxxabi_default_terminate();
    }
    try {
        DARWIN_GUEST_CALL(void (*)(handler))(current);
    } catch (...) {
        guest_abort_message("terminate_handler unexpectedly threw an exception");
    }
    guest_abort_message("terminate_handler unexpectedly returned");
}

void unexpected_dispatch() {
    darwin_libc *libc = guest_libc();
    if (libc == nullptr) {
        host_unexpected();
        return;
    }
    handler current = __atomic_load_n(&libc->unexpected_handler, __ATOMIC_ACQUIRE);
    if (current == nullptr) {
        darwin_cxxabi_default_unexpected();
    }
    DARWIN_GUEST_CALL(void (*)(handler))(current);
    guest_abort_message("unexpected_handler unexpectedly returned");
}

void install() {
    darwin_objc_exceptions_init();
    host_terminate = std::set_terminate(terminate_dispatch);
    host_unexpected = std::set_unexpected(unexpected_dispatch);
}

} // namespace

extern "C" void darwin_cxxabi_init(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, install);
}

extern "C" [[noreturn]] void darwin_cxxabi_default_terminate(void) {
    std::type_info *type = abi::__cxa_current_exception_type();
    if (type == nullptr) {
        guest_abort_message("terminating");
    }
    try {
        darwin_objc_report_uncaught();
    } catch (...) {
    }
    const char *cause = darwin_libc_current()->unexpected_exception ? "unexpected" : "uncaught";
    char *demangled = abi::__cxa_demangle(type->name(), nullptr, nullptr, nullptr);
    const char *name = demangled != nullptr ? demangled : type->name();
    try {
        throw;
    } catch (const std::exception &exception) {
        guest_message("terminating due to %s exception of type %s: %s", cause, name, exception.what());
    } catch (...) {
        guest_message("terminating due to %s exception of type %s", cause, name);
    }
    free(demangled);
    shim_abort();
}

extern "C" [[noreturn]] void darwin_cxxabi_default_unexpected(void) {
    darwin_libc_current()->unexpected_exception = true;
    std::terminate();
}
