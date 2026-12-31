#include "runner/process/process.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/mounts.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/image.h"
#include "runner/process/limits.h"
#include "runner/process/spawn.h"
#include "runner/runtime.h"
#include "runner/services/control.h"
#include "runner/shim.h"
#include "runner/system/ports.h"
#include "shared/fs_client.h"
#include "shared/hold.h"

#include <errno.h>
#include <fcntl.h>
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
    .exec = PTHREAD_MUTEX_INITIALIZER,
    .popen = PTHREAD_MUTEX_INITIALIZER,
    .fd = PTHREAD_MUTEX_INITIALIZER,
    .ports = PTHREAD_MUTEX_INITIALIZER,
    .handoff = PTHREAD_MUTEX_INITIALIZER,
    .sign = PTHREAD_MUTEX_INITIALIZER,
    .databases = PTHREAD_MUTEX_INITIALIZER,
    .copies = PTHREAD_MUTEX_INITIALIZER,
    .removals = PTHREAD_MUTEX_INITIALIZER,
    .utmpx = PTHREAD_MUTEX_INITIALIZER,
    .environment = PTHREAD_MUTEX_INITIALIZER,
};

static pthread_mutex_t *const fork_locks[] = {
    &darwin_locks.host_library, &darwin_locks.route,       &darwin_locks.missing,
    &darwin_locks.exec,         &darwin_locks.popen,       &darwin_locks.command,
    &darwin_locks.xpc,          &darwin_locks.bundles,     &darwin_runtime.directory_lock,
    &darwin_locks.images,       &darwin_locks.ports,       &darwin_locks.handoff,
    &darwin_locks.sign,         &darwin_locks.environment,
};

static int fork_barrier[2];
static uint32_t fork_holds;
static fs_transfer_ref pending_transfer;

static void fork_prepare(void) {
    fork_holds = darwin_hold_depth();
    darwin_loader_lock();
    for (size_t i = 0; i < sizeof(fork_locks) / sizeof(*fork_locks); ++i) {
        darwin_mutex_lock(fork_locks[i]);
    }
    darwin_mounts_lock();
    darwin_mutex_lock(&darwin_locks.fd);
    darwin_vfd_fork_prepare(&pending_transfer);
    if (pipe(fork_barrier) < 0) {
        fork_barrier[0] = -1;
    }
    darwin_fd_fork_prepare();
}

static void fork_unlock(bool child) {
    darwin_fd_fork_done(child);
    if (fork_barrier[0] >= 0) {
        int saved = errno;
        close(fork_barrier[1]);
        if (!child) {
            char byte;
            while (read(fork_barrier[0], &byte, 1) < 0 && errno == EINTR) {}
        }
        close(fork_barrier[0]);
        errno = saved;
    }
    darwin_mutex_unlock(&darwin_locks.fd);
    darwin_mounts_unlock(child);
    for (size_t i = sizeof(fork_locks) / sizeof(*fork_locks); i > 0; --i) {
        darwin_mutex_unlock(fork_locks[i - 1]);
    }
    darwin_loader_unlock();
}

static void fork_parent(void) {
    fs_clients_fork_parent();
    fork_unlock(false);
}

static void fork_child(void) {
    darwin_slot *slot = darwin_slot_claim(&darwin_runtime, darwin_cred_current());
    if (!slot || darwin_program_link(&darwin_runtime, darwin_self, slot) || darwin_memory_init()) {
        _exit(127);
    }
    slot->max_files = darwin_self->max_files;
    slot->responsible = darwin_responsible_pid(darwin_self);
    slot->quarantine = darwin_self->quarantine;
    slot->service = (bool)darwin_self->service;
    slot->process_limits[0] = (uint32_t)darwin_self->process_limits[0];
    slot->process_limits[1] = (uint32_t)darwin_self->process_limits[1];
    slot->dyld_info = darwin_self->dyld_info;
    darwin_self = slot;
    if (darwin_slot_publish(slot, getpid())) {
        _exit(127);
    }
    darwin_vfd_fork_child();
    fork_unlock(true);
    // The descriptors are in place already.
    if (fs_clients_begin(getpid(), pending_transfer,
                         ^(fs_client *, const fs_session_header *, const fs_inherited_fd *){}) != 0) {
        _exit(127);
    }
    darwin_ports_forked();
    darwin_control_forked();
    darwin_hold_forked(fork_holds);
}

int darwin_fork_init(void) {
    return pthread_atfork(fork_prepare, fork_parent, fork_child);
}

static pid_t shim_fork(void) {
    int error = darwin_process_limit_check();
    return error ? shim_fail(error) : fork();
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
