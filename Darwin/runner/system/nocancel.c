#include "runner/filesystem/filesystem.h"
#include "runner/shim.h"

#include <sys/types.h>

// The system calls behind the variadic functions take the last argument in a register instead of on the stack.

static int open_call(const char *path, int flags, mode_t mode) {
    return shim_open(path, flags, mode);
}
DARWIN_ENTRY_CANCELABLE(open_call)
DARWIN_CALL_CANCELABLE_AS(__open, open_call)
DARWIN_CALL_AS(__open_nocancel, open_call)

static int openat_call(int directory, const char *path, int flags, mode_t mode) {
    return darwin_open_at(directory, path, flags, mode);
}
DARWIN_ENTRY_CANCELABLE(openat_call)
DARWIN_CALL_CANCELABLE_AS(__openat, openat_call)
DARWIN_CALL_AS(__openat_nocancel, openat_call)

static int fcntl_call(int fd, int command, intptr_t argument) {
    return shim_fcntl(fd, command, argument);
}
DARWIN_ENTRY_CANCELABLE(fcntl_call)
DARWIN_CALL_CANCELABLE_AS(__fcntl, fcntl_call)
DARWIN_CALL_AS(__fcntl_nocancel, fcntl_call)
