#include "runner/filesystem/kqueue.h"
#include "runner/filesystem/mounts.h"
#include "runner/filesystem/vfd.h"
#include "runner/kernel.h"
#include "runner/loader/objc.h"
#include "runner/loader/syscall_hooks.h"
#include "runner/process/credentials.h"
#include "runner/process/threads.h"
#include "runner/runtime.h"
#include "shared/allocation.h"
#include "shared/directory.h"
#include "shared/fs_client.h"
#include "shared/log.h"
#include "shared/mach_vm_compat.h"
#include "worker/control.h"
#include "worker/fork.h"
#include "worker/handlers.h"
#include "worker/loop.h"
#include "worker/process.h"
#include "worker/program.h"
#include "worker/shim.h"

#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/thread_switch.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <unistd.h>

static const struct darwin_locks unlocked = {
    .host_library = PTHREAD_MUTEX_INITIALIZER,
    .route = PTHREAD_MUTEX_INITIALIZER,
    .images = PTHREAD_MUTEX_INITIALIZER,
    .missing = PTHREAD_MUTEX_INITIALIZER,
    .xpc = PTHREAD_MUTEX_INITIALIZER,
    .bundles = PTHREAD_MUTEX_INITIALIZER,
    .command = PTHREAD_MUTEX_INITIALIZER,
    .popen = PTHREAD_MUTEX_INITIALIZER,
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
        signals_hold();
        darwin_syscall_hooks_set_active(true);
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
        if (darwin_client_fail(worker_process.broker, error, message, worker_reusable(), &recycle) != 0 || !recycle) {
            (_exit)(0);
        }
        process_free(message);
        break;
    }
    case LOOP_REPLACE:
        signals_hold();
        program_replace();
    case LOOP_IDLE:
        signals_hold();
        break;
    }
    darwin_syscall_hooks_set_active(false);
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
    int error = darwin_threads_init();
    if (error) {
        return error;
    }
    module_init();
    error = darwin_error(error_message, "initialize", "the arena", arena_init(base, size, identity->file_base));
    if (error) {
        return error;
    }
    threads_init();
    allocation_init();
    program_record_files();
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
    darwin_runtime.run_path = path;
    return darwin_registry_map(&darwin_runtime, false, error_message) ?: program_init(error_message);
}

#if TARGET_OS_IPHONE
static bool is_traced(void) {
    struct kinfo_proc process;
    size_t size = sizeof(process);
    return sysctl((int[]){CTL_KERN, KERN_PROC, KERN_PROC_PID, (getpid)()}, 4, &process, &size, nullptr, 0) == 0 &&
           (process.kp_proc.p_flag & P_TRACED);
}
#endif

static void install_syscall_hooks(mach_port_t bootstrap) {
    char *message = nullptr;
#if TARGET_OS_IPHONE
    uintptr_t pages[64];
    size_t count = 0;
    int error = darwin_syscall_hooks_collect_pages(pages, sizeof(pages) / sizeof(*pages), &count);
    if (error) {
        darwin_log("darwin worker: collect syscall hook pages: %s\n", strerror(error));
        return;
    }
    if (count > 0) {
        char reason[256] = {};
        error = darwin_client_prepare_pages(bootstrap, pages, count, reason, sizeof(reason));
        if (error) {
            darwin_log("darwin worker: prepare syscall hook pages: %s\n", *reason ? reason : strerror(error));
            return;
        }
        while (is_traced()) {
            thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1);
        }
    }
    error = darwin_syscall_hooks_install(true, &message);
#else
    (void)bootstrap;
    int error = darwin_syscall_hooks_install(false, &message);
#endif
    if (error) {
        darwin_log("darwin worker: install syscall hooks: %s\n", message ?: strerror(error));
        process_free(message);
    }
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
    install_syscall_hooks(bootstrap);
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

[[noreturn]] static void finish(int status) {
    signals_hold();
    darwin_objc_discard_replacements();
    process_end(status, threads_all_exited());
    signals_resume();
    signals_detach();
    loop_continue(LOOP_IDLE);
}

void worker_exit(int status) {
    finish((status & 0xFF) << 8);
}

void worker_terminate(int signal) {
    finish(signal);
}
