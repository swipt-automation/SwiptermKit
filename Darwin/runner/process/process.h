#pragma once

#include "shared/program.h"

#include <signal.h>
#include <sys/ucontext.h>

// An instruction that raises a signal which its thread blocks never completes, so the runtime keeps this one, which it
// emulates instructions with, out of the masks of programs.
static inline sigset_t darwin_blockable(sigset_t mask) {
    return mask & ~sigmask(SIGILL);
}

int darwin_memory_init(void);
int darwin_fork_init(void);
// Around a fork, from right before it. The thread stays in the kernel layer, and no other one does anything there.
void darwin_fork_begin(void);
// Returns an errno value if the child cannot go on, which waits for darwin_fork_cancel then.
int darwin_fork_parent(void);
void darwin_fork_cancel(pid_t child);
void darwin_fork_child(void);
// Takes what a function that forks returned. Fails if the child cannot go on, which it ends.
pid_t darwin_forked(pid_t child);

typedef enum {
    DARWIN_SIGNAL_DONE,
    DARWIN_SIGNAL_RUNS,
    DARWIN_SIGNAL_CRASHES,
    DARWIN_SIGNAL_TERMINATES,
} darwin_signal_verdict;

// Has the signals arrive that the runner has to see.
int darwin_signal_init(void);
// Decides what becomes of a signal that arrived, which it may change to another one. DARWIN_SIGNAL_RUNS leaves `action`
// to the caller.
darwin_signal_verdict darwin_signal_receive(int *signal, siginfo_t *info, ucontext_t *context,
                                            struct sigaction *action);
// Has the signal do what it does by default once the handler returns.
void darwin_signal_default(int signal);
// Emulates the instruction that raised a SIGILL. When its access to memory faults, that changes the signal to the one
// that the instruction would have raised, and the result is false.
bool darwin_instruction_emulate(int *signal, siginfo_t *info, ucontext_t *context);

typedef struct darwin_system_call {
    int number;
    // The function that takes its place, or null if the kernel of the host makes it.
    const void *target;
    uintptr_t arguments[8];
    // What sigaction(2) takes, in the form for its function.
    struct sigaction action;
    uintptr_t values[2];
    int error;
} darwin_system_call;

// Makes a program that a DARWIN_SYSTEM_CALL_TRAP interrupted call the function that takes the place of the system call.
bool darwin_system_call_trap(uint32_t instruction, ucontext_t *context);
// Finds the target for a caller above the kernel layer.
void darwin_system_call_prepare(darwin_system_call *call);
// Calls the target where the caller is.
void darwin_system_call_invoke(darwin_system_call *call);
void darwin_system_call_make(darwin_system_call *call);
// Reports a crash of the program to the host, unless the signal is of another kind.
void darwin_crash_report(int signal, const siginfo_t *info, const ucontext_t *context);
// Has the next program of this process get a report as well.
void darwin_crash_report_reset(void);
// Whether the program did not turn the reports off with swipterm_crash_reporting.
bool darwin_crash_reporting(void);
int darwin_process_prepare(darwin_program *program);
int darwin_process_apply(const darwin_program_attributes *attributes);
// These return what the functions of the C library do.
int darwin_process_cpu_monitor(pid_t pid, int *percentage, int *interval);
int darwin_process_dirty(pid_t pid, uint32_t *flags);

int shim_kill(pid_t pid, int signal);
pid_t shim_waitpid(pid_t pid, int *status, int options);
