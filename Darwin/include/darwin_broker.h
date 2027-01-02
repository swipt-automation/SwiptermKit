#ifndef DARWIN_BROKER_H
#define DARWIN_BROKER_H

#include "shared/jit_traits.h"

#include <mach/mach.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <uuid/uuid.h>

typedef struct darwin_broker darwin_broker;

typedef struct {
    uuid_t cache_uuid;
    uint64_t cache_base;
    uint64_t arena_base;
    uint64_t arena_size;
    uint64_t file_base;
    uint64_t host_fd_mask;
    pid_t pid;
} darwin_worker_identity;

typedef struct {
    const void *data;
    size_t size;
    // Send rights, which include file ports and memory entries. The sender keeps its own rights.
    const mach_port_t *ports;
    size_t port_count;
} darwin_payload;

typedef enum : uint32_t {
    DARWIN_PTY_EVENT_OUTPUT = 1 << 0,
    DARWIN_PTY_EVENT_WRITABLE = 1 << 1,
    DARWIN_PTY_EVENT_EOF = 1 << 2,
} darwin_pty_event;

typedef enum : uint32_t {
    // Nothing waits for it yet, so an attempt must not bother anyone.
    DARWIN_DEBUG_AHEAD,
    DARWIN_DEBUG_REQUIRED,
} darwin_debug_reason;

// Called in order on a thread of the broker, without its lock held.
typedef struct {
    // Starts a worker and hands it `bootstrap`. The callee owns this send right.
    void (*worker_launch)(void *context, uint64_t worker, mach_port_t bootstrap);
    void (*worker_kill)(void *context, uint64_t worker);
    void (*worker_ended)(void *context, uint64_t worker);
    // `message` describes the error, or is NULL.
    void (*process_started)(void *context, pid_t process, int error, const char *message);
    // Any process of the workers ended. Its identifier may be in use again afterwards.
    void (*process_ended)(void *context, pid_t process);
    // A process of darwin_broker_spawn ended.
    void (*process_exited)(void *context, pid_t process, int status);
    void (*pty_changed)(void *context, uint32_t pty, darwin_pty_event events);
    // Attaches a debugger that serves the JIT requests of the worker with the process identifier `pid`, and reports to
    // darwin_broker_worker_debugged. NULL without support for JIT.
    void (*worker_debug)(void *context, uint64_t worker, pid_t pid, darwin_debug_reason reason);
    // Touches `page_count` 16 KiB executable pages of `pid` once via a debugger and detaches, reporting completion to
    // darwin_broker_worker_pages_prepared. NULL when unavailable.
    void (*worker_prepare_pages)(void *context, uint64_t worker, pid_t pid, const uint64_t *pages, size_t page_count);
} darwin_broker_callbacks;

// Connects a worker to an image volume that the host serves.
typedef struct {
    mach_port_t shm_ro_entry;
    size_t shm_size;
    mach_port_t offsets_entry;
    mach_port_t ring_rw_entry;
    size_t ring_size;
    int doorbell_fd;
    int vnode_fd;
    int image_ro_fd;
} darwin_fs_attachment;

typedef struct {
    // Launched ahead of use. Up to twice as many stay after their processes ended.
    size_t idle_workers;
    darwin_broker_callbacks callbacks;
    // Prepares a file whose code a worker is about to map, on any thread and possibly at the same time as others. The
    // broker closes the descriptor it returns, and frees the description of an error. `source_fd` is -1 for the file
    // `inode` of the image volume `device`.
    int (*sign)(void *context, int source_fd, dev_t device, ino_t inode, off_t slice_offset, size_t slice_size,
                int *fd_out, uint8_t digest_out[32], char **error_message);
    // Hands over what `out` receives. Called on any thread, for the first use of the volume by the worker.
    int (*fs_attach_worker)(void *context, uint64_t worker, dev_t device, darwin_fs_attachment *out);
    // The end of a worker that has been attached to a volume.
    void (*fs_worker_ended)(void *context, uint64_t worker);
    // Whether worker_debug may succeed. Called with the lock of the broker held. NULL when it cannot.
    bool (*jit_available)(void *context);
    // The file that remembers which programs generate code, which brokers may share, or NULL.
    const char *jit_history;
    // Reports what a process with this name used since the last call, in the unit of mach_absolute_time and in
    // nanojoules. Called with the lock of the broker held.
    void (*process_used)(void *context, const char *name, uint64_t cpu_ticks, uint64_t energy);
    void *context;
    // Copied and handed to every worker.
    const void *worker_data;
    size_t worker_data_size;
    mach_port_t service_port;
} darwin_broker_options;

// Host functions return 0 or an errno value unless they return a count, which is negated on error.
int darwin_broker_create(const darwin_broker_options *options, darwin_broker **broker_out);
// Kills all workers. Must not be called from a callback.
void darwin_broker_destroy(darwin_broker *broker);
// Reports that a worker could not be launched or that its process ended, for a `reason` that may be NULL.
void darwin_broker_worker_ended(darwin_broker *broker, uint64_t worker, const char *reason);
// Reports that a debugger attached, that it detached, or with an `error_message` that it could not attach or was lost.
void darwin_broker_worker_debugged(darwin_broker *broker, uint64_t worker, bool attached, const char *error_message);
// Reports the outcome of worker_prepare_pages.
void darwin_broker_worker_pages_prepared(darwin_broker *broker, uint64_t worker, int error, const char *error_message);
void darwin_broker_trim_idle(darwin_broker *broker, size_t keep);
int darwin_broker_ended_slot(darwin_broker *broker);
// Starts a session leader. `pty` becomes its controlling terminal unless it is 0.
int darwin_broker_spawn(darwin_broker *broker, const darwin_payload *payload, uint32_t pty, pid_t *process_out);
// Returns the process that runs in the worker with the identifier `pid`, or 0.
pid_t darwin_broker_process_of_worker(darwin_broker *broker, pid_t pid);
int darwin_broker_kill(darwin_broker *broker, pid_t process, int signal);
// Calls `process_used` for the processes that run.
void darwin_broker_count_usage(darwin_broker *broker);

// The functions below are for workers. They return 0 or an errno value.

typedef enum : uint32_t {
    DARWIN_ASSIGNMENT_FORK,
    DARWIN_ASSIGNMENT_SPAWN,
    DARWIN_ASSIGNMENT_EXEC,
} darwin_assignment_kind;

typedef struct {
    darwin_assignment_kind kind;
    pid_t process;
    pid_t parent;
    pid_t group;
    pid_t session;
    uint32_t pty;
    mach_port_t broker;
    // Valid until darwin_client_assignment_dispose. The receiver owns the rights and may take them by clearing entries.
    const void *data;
    size_t size;
    mach_port_t *ports;
    size_t port_count;
    void *storage;
} darwin_assignment;

typedef struct {
    pid_t process;
    pid_t parent;
    pid_t group;
    pid_t session;
    uint32_t pty;
    // The foreground group of the terminal.
    pid_t foreground;
    bool stopped;
    bool zombie;
} darwin_process_info;

typedef struct {
    sigset_t ignored;
    sigset_t caught;
    bool no_child_stop;
    bool no_child_wait;
} darwin_signal_state;

typedef enum : uint32_t {
    DARWIN_EVENT_SIGNAL,
    DARWIN_EVENT_GROUP,
    DARWIN_EVENT_WATCH,
    // The program did not use the debugger that is attached.
    DARWIN_EVENT_DETACH_DEBUGGER,
} darwin_event_kind;

typedef struct {
    darwin_event_kind kind;

    union {
        struct {
            uint64_t sequence;
            int number;
            int code;
            pid_t sender;
            int status;
        } signal;

        struct {
            pid_t parent;
            pid_t group;
            pid_t session;
            uint32_t pty;
        } group;

        struct {
            uint64_t id;
            pid_t process;
            uint32_t flags;
            int64_t data;
        } watch;
    };
} darwin_event;

// Copies the data that the host has for workers to `data`.
int darwin_client_hello(mach_port_t bootstrap, const darwin_worker_identity *identity, mach_port_t *control_out,
                        void *data, size_t capacity);
// Has the host touch `page_count` 16 KiB executable pages of this worker once via a debugger and detach.
int darwin_client_prepare_pages(mach_port_t bootstrap, const uintptr_t *pages, size_t page_count, char *message,
                                size_t capacity);
// Reports that the worker is able to run a process, after its start and after each process that it returned from.
int darwin_client_idle(mach_port_t bootstrap);
int darwin_client_idle_fds(mach_port_t bootstrap, uint64_t host_fd_mask);
// Reports that the worker cannot start and is about to exit. The broker launches no others until a process needs one.
// `message` describes the error, or is NULL.
int darwin_client_start_failed(mach_port_t bootstrap, int error, const char *message);
int darwin_client_receive_assignment(mach_port_t control, darwin_assignment *assignment);
void darwin_client_assignment_dispose(darwin_assignment *assignment);
// Reports, without waiting, that the worker is about to do what no other worker can repeat for the assignment, which
// includes to run code of the guest. The broker does not hand it to another worker afterwards.
int darwin_client_begin(mach_port_t broker);
// Reports that the image of an assignment is in place and waits until it may run. `events_out` receives the port whose
// events darwin_client_receive_event returns. `jit` is NULL for a fork.
int darwin_client_ready(mach_port_t broker, const darwin_jit_traits *jit, mach_port_t *events_out);
// Reports that an assignment failed. The worker returns to the pool when `recycle_out` is set and must exit otherwise.
int darwin_client_fail(mach_port_t broker, int error, const char *message, bool clean, bool *recycle_out);
int darwin_client_receive_event(mach_port_t events, darwin_event *event);

int darwin_client_fork(mach_port_t broker, const darwin_payload *payload, pid_t *process_out);
int darwin_client_spawn(mach_port_t broker, const darwin_payload *payload, pid_t *process_out);
// Moves the process to another worker. On success the caller stops its other threads, commits and exits.
int darwin_client_exec_prepare(mach_port_t broker, const darwin_payload *payload);
int darwin_client_exec_commit(mach_port_t broker);
// Reports that the worker replaced its program with the one called `name`.
int darwin_client_executed(mach_port_t broker, const darwin_signal_state *state, const darwin_jit_traits *jit,
                           const char *name);
int darwin_client_exit(mach_port_t broker, int status, bool clean, bool *recycle_out);

// Takes the options of waitid(2). Returns EINTR when a signal handler ran before a child was reported. `process_out` is
// 0 when WNOHANG found none. `usage_out` includes the children that the child waited for, and may be NULL.
int darwin_client_wait(mach_port_t broker, pid_t process, int options, pid_t *process_out, int *status_out,
                       struct rusage *usage_out);
int darwin_client_child_usage(mach_port_t broker, struct rusage *usage_out);
int darwin_client_kill(mach_port_t broker, pid_t process, int signal);
int darwin_client_set_group(mach_port_t broker, pid_t process, pid_t group);
int darwin_client_set_session(mach_port_t broker, pid_t *session_out);
int darwin_client_process_info(mach_port_t broker, pid_t process, darwin_process_info *info);
// Finds the process that runs in the worker with the identifier `pid`.
int darwin_client_process_of_worker(mach_port_t broker, pid_t pid, pid_t *process_out);
int darwin_client_set_signal_state(mach_port_t broker, const darwin_signal_state *state);
// Reports that the default action of the signal event with `sequence` stopped the process.
int darwin_client_stopped(mach_port_t broker, int signal, uint64_t sequence);
int darwin_client_set_timer(mach_port_t broker, uint64_t value_us, uint64_t interval_us, uint64_t *old_value_us,
                            uint64_t *old_interval_us);
int darwin_client_watch_process(mach_port_t broker, pid_t process, uint32_t flags, uint64_t id, mach_port_t notify);
int darwin_client_unwatch_process(mach_port_t broker, uint64_t id);

int darwin_client_fs_attach(mach_port_t broker, dev_t device, darwin_fs_attachment *out);

typedef struct {
    uint64_t image_id;
    uint64_t slot_base;
    uint64_t slot_size;
    // The signed copy, whose slice starts at offset 0.
    int fd;
} darwin_prepared_image;

// Allocates a deterministic image VA slot and returns the signed copy to map there. The caller frees the description of
// an error, which may be NULL. `source_fd` is -1 for the file `inode` of the image volume `device`.
int darwin_client_sign_prepare(mach_port_t broker, int source_fd, dev_t device, ino_t inode, off_t slice_offset,
                               size_t slice_size, size_t vmsize, darwin_prepared_image *out, char **error_message);

bool darwin_client_jit_available(mach_port_t broker);
// Has a debugger attached to the worker, unless one is already, and keeps it until the program ends. Makes nothing but
// system calls. `message` receives the description of an error, or an empty string.
int darwin_client_use_jit(mach_port_t broker, bool traced, char *message, size_t capacity);
// Whether another worker suits a program with these traits better than this one.
bool darwin_client_prefers_jit(mach_port_t broker, const darwin_jit_traits *jit);

#endif
