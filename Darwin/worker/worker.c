#include "runner/filesystem/kqueue.h"
#include "runner/filesystem/mounts.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/objc.h"
#include "runner/process/credentials.h"
#include "runner/runtime.h"
#include "shared/directory.h"
#include "shared/fs_client.h"
#include "shared/hold.h"
#include "shared/log.h"
#include "shared/mach_vm_compat.h"
#include "worker/control.h"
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
#include <sys/sysctl.h>
#include <unistd.h>

darwin_container darwin_runtime;
darwin_slot *darwin_self;
__attribute__((section("__GUEST,__bss"))) darwin_program darwin_guest;
char **darwin_host_env;
char darwin_host_temporary[PATH_MAX];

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
    .handoff = PTHREAD_MUTEX_INITIALIZER,
    .databases = PTHREAD_MUTEX_INITIALIZER,
    .copies = PTHREAD_MUTEX_INITIALIZER,
    .removals = PTHREAD_MUTEX_INITIALIZER,
    .utmpx = PTHREAD_MUTEX_INITIALIZER,
    .environment = PTHREAD_MUTEX_INITIALIZER,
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
        signals_hold(false);
        current = *assignment;
        process_attach(&current);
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
        program_close_files(false);
        program_end_session();
        bool recycle;
        if (darwin_client_fail(worker_process.broker, error, message, !worker_tainted, &recycle) != 0 || !recycle) {
            (_exit)(0);
        }
        free(message);
        break;
    }
    case LOOP_REPLACE:
        signals_hold(true);
        program_replace();
    case LOOP_IDLE:
        signals_hold(false);
        break;
    }
    program_discard();
    signals_discard();
    program_reset_limits();
    mach_port_deallocate(mach_task_self(), worker_process.broker);
}

static uintptr_t reserve_file_arena(void) {
#if TARGET_OS_IPHONE
    // In Developer Mode, iOS 27 can grant the calling task a separate VM range above its ordinary address space.
    unsigned enabled = 1;
    struct mach_vm_range range;
    size_t length = sizeof(range);
    if (sysctlbyname("vm.debug_range_enabled", nullptr, nullptr, &enabled, sizeof(enabled)) ||
        sysctlbyname("vm.vm_map_user_range_debug", &range, &length, nullptr, 0) ||
        range.max_address - range.min_address < ARENA_FILE_SIZE) {
        return 0;
    }
    mach_vm_address_t address = range.min_address;
#else
    mach_vm_address_t address = 4ULL << 40;
#endif
    kern_return_t result = mach_vm_map(mach_task_self(), &address, ARENA_FILE_SIZE, 0, VM_FLAGS_FIXED, MACH_PORT_NULL,
                                       0, false, VM_PROT_NONE, VM_PROT_DEFAULT, VM_INHERIT_NONE);
    return result == KERN_SUCCESS ? address : 0;
}

static int start(uint64_t base, size_t size, darwin_worker_identity *identity, char **error_message) {
    arena_base = (uintptr_t)base;
    *identity = (darwin_worker_identity){
        .pid = (getpid)(), .arena_base = base, .arena_size = size, .file_base = reserve_file_arena()};
    size_t cache_size;
    identity->cache_base = (uint64_t)_dyld_get_shared_cache_range(&cache_size);
    _dyld_get_shared_cache_uuid(identity->cache_uuid);
    module_init();
    int error = darwin_hold_init();
    if (error) {
        return error;
    }
    error = darwin_error(error_message, "initialize", "the arena", arena_init(base, size, identity->file_base))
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
    if (darwin_mutex_trylock(&darwin_runtime.directory_lock)) {
        darwin_mutex_unlock(&darwin_runtime.directory_lock);
    } else {
        darwin_runtime.directory = nullptr;
        darwin_users_init(&darwin_runtime);
    }
    darwin_mounts_reset();
}

static int open_container(char *path, char **error_message) {
    darwin_registry_virtual = true;
    darwin_host_env = *_NSGetEnviron();
    darwin_runtime.run_path = path;
    return darwin_registry_map(&darwin_runtime, false, error_message) ?: program_init(error_message);
}

void worker_run(mach_port_t bootstrap, uint64_t base, size_t size) {
    static char run_path[PATH_MAX];
    darwin_worker_identity identity;
    mach_port_t control;
    char *message = nullptr;
    int error = start(base, size, &identity, &message);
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

// Leaves the calling thread, which is in a critical section, as the only one that runs.
static void take_over(void) {
    if (atomic_exchange(&leaving, true)) {
        for (;;) {
            pause();
        }
    }
    darwin_kqueue_lock();
    threads_suspend(true);
    darwin_kqueue_unlock();
}

[[noreturn]] static void finish(int status) {
    signals_block_async(nullptr);
    darwin_objc_discard_replacements();
    take_over();
    signals_pause();
    bool exited = threads_all_exited();
    if (!exited) {
        worker_taint();
    }
    if (exited) {
        program_close_files(false);
        program_end_session();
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
    size_t size = sizeof(*launch) + launch->state.fd_count * sizeof(*fds);
    launch_program *data = malloc(size);
    *data = *launch;
    process_usage(&data->used);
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

int worker_exec(const darwin_jit_traits *jit) {
    if (!worker_tainted && threads_all_exited() && !darwin_client_prefers_jit(worker_process.broker, jit)) {
        sigset_t mask;
        signals_block_async(&mask);
        signals_pause();
        if (program_prepare_replace()) {
            thread_self()->mask = mask;
            loop_continue(LOOP_REPLACE);
        }
        signals_resume();
        signals_unblock_async(&mask);
        worker_taint();
    } else if (!worker_tainted) {
        worker_taint();
    }
    sigset_t mask;
    signals_block_async(&mask);
    signals_settle();
    launch_program launch = {.jit = *jit, .ignored = signals_ignored(), .pending = signals_pending()};
    launch_fd *fds = nullptr;
    payload_ports ports = {};
    payload_state(&launch.state, darwin_self, mask);
    int error = darwin_vfd_export_transfer(false, &launch.state.transfer);
    if (!error) {
        launch.state.has_virtual_cwd = darwin_vfd_get_cwd(&(darwin_vfd_file){});
        if (!launch.state.has_virtual_cwd) {
            error = payload_directory(&ports, AT_FDCWD);
        }
    }
    if (!error) {
        error = payload_open_files(&ports, &fds, &launch.state.fd_count, false);
    }
    if (!error) {
        error = worker_exec_move(&launch, fds, &ports);
    }
    if (error) {
        fs_transfer_abort(launch.state.transfer);
    }
    payload_ports_free(&ports);
    free(fds);
    signals_unblock_async(&mask);
    return error;
}
