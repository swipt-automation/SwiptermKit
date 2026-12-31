#include "runner/process/process.h"

#include "runner/loader/missing.h"
#include "runner/shim.h"
#include "runner/state.h"
#include "runner/system/jit.h"
#include "shared/hold.h"

#include <signal.h>
#include <sys/ucontext.h>

#ifdef DARWIN_WORKER
// A worker keeps the actions of all signals itself.
#define shim_sigaction guest_sigaction
#define sigprocmask guest_sigmask

// The signals whose handlers from signal(3) interrupt system calls.
__attribute__((section("__GUEST,__bss"))) static _Atomic sigset_t interrupting;
#else
static _Atomic sigset_t interrupting;
static _Atomic(struct sigaction) handlers[NSIG];

static bool handles(int sig) {
    return sig == SIGSEGV || sig == SIGBUS || sig == SIGILL;
}

// The others only for the reports of crashes.
static bool intercept(int sig) {
    return handles(sig) || sig == SIGTRAP || sig == SIGABRT || sig == SIGFPE || sig == SIGSYS;
}

// Runs in place of every handler of the program.
static void signal_handler(int sig, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    darwin_hold_recall(sig, info);
    _STRUCT_ARM_THREAD_STATE64 *state = &uc->uc_mcontext->__ss;
    if (sig == SIGILL) {
        if (darwin_instruction_emulate(uc)) {
            return;
        }
    } else if (handles(sig)) {
        if (darwin_jit_fault(uc)) {
            return;
        }
        darwin_missing_symbol_check(state->__pc);
        darwin_missing_symbol_check((uintptr_t)info->si_addr);
    }
    struct sigaction action = atomic_load(&handlers[sig]);
    if (action.sa_handler == SIG_IGN) {
        return;
    }
    if (action.sa_handler == SIG_DFL) {
        if (intercept(sig)) {
            darwin_crash_report(sig, info, uc);
        }
        sigaction(sig, &action, nullptr);
        raise(sig);
        return;
    }
    if (darwin_hold_defer(sig, info, uc)) {
        return;
    }
    if ((action.sa_flags & SA_RESETHAND) && sig != SIGILL && sig != SIGTRAP) {
        struct sigaction expected = action;
        struct sigaction reset = {.sa_handler = SIG_DFL};
        if (atomic_compare_exchange_strong(&handlers[sig], &expected, reset) && !intercept(sig)) {
            sigaction(sig, &reset, nullptr);
        }
    }
    uint32_t depth = darwin_hold_suspend(&uc->uc_sigmask);
    if (depth) {
        sigset_t blocked = uc->uc_sigmask | action.sa_mask | (action.sa_flags & SA_NODEFER ? 0 : sigmask(sig));
        pthread_sigmask(SIG_SETMASK, &blocked, nullptr);
    }
    if (action.sa_flags & SA_SIGINFO) {
        action.sa_sigaction(sig, info, context);
    } else {
        action.sa_handler(sig);
    }
    darwin_hold_restore(depth);
}

static int shim_sigaction(int sig, const struct sigaction *action, struct sigaction *old) {
    if (sig <= 0 || sig >= NSIG || sig == SIGKILL || sig == SIGSTOP) {
        return sigaction(sig, action, old);
    }
    struct sigaction next, host, previous, wrapper;
    if (action) {
        next = *action;
        next.sa_mask = darwin_blockable(next.sa_mask);
        action = &next;
        wrapper = (struct sigaction){.sa_sigaction = signal_handler,
                                     .sa_mask = action->sa_mask,
                                     .sa_flags = (action->sa_flags | SA_SIGINFO) & ~SA_RESETHAND};
        previous = atomic_exchange(&handlers[sig], *action);
        // execve(2) keeps that a signal is ignored.
        bool direct =
            !handles(sig) && (action->sa_handler == SIG_IGN || (action->sa_handler == SIG_DFL && !intercept(sig)));
        action = direct ? action : &wrapper;
    } else {
        previous = atomic_load(&handlers[sig]);
    }
    if (sigaction(sig, action, &host) != 0) {
        return -1;
    }
    if (old) {
        *old = host.sa_sigaction == signal_handler ? previous : host;
    }
    return 0;
}
DARWIN_SHIM(sigaction)

static int shim_pthread_sigmask(int how, const sigset_t *set, sigset_t *old) {
    sigset_t blockable = set ? darwin_blockable(*set) : 0;
    return pthread_sigmask(how, set && how != SIG_UNBLOCK ? &blockable : set, old);
}
DARWIN_SHIM(pthread_sigmask)

static int shim_sigprocmask(int how, const sigset_t *set, sigset_t *old) {
    int error = shim_pthread_sigmask(how, set, old);
    return error ? shim_fail(error) : 0;
}
DARWIN_SHIM(sigprocmask)

static int shim_sigsuspend(const sigset_t *mask) {
    sigset_t set = mask ? darwin_blockable(*mask) : 0;
    return sigsuspend(&set);
}
DARWIN_SHIM(sigsuspend)

int darwin_signal_init(void) {
    const int faults[] = {SIGBUS, SIGSEGV, SIGILL, SIGTRAP, SIGABRT, SIGFPE, SIGSYS};
    for (size_t i = 0; i < sizeof(faults) / sizeof(*faults); i++) {
        int sig = faults[i];
        if (intercept(sig)) {
            struct sigaction action;
            if (sigaction(sig, nullptr, &action) || shim_sigaction(sig, &action, nullptr)) {
                return errno;
            }
        }
    }
    return 0;
}
#endif

static sig_t shim_signal(int sig, sig_t handler) {
    bool interrupts = sig > 0 && sig < NSIG && (interrupting & sigmask(sig));
    struct sigaction action = {.sa_handler = handler, .sa_flags = interrupts ? 0 : SA_RESTART}, old;
    return shim_sigaction(sig, &action, &old) ? SIG_ERR : old.sa_handler;
}
DARWIN_SHIM(signal)
DARWIN_SHIM_AS(bsd_signal, shim_signal)

static int shim_siginterrupt(int sig, int interrupt) {
    struct sigaction action;
    if (shim_sigaction(sig, nullptr, &action)) {
        return -1;
    }
    if (interrupt) {
        interrupting |= sigmask(sig);
        action.sa_flags &= ~SA_RESTART;
    } else {
        interrupting &= ~sigmask(sig);
        action.sa_flags |= SA_RESTART;
    }
    return shim_sigaction(sig, &action, nullptr);
}
DARWIN_SHIM(siginterrupt)

static int shim_sigignore(int sig) {
    struct sigaction action = {.sa_handler = SIG_IGN};
    return shim_sigaction(sig, &action, nullptr);
}
DARWIN_SHIM(sigignore)

static sig_t shim_sigset(int sig, sig_t handler) {
    sigset_t mask = 0, previous;
    sigaddset(&mask, sig);
    struct sigaction action = {.sa_handler = handler}, old;
    bool hold = handler == SIG_HOLD;
    if (shim_sigaction(sig, hold ? nullptr : &action, &old) ||
        sigprocmask(hold ? SIG_BLOCK : SIG_UNBLOCK, &mask, &previous)) {
        return SIG_ERR;
    }
    return sigismember(&previous, sig) ? SIG_HOLD : old.sa_handler;
}
DARWIN_SHIM(sigset)

static int shim_sigvec(int sig, const struct sigvec *vector, struct sigvec *old) {
    struct sigaction action, previous;
    if (vector) {
        action = (struct sigaction){.sa_handler = vector->sv_handler,
                                    .sa_mask = (sigset_t)vector->sv_mask,
                                    .sa_flags = vector->sv_flags ^ SV_INTERRUPT};
    }
    if (shim_sigaction(sig, vector ? &action : nullptr, &previous)) {
        return -1;
    }
    if (old) {
        *old = (struct sigvec){.sv_handler = previous.sa_handler,
                               .sv_mask = (int)previous.sa_mask,
                               .sv_flags = previous.sa_flags ^ SV_INTERRUPT};
    }
    return 0;
}
DARWIN_SHIM(sigvec)
