#include "runner/process/process.h"

#include "runner/loader/missing.h"
#include "runner/shim.h"
#include "runner/state.h"
#include "runner/system/jit.h"

#include <signal.h>
#include <sys/ucontext.h>

#ifdef DARWIN_WORKER
// A worker keeps the actions of all signals itself.
#define shim_sigaction guest_sigaction
#define intercept(sig) true
#define sigprocmask guest_sigmask

static struct sigaction action_of(int sig) {
    struct sigaction action = {};
    guest_sigaction(sig, nullptr, &action);
    return action;
}
#else
static _Atomic(struct sigaction) handlers[NSIG];
static bool instructions_missing;

static bool intercept(int sig) {
    return sig == SIGSEGV || sig == SIGBUS || (sig == SIGILL && instructions_missing);
}

static void fault_handler(int sig, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    _STRUCT_ARM_THREAD_STATE64 *state = &uc->uc_mcontext->__ss;
    if (sig == SIGILL) {
        if (darwin_instruction_emulate(uc)) {
            return;
        }
    } else {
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
        sigaction(sig, &action, nullptr);
        raise(sig);
        return;
    }
    if ((action.sa_flags & SA_RESETHAND) && sig != SIGILL) {
        struct sigaction expected = action;
        struct sigaction reset = {.sa_handler = SIG_DFL};
        atomic_compare_exchange_strong(&handlers[sig], &expected, reset);
    }
    if (action.sa_flags & SA_SIGINFO) {
        action.sa_sigaction(sig, info, context);
    } else {
        action.sa_handler(sig);
    }
}

static int shim_sigaction(int sig, const struct sigaction *action, struct sigaction *old) {
    if (!intercept(sig)) {
        return sigaction(sig, action, old);
    }
    struct sigaction previous;
    if (action) {
        struct sigaction wrapper = {.sa_sigaction = fault_handler,
                                    .sa_mask = action->sa_mask,
                                    .sa_flags = (action->sa_flags | SA_SIGINFO) & ~SA_RESETHAND};
        if (sigaction(sig, &wrapper, nullptr) != 0) {
            return -1;
        }
        previous = atomic_exchange(&handlers[sig], *action);
    } else {
        previous = atomic_load(&handlers[sig]);
    }
    if (old) {
        *old = previous;
    }
    return 0;
}
DARWIN_SHIM(sigaction)

static struct sigaction action_of(int sig) {
    return atomic_load(&handlers[sig]);
}

int darwin_signal_init(void) {
    instructions_missing = darwin_instructions_missing();
    const int faults[] = {SIGBUS, SIGSEGV, SIGILL};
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
    if (!intercept(sig)) {
        return signal(sig, handler);
    }
    struct sigaction action = {.sa_handler = handler, .sa_flags = SA_RESTART}, old;
    return shim_sigaction(sig, &action, &old) ? SIG_ERR : old.sa_handler;
}
DARWIN_SHIM(signal)
DARWIN_SHIM_AS(bsd_signal, shim_signal)

static int shim_siginterrupt(int sig, int interrupt) {
    if (!intercept(sig)) {
        return siginterrupt(sig, interrupt);
    }
    struct sigaction action = action_of(sig);
    if (interrupt) {
        action.sa_flags &= ~SA_RESTART;
    } else {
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
    if (!intercept(sig)) {
        return sigset(sig, handler);
    }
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
