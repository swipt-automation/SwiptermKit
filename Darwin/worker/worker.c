#include "runner/filesystem/mounts.h"
#include "runner/loader/objc.h"
#include "runner/process/credentials.h"
#include "runner/runtime.h"
#include "shared/directory.h"
#include "shared/log.h"
#include "worker/control.h"
#include "worker/events.h"
#include "worker/fork.h"
#include "worker/shim.h"
#include "worker/loop.h"
#include "worker/process.h"
#include "worker/program.h"

#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <unistd.h>

darwin_container darwin_runtime;
darwin_slot *darwin_self;
__attribute__((section("__GUEST,__bss"))) darwin_program darwin_guest;
char **darwin_host_env;

static const struct darwin_locks unlocked = {
    .host_library = PTHREAD_MUTEX_INITIALIZER,
    .route = PTHREAD_MUTEX_INITIALIZER,
    .images = PTHREAD_MUTEX_INITIALIZER,
    .missing = PTHREAD_MUTEX_INITIALIZER,
    .xpc = PTHREAD_MUTEX_INITIALIZER,
    .bundles = PTHREAD_MUTEX_INITIALIZER,
    .command = PTHREAD_MUTEX_INITIALIZER,
    .exec = PTHREAD_MUTEX_INITIALIZER,
    .popen = PTHREAD_MUTEX_INITIALIZER,
    .fd = PTHREAD_MUTEX_INITIALIZER,
    .ports = PTHREAD_MUTEX_INITIALIZER,
};
struct darwin_locks darwin_locks = unlocked;

extern const void *_dyld_get_shared_cache_range(size_t *size);
extern bool _dyld_get_shared_cache_uuid(uuid_t uuid);

__attribute__((returns_twice)) extern int worker_save(jmp_buf);
[[noreturn]] extern void worker_restore(jmp_buf, int);

static jmp_buf loop;

void loop_continue(loop_action action) {
    worker_restore(loop, action);
}

static void perform(darwin_assignment *assignment) {
    static darwin_assignment current;
    switch ((loop_action)worker_save(loop)) {
    case LOOP_START: {
        current = *assignment;
        process_attach(&current);
        signals_block(nullptr);
        char *message = nullptr;
        int error;
        if (current.kind == DARWIN_ASSIGNMENT_FORK) {
            error = fork_restore(&current, &message);
            worker_taint();
        } else {
            error = program_launch(&current, &message);
        }
        darwin_log("darwin worker: %s\n", message ?: strerror(error));
        darwin_client_assignment_dispose(&current);
        bool recycle;
        if (darwin_client_fail(worker_process.broker, error, message, !worker_tainted, &recycle) != 0 || !recycle) {
            (_exit)(0);
        }
        free(message);
        program_close_files(false);
        break;
    }
    case LOOP_REPLACE:
        program_replace();
    case LOOP_IDLE:
        break;
    }
    program_discard();
    signals_discard();
    program_reset_limits();
    mach_port_deallocate(mach_task_self(), worker_process.broker);
}

static int start(size_t size, darwin_worker_identity *identity, char **error_message) {
    *identity = (darwin_worker_identity){.pid = (getpid)(), .arena_base = ARENA_BASE, .arena_size = size};
    size_t cache_size;
    identity->cache_base = (uint64_t)_dyld_get_shared_cache_range(&cache_size);
    _dyld_get_shared_cache_uuid(identity->cache_uuid);
    module_init();
    int error = darwin_error(error_message, "initialize", "the arena", arena_init(size))
                    ?: darwin_error(error_message, "initialize", "threads", threads_init());
    if (error) {
        return error;
    }
    program_record_files();
    heap_zone_init();
    error = darwin_error(error_message, "initialize", "stdio", stdio_init())
                ?: darwin_error(error_message, "initialize", "signals", signals_init());
    if (!error) {
        identity->host_fd_mask = program_host_fd_mask();
    }
    return error;
}

void worker_reset_locks(void) {
    darwin_locks = unlocked;
    if (pthread_mutex_trylock(&darwin_runtime.directory_lock) == 0) {
        pthread_mutex_unlock(&darwin_runtime.directory_lock);
    } else {
        darwin_runtime.directory = nullptr;
        darwin_users_init(&darwin_runtime);
    }
    darwin_mounts_reset();
}

static int open_container(char *path, char **error_message) {
    darwin_registry_virtual = true;
    darwin_host_env = *_NSGetEnviron();
    // Prime libsystem_coreservices's dispatch_once dirhelper cache while host TMPDIR is still in environ.
    char temp[PATH_MAX];
    confstr(_CS_DARWIN_USER_TEMP_DIR, temp, sizeof(temp));
    darwin_runtime.run_path = path;
    return darwin_registry_map(&darwin_runtime, false, error_message) ?: program_init(error_message);
}

void worker_run(mach_port_t bootstrap, size_t size) {
    static char run_path[PATH_MAX];
    darwin_worker_identity identity;
    mach_port_t control;
    char *message = nullptr;
    int error = start(size, &identity, &message);
    if (!error) {
        error = darwin_error(&message, "reach", "the broker",
                             darwin_client_hello(bootstrap, &identity, &control, run_path, sizeof(run_path)));
    }
    if (!error) {
        error = open_container(run_path, &message);
    }
    if (error) {
        darwin_log("darwin worker: %s\n", message);
        (_exit)(darwin_client_start_failed(bootstrap, error, message) ? 1 : 0);
    }
    program_record_files();
    // A program only has the descriptors that it is given.
    program_close_files(false);
    for (;;) {
        if (darwin_client_idle_fds(bootstrap, program_idle_fd_mask()) != 0) {
            (_exit)(0);
        }
        darwin_assignment assignment;
        if (darwin_client_receive_assignment(control, &assignment) != 0) {
            (_exit)(0);
        }
        perform(&assignment);
    }
}

// MARK: - Ending a program

static _Atomic bool leaving;

// Leaves the calling thread as the only one that runs.
static void take_over(void) {
    signals_block(nullptr);
    if (atomic_exchange(&leaving, true)) {
        for (;;) {
            pause();
        }
    }
    events_lock();
    threads_suspend(true);
    events_unlock();
}

[[noreturn]] static void finish(int status) {
    take_over();
    signals_pause();
    program_close_files(false);
    if (worker_tainted) {
        darwin_objc_discard_replacements();
    } else if (!threads_all_exited()) {
        worker_taint();
    }
    bool recycle;
    int error = darwin_client_exit(worker_process.broker, status, !worker_tainted, &recycle);
    if (error || !recycle) {
        (_exit)(0);
    }
    signals_resume();
    signals_detach();
    leaving = false;
    loop_continue(LOOP_IDLE);
}

void worker_exit(int status) {
    finish((status & 0xFF) << 8);
}

void worker_terminate(int signal) {
    finish(signal);
}

static int move_process(const launch_program *launch, const launch_fd *fds, const payload_ports *ports) {
    size_t size = offsetof(launch_program, fds) + launch->state.fd_count * sizeof(*fds);
    launch_program *data = malloc(MAX(size, sizeof(*data)));
    *data = *launch;
    if (launch->state.fd_count) {
        memcpy(data->fds, fds, launch->state.fd_count * sizeof(*fds));
    }
    darwin_payload payload = {.data = data, .size = size, .ports = ports->items, .port_count = ports->count};
    int error = darwin_client_exec_prepare(worker_process.broker, &payload);
    free(data);
    return error;
}

int worker_exec_move(const launch_program *launch, const launch_fd *fds, const payload_ports *ports) {
    int error = move_process(launch, fds, ports);
    if (!error) {
        take_over();
        if (darwin_client_exec_commit(worker_process.broker) == 0) {
            (_exit)(0);
        }
        // The process is about to be killed.
        for (;;) {
            pause();
        }
    }
    return error;
}

int worker_exec(void) {
    if (!worker_tainted && threads_all_exited()) {
        sigset_t mask;
        signals_block(&mask);
        signals_pause();
        if (program_prepare_replace()) {
            thread_self()->mask = mask;
            loop_continue(LOOP_REPLACE);
        }
        signals_resume();
        pthread_sigmask(SIG_SETMASK, &mask, nullptr);
        worker_taint();
    } else if (!worker_tainted) {
        worker_taint();
    }
    sigset_t mask;
    signals_block(&mask);
    signals_settle();
    launch_program launch = {.ignored = signals_ignored()};
    sigpending(&launch.pending);
    launch_fd *fds = nullptr;
    payload_ports ports = {};
    payload_state(&launch.state, darwin_self, mask);
    int error = payload_directory(&ports, AT_FDCWD);
    if (!error) {
        error = payload_open_files(&ports, &fds, &launch.state.fd_count, false);
    }
    if (!error) {
        error = worker_exec_move(&launch, fds, &ports);
    }
    payload_ports_free(&ports);
    free(fds);
    pthread_sigmask(SIG_SETMASK, &mask, nullptr);
    return error;
}
