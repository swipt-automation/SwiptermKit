#pragma once

// Offsets of darwin_gate for gate.S.
#define GATE_FRAME 0
#define GATE_FUNCTION 72
#define GATE_RETURN 80
#define GATE_INSIDE 88
#define GATE_RESTARTS 89
#define GATE_CANCELABLE 90
#define GATE_CANCELED 91
#define GATE_INTERRUPTED 92
#define GATE_FOLLOWS 94
#define GATE_CLOSED 95
#define GATE_CANCEL_DISABLED 97
#define GATE_SERVES 101
#define GATE_HOST_BYPASS 104

#define GATE_SIGNED_INT32 1

#ifndef __ASSEMBLER__
#include <errno.h>
#include <mach/mach.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/ucontext.h>

// The kernel layer stands for the system calls and Mach traps that a program makes, and what is above it for the
// libraries of the system. A thread is in the kernel layer or not, and code of the program never runs while it is. The
// way in is an entry, which DARWIN_ENTRY makes for a function, and it takes no other one before it returns. So nothing
// inside refers to an entry, and no entry takes a function: what the layer needs from above is among its hooks.
//
// A thread stops for another one outside of the layer, or where it waits inside: in gate_wait, or between
// darwin_gate_rest and darwin_gate_resume. It holds nothing there that another thread may need.
typedef struct darwin_gate {
    // The arguments x0 to x8, the function and where it returns to.
    uintptr_t frame[11];
    volatile bool inside;
    // Whether the call starts over when a handler with SA_RESTART interrupted its wait, or in a worker only the host.
    bool restarts;
    // Only while it is inside.
    volatile bool cancelable;
    // Whether a cancellation may be pending.
    _Atomic bool canceled;

    // Either one ends a wait. `signaled` tells that a signal waits, and `kicked` that another thread canceled this one.
    volatile bool signaled;
    volatile bool kicked;
    // Whether to run `follow_up`.
    volatile bool follows;
    // Whether the thread may not go on inside.
    volatile bool closed;
    volatile bool resting;
    // Whether the thread turned cancellation off, which then ends none of its waits.
    _Atomic bool cancel_disabled;
    // Whether another thread canceled this one, which `canceled` only suspects.
    _Atomic bool cancel_pending;

    // What darwin_gates_close did to the thread.
    bool held;
    bool suspended;
    // One of the runtime, which others wait for inside.
    bool serves;
    // Whether another thread is about to cancel this one, which pthread_testcancel(3) may not know yet.
    _Atomic bool canceling;
    // Unless it is 0, the hooks in libsystem_kernel leave the calls of the thread to the host outside of the layer too.
    volatile uint32_t host_bypass;

    int number;
    siginfo_t info;
    // Signals of faults that wait, which another process or the program itself sent.
    sigset_t faults;
    // What the thread blocks once it left.
    sigset_t mask;
    // What the wait that the signal ended blocked instead, if `masked`.
    sigset_t waiting;
    bool masked;

    // The last instruction that may have faulted, how often it came back and what waited in `faults` before.
    uintptr_t suspect;
    uintptr_t returns;
    sigset_t earlier;

    // The signal whose crash report the thread writes.
    int reporting;

    mach_port_t port;
    // Receives the replies of the broker.
    mach_port_t reply;
    // What the runner keeps for the thread.
    void *state;
    // The thread of the program in a worker.
    void *record;
    struct darwin_gate *next;
} darwin_gate;

static_assert(offsetof(darwin_gate, inside) == GATE_INSIDE && offsetof(darwin_gate, restarts) == GATE_RESTARTS &&
              offsetof(darwin_gate, cancelable) == GATE_CANCELABLE &&
              offsetof(darwin_gate, canceled) == GATE_CANCELED && offsetof(darwin_gate, signaled) == GATE_INTERRUPTED &&
              offsetof(darwin_gate, kicked) == GATE_INTERRUPTED + 1 && offsetof(darwin_gate, follows) == GATE_FOLLOWS &&
              offsetof(darwin_gate, closed) == GATE_CLOSED &&
              offsetof(darwin_gate, cancel_disabled) == GATE_CANCEL_DISABLED &&
              offsetof(darwin_gate, serves) == GATE_SERVES && offsetof(darwin_gate, host_bypass) == GATE_HOST_BYPASS);

// The signals of faults, which a thread does not block in the kernel layer either.
#define DARWIN_SYNCHRONOUS                                                                                             \
    ((sigset_t)(sigmask(SIGSEGV) | sigmask(SIGBUS) | sigmask(SIGILL) | sigmask(SIGFPE) | sigmask(SIGTRAP) |            \
                sigmask(SIGSYS)))

// The thread-specific data that holds the gate of a thread. It is 0 where nothing uses gates.
extern uintptr_t darwin_gate_key;

static inline uintptr_t darwin_thread_storage(void) {
    uintptr_t base;
    __asm__("mrs %0, TPIDRRO_EL0" : "=r"(base));
    return base & ~(uintptr_t)7;
}

// Null for a thread that never was in the kernel layer.
static inline darwin_gate *darwin_gate_current(void) {
    return darwin_gate_key ? ((darwin_gate **)darwin_thread_storage())[darwin_gate_key] : nullptr;
}

static inline bool darwin_gate_inside(void) {
    const darwin_gate *gate = darwin_gate_current();
    return gate && gate->inside;
}

// Whether a signal or a cancellation ends the waits of the thread. Otherwise it was the host that interrupted one.
static inline bool gate_was_interrupted(const darwin_gate *gate) {
    return gate != nullptr && (gate->signaled || gate->kicked);
}

struct darwin_system_call;

// These run outside of the layer.
typedef struct {
    // Stores the gate under darwin_gate_key.
    void (*store)(darwin_gate *gate);
    // Ends the thread if it was canceled. Returns whether it still may have been.
    bool (*cancel)(void);
    // Does what a call left to the layer above, or null.
    void (*follow_up)(void);
    // The handler of all signals, which the kernel of the host runs.
    void (*arrive)(int number, siginfo_t *info, void *context);
    // Makes a system call that a function above the layer takes the place of.
    void (*system_call)(struct darwin_system_call *call);
} darwin_gate_hooks;

extern darwin_gate_hooks darwin_hooks;

void darwin_gate_init(uintptr_t key, const darwin_gate_hooks *hooks);
// Makes the gate of the calling thread.
darwin_gate *gate_create(void);
void darwin_gate_destroy(darwin_gate *gate);
// For code of the runtime that is not a function with an entry.
void darwin_gate_enter(void);
void darwin_gate_leave(void);

// Around calls of the runtime to the host outside of the layer. Code of the program must not run meanwhile. The leave
// takes what the enter returned.
uint32_t darwin_host_bypass_enter(void);
void darwin_host_bypass_leave(uint32_t previous);
// For a handler of the program, which may jump out of what the signal interrupted. Once it returns,
// darwin_host_bypass_leave takes what this returned.
uint32_t darwin_host_bypass_suspend(void);

static inline void darwin_host_bypass_end(const uint32_t *previous) {
    darwin_host_bypass_leave(*previous);
}

// Does so until the end of the scope.
#define DARWIN_HOST_BYPASS                                                                                             \
    [[maybe_unused]] const uint32_t host_bypass_before __attribute__((cleanup(darwin_host_bypass_end))) =              \
        darwin_host_bypass_enter()

// Waits until no other thread is inside but where it may stop, and keeps all of them from going on there. With
// `suspend` they do not run at all, except for those that called darwin_gate_serve. The caller is inside.
void darwin_gates_close(bool suspend);
void darwin_gates_open(void);
// Opens them in the child of a fork, where no other thread is.
void darwin_gates_forked(void);
// Around a wait for another thread that is not in gate_wait.
void darwin_gate_rest(void);
void darwin_gate_resume(void);
void darwin_gate_serve(void);

// For handlers, which run with all signals blocked. Keeps a signal that came inside until the thread leaves, and ends
// its wait.
void darwin_gate_defer(int number, const siginfo_t *info, ucontext_t *context);
// Fills in the description of a signal that was kept.
void darwin_gate_recall(int number, siginfo_t *info);
// For a signal that arrives outside. Returns what its handler blocks in addition to its own mask, which is the mask of
// the wait that the signal ended, and has `context` return to the one from before that wait (xnu-12377.121.6,
// bsd/kern/kern_sig.c, postsig_locked).
sigset_t darwin_gate_catch(ucontext_t *context);
// Whether the signal of a fault that came inside may as well be one that another process or the program sent. It may
// until the instruction keeps coming back, and what it signaled so far is then no longer kept.
bool darwin_gate_doubts(ucontext_t *context);
// Forgets everything about the program that ends.
void darwin_gate_abandon(void);
// Around the crash report of the program. A fault that the thread causes meanwhile ends the program with `number`.
void darwin_gate_report(int number);
void darwin_gate_report_end(void);
// Leaves for the program, which `context` continues. Returns whether the call that ended with `error` starts over.
bool darwin_gate_return(ucontext_t *context, int error);

// Has `follow_up` run once the thread left.
void darwin_gate_follow_up(void);

// Changes what the thread blocks once it left.
void darwin_gate_mask(int how, const sigset_t *set, sigset_t *old);
// Has a signal that was kept wait in the kernel for whatever the process becomes. The thread blocks it.
void darwin_gate_repost(void);

typedef enum {
    DARWIN_CANCEL_BEGINS,
    DARWIN_CANCEL_SUCCEEDED,
    DARWIN_CANCEL_FAILED,
} darwin_cancel_stage;

// Has `thread` notice at its next cancellation point that it was canceled. Comes before and after pthread_cancel(3),
// which may end the wait of the thread itself.
void darwin_gate_cancel(mach_port_t thread, darwin_cancel_stage stage);

// Tells whether a handler of the program for the signal interrupts system calls.
extern bool (*darwin_signal_interrupts)(int number);

// Makes a system call, or a Mach trap for a negative number, that a signal ends early. An interrupted trap returns
// KERN_ABORTED.
intptr_t gate_wait(uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5, uintptr_t a6,
                   uintptr_t a7, intptr_t number);

#define GATE_SYMBOL(function) __asm__("call_" #function)

#ifdef DARWIN_GATE_ENTRIES
#define GATE_CALL(function) "gate_call_" #function
#define GATE_CANCEL(function) "gate_cancel_" #function
#else
#define GATE_CALL(function) "_gate_call"
#define GATE_CANCEL(function) "_gate_call_cancelable"
#endif

// Makes a function of the kernel layer available to everything above it, which calls it by the same name.
#define DARWIN_ENTRY(function)                                                                                         \
    __asm__(".text\n"                                                                                                  \
            ".p2align 2\n"                                                                                             \
            ".globl call_" #function "\n"                                                                              \
            "call_" #function ":\n"                                                                                    \
            "    adrp x16, _" #function "@PAGE\n"                                                                      \
            "    add x16, x16, _" #function "@PAGEOFF\n"                                                               \
            "    b " GATE_CALL(function) "\n");
// One that is a cancellation point as well.
#define DARWIN_ENTRY_CANCELABLE(function)                                                                              \
    DARWIN_ENTRY(function)                                                                                             \
    __asm__(".text\n"                                                                                                  \
            ".p2align 2\n"                                                                                             \
            ".globl cancel_" #function "\n"                                                                            \
            "cancel_" #function ":\n"                                                                                  \
            "    adrp x16, _" #function "@PAGE\n"                                                                      \
            "    add x16, x16, _" #function "@PAGEOFF\n"                                                               \
            "    b " GATE_CANCEL(function) "\n");
// Makes a function available that a thread needs outside of the kernel layer.
#define DARWIN_UNGATED(function) static_assert(sizeof(&function));
#endif
