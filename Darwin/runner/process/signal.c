#include "runner/process/process.h"

#include "runner/shim.h"
#include "runner/state.h"
#include "runner/system/jit.h"
#include "shared/copy.h"
#include "shared/wait.h"

#include <signal.h>
#include <sys/ucontext.h>

// A worker keeps the actions of all signals itself.
#ifndef DARWIN_WORKER
extern int __pthread_kill(mach_port_t thread, int signal);
extern int __pthread_sigmask(int how, const sigset_t *set, sigset_t *old);

static _Atomic(struct sigaction) handlers[NSIG];

static bool handles(int sig) {
    return sig == SIGSEGV || sig == SIGBUS || sig == SIGILL;
}

// The others only for the reports of crashes.
static bool intercept(int sig) {
    return handles(sig) || sig == SIGTRAP || sig == SIGABRT || sig == SIGFPE || sig == SIGSYS;
}

static bool interrupts(int sig) {
    struct sigaction action = atomic_load(&handlers[sig]);
    return action.sa_handler != SIG_DFL && action.sa_handler != SIG_IGN && !(action.sa_flags & SA_RESTART);
}

void darwin_signal_default(int sig) {
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigaction(sig, &action, nullptr);
    __pthread_kill((darwin_gate_current() ?: gate_create())->port, sig);
}
DARWIN_UNGATED(darwin_signal_default)

darwin_signal_verdict darwin_signal_receive(int *arrived, siginfo_t *info, ucontext_t *context,
                                            struct sigaction *action) {
    int sig = *arrived;
    int saved = errno;
    const darwin_gate *gate = darwin_gate_current();
    darwin_gate_recall(sig, info);
    if (gate && gate->reporting) {
        return DARWIN_SIGNAL_TERMINATES;
    }
    if (handles(sig)) {
        sigset_t handling = context->uc_sigmask | ~DARWIN_SYNCHRONOUS;
        __pthread_sigmask(SIG_SETMASK, &handling, nullptr);
        bool handled = sig == SIGILL ? darwin_instruction_emulate(arrived, info, context) : darwin_jit_fault(context);
        errno = saved;
        if (handled) {
            return DARWIN_SIGNAL_DONE;
        }
        sig = *arrived;
    }
    bool inside = darwin_gate_inside();
    bool faulted = (DARWIN_SYNCHRONOUS & sigmask(sig)) && !(inside && darwin_gate_doubts(context));
    if (faulted && copy_recover(sig, info, context)) {
        return DARWIN_SIGNAL_DONE;
    }
    *action = atomic_load(&handlers[sig]);
    if (inside) {
        if (faulted) {
            return intercept(sig) ? DARWIN_SIGNAL_CRASHES : DARWIN_SIGNAL_TERMINATES;
        }
        if (action->sa_handler != SIG_IGN) {
            darwin_gate_defer(sig, info, context);
        }
        return DARWIN_SIGNAL_DONE;
    }
    sigset_t blocked = darwin_gate_catch(context);
    if (action->sa_handler == SIG_IGN) {
        return DARWIN_SIGNAL_DONE;
    }
    if (action->sa_handler == SIG_DFL) {
        return intercept(sig) ? DARWIN_SIGNAL_CRASHES : DARWIN_SIGNAL_TERMINATES;
    }
    if ((action->sa_flags & SA_RESETHAND) && sig != SIGILL && sig != SIGTRAP) {
        struct sigaction expected = *action;
        struct sigaction reset = {.sa_handler = SIG_DFL};
        if (atomic_compare_exchange_strong(&handlers[sig], &expected, reset) && !intercept(sig)) {
            sigaction(sig, &reset, nullptr);
        }
    }
    blocked |= action->sa_mask | (action->sa_flags & SA_NODEFER ? 0 : sigmask(sig));
    __pthread_sigmask(SIG_SETMASK, &blocked, nullptr);
    errno = saved;
    return DARWIN_SIGNAL_RUNS;
}
DARWIN_UNGATED(darwin_signal_receive)

int darwin_sigaction(int sig, const struct sigaction *action, struct sigaction *old);

// Only `old` belongs to the program.
int darwin_sigaction(int sig, const struct sigaction *action, struct sigaction *old) {
    if (sig <= 0 || sig >= NSIG || sig == SIGKILL || sig == SIGSTOP) {
        return sigaction(sig, action, old);
    }
    struct sigaction next, host, previous, wrapper;
    if (action) {
        next = *action;
        next.sa_mask = darwin_blockable(next.sa_mask);
        action = &next;
        // Until darwin_signal_receive knows what the thread has to block.
        wrapper = (struct sigaction){.sa_sigaction = darwin_hooks.arrive,
                                     .sa_mask = ~(sigset_t)0,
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
    return !old || copyout(host.sa_sigaction == darwin_hooks.arrive ? &previous : &host, old, sizeof(*old)) ? 0 : -1;
}
DARWIN_ENTRY(darwin_sigaction)

static int shim_pthread_sigmask(int how, const sigset_t *set, sigset_t *old) {
    if (set && how != SIG_BLOCK && how != SIG_UNBLOCK && how != SIG_SETMASK) {
        return EINVAL;
    }
    sigset_t changed = 0, previous;
    if (set && !copyin(set, &changed, sizeof(changed))) {
        return EFAULT;
    }
    if (how != SIG_UNBLOCK) {
        changed = darwin_blockable(changed);
    }
    darwin_gate_mask(how, set ? &changed : nullptr, &previous);
    return !old || copyout(&previous, old, sizeof(previous)) ? 0 : EFAULT;
}
DARWIN_CALL(pthread_sigmask)

static int shim_sigprocmask(int how, const sigset_t *set, sigset_t *old) {
    int error = shim_pthread_sigmask(how, set, old);
    return error ? shim_fail(error) : 0;
}
DARWIN_CALL(sigprocmask)

static int shim___sigsuspend(sigset_t mask) {
    return wait_sigsuspend(darwin_blockable(mask));
}
DARWIN_CALL_CANCELABLE(__sigsuspend)

int darwin_signal_init(void) {
    darwin_signal_interrupts = interrupts;
    const int faults[] = {SIGBUS, SIGSEGV, SIGILL, SIGTRAP, SIGABRT, SIGFPE, SIGSYS};
    for (size_t i = 0; i < sizeof(faults) / sizeof(*faults); i++) {
        int sig = faults[i];
        if (intercept(sig)) {
            struct sigaction action;
            if (sigaction(sig, nullptr, &action) || darwin_sigaction(sig, &action, nullptr)) {
                return errno;
            }
        }
    }
    return 0;
}
DARWIN_ENTRY(darwin_signal_init)
#endif
