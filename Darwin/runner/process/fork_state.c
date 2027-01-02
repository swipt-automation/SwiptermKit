#include "runner/process/process.h"

#include "runner/filesystem/mounts.h"
#include "runner/filesystem/vfd.h"
#include "runner/process/spawn.h"
#include "runner/runtime.h"
#include "runner/system/ports.h"
#include "shared/fs_client.h"
#include "shared/gate.h"

#include <errno.h>
#include <mach/mach.h>
#include <mach/thread_switch.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "shared/kernel_errno.h"

// The parent waits until the child has what is only there while it does.
static int barrier[2];
static fs_transfer_ref pending_transfer;
// Why the child cannot have everything, or 0.
static int failure;
static pid_t parent;

void darwin_fork_begin(void) {
    darwin_gate_enter();
    darwin_gates_close(false);
    parent = getpid();
    failure = -HOST_CALL(pipe(barrier));
    if (failure) {
        return;
    }
    failure = darwin_vfd_fork_prepare(&pending_transfer);
    if (failure) {
        HOST_CALL((close)(barrier[0]));
        HOST_CALL((close)(barrier[1]));
    }
}
DARWIN_UNGATED(darwin_fork_begin)

static void end(bool child) {
    HOST_CALL((close)(barrier[1]));
    if (!child) {
        char byte;
        while (HOST_CALL(read(barrier[0], &byte, 1)) == -EINTR) {}
    }
    HOST_CALL((close)(barrier[0]));
}

int darwin_fork_parent(void) {
    int error = failure;
    if (!error) {
        end(false);
    }
    darwin_gates_open();
    darwin_gate_leave();
    return error;
}
DARWIN_UNGATED(darwin_fork_parent)

void darwin_fork_cancel(pid_t child) {
    // Nobody else that waits for a child takes this one meanwhile.
    darwin_gates_close(false);
    HOST_CALL(kill(child, SIGKILL));
    while (HOST_CALL(waitpid(child, nullptr, 0)) == -EINTR) {}
    darwin_gates_open();
}
DARWIN_ENTRY(darwin_fork_cancel)

void darwin_fork_child(void) {
    if (failure) {
        // Until darwin_fork_cancel.
        while (getppid() == parent) {
            thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 10);
        }
        _exit(127);
    }
    darwin_gates_forked();
    darwin_slot *slot = darwin_slot_claim(&darwin_runtime, darwin_cred_current());
    if (!slot || darwin_program_link(&darwin_runtime, darwin_self, slot) || darwin_memory_init()) {
        _exit(127);
    }
    darwin_slot_inherit(slot);
    slot->dyld_info = darwin_self->dyld_info;
    darwin_self = slot;
    if (darwin_slot_publish(slot, getpid())) {
        _exit(127);
    }
    darwin_vfd_fork_child();
    darwin_mounts_fork_child();
    end(true);
    // The descriptors are in place already.
    if (fs_clients_begin(getpid(), pending_transfer,
                         ^(fs_client *, const fs_session_header *, const fs_inherited_fd *){}) != 0) {
        _exit(127);
    }
    for (int fd = STDIN_FILENO; fd <= STDERR_FILENO; ++fd) {
        darwin_vfd_use_standard(fd);
    }
    darwin_ports_forked();
    darwin_gate_leave();
}
DARWIN_UNGATED(darwin_fork_child)
