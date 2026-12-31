#pragma once

#include "darwin_broker.h"
#include "shared/common.h"

#include <signal.h>
#include <sys/ucontext.h>

typedef struct {
    struct sigaction actions[NSIG];
} signals_state;

// Lies on the stack of the thread that runs a handler.
typedef struct signal_frame {
    void *handler;
    uintptr_t arguments[3];
    uint64_t generation;
    uint32_t holds;
    siginfo_t info;
    ucontext_t context;
    _STRUCT_MCONTEXT64 machine;
} signal_frame;

bool signal_enter(int number, siginfo_t *info, void *context, signal_frame *frame);
void signal_leave(signal_frame *frame);

// Starts the thread that receives the events of the broker.
int signals_init(void);
// Receives events from `events`, which becomes MACH_PORT_NULL when they end.
void signals_attach(mach_port_t events);
void signals_detach(void);
// Holds events back while the threads and actions of the program are replaced.
void signals_pause(void);
void signals_resume(void);

// Installs the actions of the program. A program that starts keeps the ignored signals.
void signals_start(sigset_t ignored);
void signals_restored(void);
// Drops what is pending in the kernel at the end of a program.
void signals_discard(void);
sigset_t signals_ignored(void);
// Tells the broker about the actions. All signals must be blocked.
int signals_publish(void);
int signals_publish_executed(void);
void signals_block(sigset_t *previous);
// Enters and leaves a critical section of the runtime. It blocks every signal but those of faults, and a fault in it
// ends the worker without running any more code of the runtime.
void signals_block_async(sigset_t *previous);
void signals_unblock_async(const sigset_t *mask);
// The same for a thread that was created with all signals blocked. A helper never leaves.
void signals_thread_started(bool helper);
// Makes the calling thread enter from whatever it was in when the program ended. `keep` is for one that replaces it.
void signals_hold(bool keep);
// What the kernel and the critical section hold back.
sigset_t signals_pending(void);
int guest_sigmask(int how, const sigset_t *set, sigset_t *old);
int guest_sigaction(int number, const struct sigaction *action, struct sigaction *old);
// Waits until the events that the broker sent so far took effect.
void signals_settle(void);
bool signals_blocked(int number);
// Changes when a handler ran whose signal interrupts system calls.
uint64_t signals_interruptions(void);
// Sends the program a signal of its own that the calling thread does not block.
int signals_send(int number);
int signals_raise(int number);
[[noreturn]] void signals_abort(void);

void signals_leave_alternate_stack(void);
int guest_alternate_stack(const stack_t *stack, stack_t *old);
