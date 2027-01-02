#include "worker/handlers.h"

#include "runner/loader/missing.h"
#include "runner/process/process.h"
#include "worker/control.h"
#include "worker/glue.h"
#include "worker/process.h"
#include "worker/shim.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <string.h>

extern int __sigreturn(void *context, int style, uintptr_t token);

static void *serve(void *) {
    pthread_setname_np("darwin-signals");
    signals_serve();
}

int signals_init(void) {
    signals_prepare();
    sigset_t previous;
    signals_block(&previous);
    pthread_t thread;
    int error = pthread_create(&thread, nullptr, serve, nullptr);
    signals_unblock_async(&previous);
    return error;
}

// MARK: - Arrival

// mach_o::UnsafeHeader::hasMachOMagic in /usr/lib/dyld dereferences a null header from _dyld_get_image_uuid when
// libsystem_trace inspects guest os_state handlers unknown to dyld.
static bool is_header_check(const uint32_t *pc) {
    if ((pc[0] & 0xffffffe0) != 0xb9400000) {
        return false;
    }
    for (int i = 1; i < 12; ++i) {
        if (pc[i] == 0xd65f03c0) {
            return true;
        }
    }
    return false;
}

static bool recover_null_header(const siginfo_t *info, ucontext_t *context) {
    _STRUCT_ARM_THREAD_STATE64 *state = &context->uc_mcontext->__ss;
    const uint32_t *pc = (const uint32_t *)arm_thread_state64_get_pc(*state);
    Dl_info image = {};
    if (info->si_addr || state->__x[0] || !dladdr(pc, &image) || strcmp(image.dli_fname, "/usr/lib/dyld") != 0 ||
        !is_header_check(pc)) {
        return false;
    }
    state->__x[0] = 0;
    arm_thread_state64_set_pc_fptr(*state, (void *)arm_thread_state64_get_lr(*state));
    return true;
}

bool signal_enter(int number, siginfo_t *info, void *context, signal_frame *frame) {
    int saved = errno;
    signal_verdict verdict = signals_filter(&number, info, context);
    if (verdict == SIGNAL_FAULTS && (number == SIGSEGV || number == SIGBUS)) {
        if (recover_null_header(info, context)) {
            return false;
        }
        darwin_missing_symbol_check((uintptr_t)arm_thread_state64_get_pc(((ucontext_t *)context)->uc_mcontext->__ss));
        darwin_missing_symbol_check((uintptr_t)info->si_addr);
    }
    errno = saved;
    if (verdict == SIGNAL_FAULTS || verdict == SIGNAL_ARRIVES) {
        verdict = signals_deliver(number, info, context, frame);
    }
    if (verdict == SIGNAL_CRASHES && !darwin_gate_inside()) {
        darwin_gate_report(number);
        darwin_crash_report(number, info, context);
        darwin_gate_report_end();
        worker_terminate(number);
    }
    if (verdict == SIGNAL_CRASHES || verdict == SIGNAL_TERMINATES) {
        process_crash(number);
    }
    if (verdict != SIGNAL_RUNS) {
        return false;
    }
    frame->host_bypass = darwin_host_bypass_suspend();
    return true;
}

void signals_abort(void) {
    signals_catch(SIGABRT);
    guest_sigmask(SIG_UNBLOCK, &(sigset_t){sigmask(SIGABRT)}, nullptr);
    signals_raise(SIGABRT);
    worker_terminate(SIGABRT);
}
WORKER_SHIM_AS(abort, signals_abort)

extern int cancel_signals_wait(const sigset_t *set, int *number) __asm__("cancel_signals_wait");

static int shim_sigwait(const sigset_t *set, int *number) {
    int saved = errno;
    int error = cancel_signals_wait(set, number) == 0 ? 0 : errno;
    errno = saved;
    return error;
}
WORKER_SHIM(sigwait)

static int shim_pthread_kill(pthread_t thread, int number) {
    signals_forget(number);
    return pthread_kill(thread_native(thread), number);
}
WORKER_SHIM(pthread_kill)

// MARK: - Jumps

enum : unsigned { RESET_ALTERNATE_STACK = 0x80000000 };

typedef struct {
    uint64_t registers[21];
    sigset_t mask;
    int alternate;
} saved_jump;

static_assert(sizeof(saved_jump) <= sizeof(jmp_buf));

static int shim_sigaltstack(const stack_t *stack, stack_t *old) {
    stack_t next;
    if (stack) {
        next = *stack;
    }
    return guest_alternate_stack(stack ? &next : nullptr, old);
}
WORKER_SHIM(sigaltstack)

static bool on_alternate_stack(uintptr_t address) {
    const stack_t *stack = &thread_current()->alternate;
    return !(stack->ss_flags & SS_DISABLE) && address - (uintptr_t)stack->ss_sp < stack->ss_size;
}

void signals_leave_alternate_stack(void) {
    stack_t current;
    if (sigaltstack(nullptr, &current) == 0 && (current.ss_flags & SS_ONSTACK)) {
        __sigreturn(nullptr, (int)RESET_ALTERNATE_STACK, 0);
    }
}

void worker_save_mask(saved_jump *jump);

void worker_save_mask(saved_jump *jump) {
    jump->mask = thread_current()->mask;
    jump->alternate = on_alternate_stack(jump->registers[12]);
}

void worker_restore_mask(const saved_jump *jump);

void worker_restore_mask(const saved_jump *jump) {
    if (!jump->alternate && on_alternate_stack((uintptr_t)__builtin_frame_address(0))) {
        signals_leave_alternate_stack();
    }
    guest_sigmask(SIG_SETMASK, &jump->mask, nullptr);
}

extern int worker_save(jmp_buf), worker_setjmp(jmp_buf), worker_sigsetjmp(sigjmp_buf, int);
extern void worker_restore(jmp_buf, int), worker_longjmp(jmp_buf, int), worker_siglongjmp(sigjmp_buf, int);
WORKER_SHIM_AS(setjmp, worker_setjmp)
WORKER_SHIM_AS(_setjmp, worker_save)
WORKER_SHIM_AS(sigsetjmp, worker_sigsetjmp)
WORKER_SHIM_AS(longjmp, worker_longjmp)
WORKER_SHIM_AS(_longjmp, worker_restore)
WORKER_SHIM_AS(siglongjmp, worker_siglongjmp)
