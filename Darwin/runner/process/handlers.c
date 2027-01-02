#include "runner/process/handlers.h"

#include "runner/loader/missing.h"
#include "runner/process/process.h"
#include "shared/gate.h"

#ifndef DARWIN_WORKER
void darwin_signal_arrives(int sig, siginfo_t *info, void *context) {
    struct sigaction action;
    darwin_signal_verdict verdict = darwin_signal_receive(&sig, info, context, &action);
    if (verdict == DARWIN_SIGNAL_DONE) {
        return;
    }
    if ((sig == SIGSEGV || sig == SIGBUS) && !darwin_gate_inside()) {
        darwin_missing_symbol_check((uintptr_t)arm_thread_state64_get_pc(((ucontext_t *)context)->uc_mcontext->__ss));
        darwin_missing_symbol_check((uintptr_t)info->si_addr);
    }
    if (verdict == DARWIN_SIGNAL_RUNS) {
        uint32_t bypass = darwin_host_bypass_suspend();
        if (action.sa_flags & SA_SIGINFO) {
            action.sa_sigaction(sig, info, context);
        } else {
            action.sa_handler(sig);
        }
        darwin_host_bypass_leave(bypass);
        return;
    }
    if (verdict == DARWIN_SIGNAL_CRASHES && !darwin_gate_inside()) {
        darwin_gate_report(sig);
        darwin_crash_report(sig, info, context);
    }
    darwin_signal_default(sig);
}
#endif
