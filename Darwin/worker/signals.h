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
    uint32_t host_bypass;
    siginfo_t info;
    ucontext_t context;
    _STRUCT_MCONTEXT64 machine;
} signal_frame;

typedef enum {
    SIGNAL_DONE,
    // An instruction of the program caused it.
    SIGNAL_FAULTS,
    SIGNAL_ARRIVES,
    SIGNAL_RUNS,
    SIGNAL_CRASHES,
    SIGNAL_TERMINATES,
} signal_verdict;

// Decides what becomes of a signal, in any state of the thread. SIGNAL_TERMINATES changes `number` to the one that the
// program ends with.
signal_verdict signals_filter(int *number, siginfo_t *info, ucontext_t *context);
// Performs the action of the program. SIGNAL_RUNS leaves the handler to the caller, in `frame`.
signal_verdict signals_deliver(int number, const siginfo_t *info, ucontext_t *interrupted, signal_frame *frame);
void signal_leave(signal_frame *frame);

// `handler` receives every signal that the runtime acts on.
void signals_prepare(void);
// Receives the events of the broker, in a thread of its own.
[[noreturn]] void signals_serve(void);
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
// Puts off every signal but those of faults, for work of the runtime that takes more than one call.
void signals_block_async(sigset_t *previous);
void signals_unblock_async(const sigset_t *mask);
// The same for the calling thread from whatever it was in when the program ended.
void signals_hold(void);
// What the kernel and the gate hold back.
sigset_t signals_pending(void);
int guest_sigmask(int how, const sigset_t *set, sigset_t *old);
// Only `old` may be memory of the program.
int guest_sigaction(int number, const struct sigaction *action, struct sigaction *old);
// Waits until the events that the broker sent so far took effect.
void signals_settle(void);
bool signals_blocked(int number);
int signals_wait(const sigset_t *set, int *number);
// Makes sure that the program does not ignore the signal.
void signals_catch(int number);
// The next signal of this kind is one that the program sends itself.
void signals_forget(int number);
// Sends the program a signal of its own that the calling thread does not block.
int signals_send(int number);
int signals_raise(int number);
int guest_alternate_stack(const stack_t *stack, stack_t *old);
