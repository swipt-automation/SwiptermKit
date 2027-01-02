#include "runner/process/process.h"

#include "runner/filesystem/filesystem.h"
#include "runner/loader/image.h"
#include "runner/process/limits.h"
#include "runner/process/threads.h"
#include "runner/runtime.h"
#include "runner/services/control.h"
#include "runner/shim.h"
#include "shared/gate.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>

struct darwin_locks darwin_locks = {
    .host_library = PTHREAD_MUTEX_INITIALIZER,
    .route = PTHREAD_MUTEX_INITIALIZER,
    .images = PTHREAD_MUTEX_INITIALIZER,
    .missing = PTHREAD_MUTEX_INITIALIZER,
    .xpc = PTHREAD_MUTEX_INITIALIZER,
    .bundles = PTHREAD_MUTEX_INITIALIZER,
    .command = PTHREAD_MUTEX_INITIALIZER,
    .popen = PTHREAD_MUTEX_INITIALIZER,
    .sign = PTHREAD_MUTEX_INITIALIZER,
    .copies = PTHREAD_MUTEX_INITIALIZER,
    .removals = PTHREAD_MUTEX_INITIALIZER,
    .utmpx = PTHREAD_MUTEX_INITIALIZER,
    .environment = PTHREAD_MUTEX_INITIALIZER,
};

static pthread_mutex_t *const fork_locks[] = {
    &darwin_locks.utmpx,   &darwin_locks.host_library, &darwin_locks.route,
    &darwin_locks.missing, &darwin_locks.popen,        &darwin_locks.command,
    &darwin_locks.xpc,     &darwin_locks.bundles,      &darwin_runtime.directory_lock,
    &darwin_locks.images,  &darwin_locks.sign,         &darwin_locks.environment,
    &darwin_locks.copies,  &darwin_locks.removals,
};

static sigset_t fork_mask;
static _Thread_local int fork_error;

static void fork_prepare(void) {
    darwin_gate_mask(SIG_SETMASK, &(sigset_t){~(sigset_t)0}, &fork_mask);
    darwin_loader_lock();
    for (size_t i = 0; i < sizeof(fork_locks) / sizeof(*fork_locks); ++i) {
        pthread_mutex_lock(fork_locks[i]);
    }
    darwin_directories_fork_prepare();
    darwin_streams_fork_prepare();
    darwin_fork_begin();
}

static void fork_done(bool child) {
    darwin_streams_fork_done(child);
    darwin_directories_fork_done(child);
    for (size_t i = sizeof(fork_locks) / sizeof(*fork_locks); i > 0; --i) {
        pthread_mutex_unlock(fork_locks[i - 1]);
    }
    darwin_loader_unlock();
}

static void fork_parent(void) {
    fork_error = darwin_fork_parent();
    fork_done(false);
    darwin_gate_mask(SIG_SETMASK, &fork_mask, nullptr);
}

static void fork_child(void) {
    darwin_gates_forked();
    if (darwin_faults_start()) {
        _exit(127);
    }
    darwin_fork_child();
    fork_done(true);
    darwin_control_forked();
    darwin_gate_mask(SIG_SETMASK, &fork_mask, nullptr);
}

int darwin_fork_init(void) {
    return pthread_atfork(fork_prepare, fork_parent, fork_child);
}

pid_t darwin_forked(pid_t child) {
    if (child <= 0 || !fork_error) {
        return child;
    }
    darwin_fork_cancel(child);
    return shim_fail(fork_error);
}

static pid_t shim_fork(void) {
    int error = darwin_process_limit_check();
    return error ? shim_fail(error) : darwin_forked(fork());
}
DARWIN_SHIM(fork)
DARWIN_SHIM_AS(__fork, shim_fork)
DARWIN_SHIM_AS(vfork, shim_fork)

static int shim_daemon(int keep_directory, int keep_descriptors) {
    struct sigaction ignore = {.sa_handler = SIG_IGN}, previous;
    if (sigaction(SIGHUP, &ignore, &previous)) {
        return -1;
    }
    pid_t pid = shim_fork();
    if (pid > 0) {
        _exit(0);
    }
    int error = pid < 0 || setsid() < 0 ? errno : 0;
    sigaction(SIGHUP, &previous, nullptr);
    if (error) {
        errno = error;
        return -1;
    }
    if (!keep_directory && shim_chdir("/")) {
        return -1;
    }
    if (!keep_descriptors) {
        int fd = shim_open("/dev/null", O_RDWR);
        if (fd < 0) {
            return -1;
        }
        for (int i = 0; i <= STDERR_FILENO; i++) {
            if (shim_dup2(fd, i) < 0) {
                error = errno;
                break;
            }
        }
        if (fd > STDERR_FILENO) {
            shim_close(fd);
        }
        if (error) {
            errno = error;
            return -1;
        }
    }
    return 0;
}
DARWIN_SHIM(daemon)
