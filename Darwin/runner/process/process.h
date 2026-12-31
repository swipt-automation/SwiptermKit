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
int darwin_signal_init(void);
bool darwin_instruction_emulate(ucontext_t *context);
// Makes a program that a DARWIN_SYSTEM_CALL_TRAP interrupted call the function that takes the place of the system call.
bool darwin_system_call_trap(ucontext_t *context);
// Reports a crash of the program to the host, unless the signal is of another kind.
void darwin_crash_report(int signal, const siginfo_t *info, const ucontext_t *context);
// Whether the program did not turn the reports off with swipterm_crash_reporting.
bool darwin_crash_reporting(void);
int darwin_process_prepare(darwin_program *program);
int darwin_process_apply(const darwin_program_attributes *attributes);

int shim_kill(pid_t pid, int signal);
pid_t shim_waitpid(pid_t pid, int *status, int options);
