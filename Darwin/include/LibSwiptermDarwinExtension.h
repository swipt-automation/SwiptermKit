#ifndef LIBSWIPTERMDARWINEXTENSION_H
#define LIBSWIPTERMDARWINEXTENSION_H

#include "LibSwiptermDarwin.h"
#include "darwin_signer.h"

#include <mach/mach.h>

// Containers whose processes run in app extensions that call darwin_worker_run, instead of in the runner.

typedef enum : uint32_t {
    SWIPTERM_DARWIN_TERMINAL_OUTPUT = 1 << 0,
    SWIPTERM_DARWIN_TERMINAL_WRITABLE = 1 << 1,
    SWIPTERM_DARWIN_TERMINAL_EOF = 1 << 2,
} swipterm_darwin_terminal_event;

typedef enum : uint32_t {
    // Nothing waits for it yet, so an attempt must not bother anyone.
    SWIPTERM_DARWIN_DEBUG_AHEAD,
    SWIPTERM_DARWIN_DEBUG_REQUIRED,
} swipterm_darwin_debug_reason;

typedef struct {
    // How many extensions to keep ready. Up to twice as many wait for new processes after old ones ended.
    size_t idle_workers;

    // These are called in order on one thread and must not call swipterm_darwin_destroy.

    // Starts an extension and hands it `bootstrap`, a send right that the callee owns.
    void (*worker_launch)(void *context, uint64_t worker, mach_port_t bootstrap);
    void (*worker_kill)(void *context, uint64_t worker);
    // Neither is called for this worker again.
    void (*worker_ended)(void *context, uint64_t worker);
    // Takes the place of waitpid(2) for the processes that swipterm_darwin_spawn started, and may run before that
    // returns.
    void (*process_exited)(void *context, pid_t process, int status);
    void (*terminal_changed)(void *context, uint32_t terminal, swipterm_darwin_terminal_event events);

    // Whether worker_debug may succeed. Must not block. NULL without support for JIT.
    bool (*jit_available)(void *context);
    // Attaches a debugger that serves the JIT requests of the extension with the process identifier `pid`, and reports
    // to swipterm_darwin_worker_debugged without waiting for it here. NULL without support for JIT.
    void (*worker_debug)(void *context, uint64_t worker, pid_t pid, swipterm_darwin_debug_reason reason);
    // Touches `page_count` 16 KiB executable pages of `pid` once via a debugger and detaches, reporting completion to
    // swipterm_darwin_worker_pages_prepared. NULL when unavailable.
    void (*worker_prepare_pages)(void *context, uint64_t worker, pid_t pid, const uint64_t *pages, size_t page_count);
    // The file that remembers which programs generate code, which containers may share, or NULL.
    const char *jit_history;
    void *context;
} swipterm_darwin_workers;

// The runner path of `options` is not used. swipterm_darwin_spawn hands out process identifiers that only
// swipterm_darwin_kill knows, and swipterm_darwin_process_ended is not needed for them.
int swipterm_darwin_create_with_workers(const swipterm_darwin_options *options, const swipterm_darwin_workers *workers,
                                        swipterm_darwin_container **container_out, char **error_message);
// Reports that an extension could not be started or that its process ended, for a `reason` that may be NULL.
void swipterm_darwin_worker_ended(swipterm_darwin_container *container, uint64_t worker, const char *reason);
// Reports that a debugger attached, that it detached, or with an `error_message` that it could not attach or was lost.
void swipterm_darwin_worker_debugged(swipterm_darwin_container *container, uint64_t worker, bool attached,
                                     const char *error_message);
// Reports the outcome of worker_prepare_pages.
void swipterm_darwin_worker_pages_prepared(swipterm_darwin_container *container, uint64_t worker, int error,
                                           const char *error_message);
void swipterm_darwin_trim_idle_workers(swipterm_darwin_container *container, size_t keep);
int swipterm_darwin_kill(swipterm_darwin_container *container, pid_t process, int signal);

// Creates a terminal. Its slave descriptor is only good for swipterm_darwin_spawn, where a session takes it as its
// controlling terminal.
int swipterm_darwin_terminal_create(swipterm_darwin_container *container, unsigned short columns, unsigned short rows,
                                    uint32_t *terminal_out, int *slave_out);
void swipterm_darwin_terminal_close(swipterm_darwin_container *container, uint32_t terminal);
int swipterm_darwin_terminal_resize(swipterm_darwin_container *container, uint32_t terminal, unsigned short columns,
                                    unsigned short rows);
// Returns 0 at the end of the output, and -EAGAIN before a SWIPTERM_DARWIN_TERMINAL_OUTPUT event.
ssize_t swipterm_darwin_terminal_read(swipterm_darwin_container *container, uint32_t terminal, void *buffer,
                                      size_t size);
// Returns the number of bytes accepted, or -EAGAIN before a SWIPTERM_DARWIN_TERMINAL_WRITABLE event.
ssize_t swipterm_darwin_terminal_write(swipterm_darwin_container *container, uint32_t terminal, const void *buffer,
                                       size_t size);

#endif
