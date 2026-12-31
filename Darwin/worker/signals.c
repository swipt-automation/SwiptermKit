#include "worker/signals.h"

#include "broker/message.h"
#include "broker/protocol.h"
#include "runner/loader/missing.h"
#include "runner/process/process.h"
#include "runner/runtime.h"
#include "shared/hold.h"
#include "worker/control.h"
#include "worker/glue.h"
#include "worker/jit.h"
#include "worker/shim.h"
#include "worker/process.h"

#include <dlfcn.h>
#include <errno.h>
#include <mach/arm/thread_status.h>
#include <mach/semaphore.h>
#include <mach/task.h>
#include <os/lock.h>
#include <sched.h>
#include <setjmp.h>
#include <string.h>
#include <sys/param.h>
#include <unistd.h>

extern int __pthread_kill(mach_port_t thread, int signal);
extern int __sigreturn(void *context, int style, uintptr_t token);

static_assert(sizeof(signal_frame) <= SIGNAL_FRAME_SIZE);

static signals_state *state(void) {
    return &worker_control->signals;
}

typedef enum {
    ACTION_IGNORE,
    ACTION_STOP,
    ACTION_TERMINATE,
} default_action;

static default_action default_of(int number) {
    switch (number) {
    case SIGURG:
    case SIGCONT:
    case SIGCHLD:
    case SIGIO:
    case SIGWINCH:
    case SIGINFO:
        return ACTION_IGNORE;
    case SIGSTOP:
    case SIGTSTP:
    case SIGTTIN:
    case SIGTTOU:
        return ACTION_STOP;
    default:
        return ACTION_TERMINATE;
    }
}

static bool is_fault(int number) {
    return number == SIGSEGV || number == SIGBUS || number == SIGILL;
}

// MARK: - Critical sections

static const sigset_t synchronous =
    sigmask(SIGSEGV) | sigmask(SIGBUS) | sigmask(SIGILL) | sigmask(SIGFPE) | sigmask(SIGTRAP) | sigmask(SIGSYS);

// Thread-specific data of the host, since nothing sets up the thread-local variables of the module.
typedef union {
    void *value;

    struct {
        uint16_t depth;
        // What `depth` is outside of all sections, which is only non-zero for a helper of the runtime.
        uint8_t base;
        // The signal whose crash report the thread writes.
        uint8_t reporting;
        // Signals of faults that another process or the program itself sent meanwhile, and which of them were pending
        // for the thread before.
        uint16_t deferred;
        uint16_t pending;
    };
} critical_state;

static_assert(sizeof(critical_state) == sizeof(void *) && SIGSYS <= 16);

static pthread_key_t critical_key;
// Holds the address of the last instruction that may have faulted in a critical section, and how often it came back in
// the bits above.
static pthread_key_t suspect_key;

static critical_state critical_load(void) {
    return (critical_state){.value = pthread_getspecific(critical_key)};
}

static void critical_store(critical_state critical) {
    pthread_setspecific(critical_key, critical.value);
}

static void block_asynchronous(void) {
    sigset_t asynchronous = ~synchronous;
    pthread_sigmask(SIG_SETMASK, &asynchronous, nullptr);
}

static guest_thread *pick_thread(int number);

// All signals must be blocked, and `mask` is what the thread blocks afterwards.
static void critical_leave(sigset_t mask) {
    critical_state critical = critical_load();
    sigset_t deferred = 0, pending = critical.pending;
    if (--critical.depth == critical.base) {
        deferred = critical.deferred;
        critical.deferred = critical.pending = 0;
    }
    critical_store(critical);
    if (deferred) {
        pthread_setspecific(suspect_key, nullptr);
    }
    for (int number = 1; deferred; ++number) {
        if (!(deferred & sigmask(number))) {
            continue;
        }
        deferred &= ~sigmask(number);
        mach_port_t target = pthread_mach_thread_np(pthread_self());
        if (!(pending & sigmask(number)) && (!thread_self() || (mask & sigmask(number)))) {
            const guest_thread *thread = pick_thread(number);
            if (thread && (!(thread->mask & sigmask(number)) || (thread->waiting & sigmask(number)))) {
                target = thread->port;
            }
        }
        __pthread_kill(target, number);
    }
}

void signals_block(sigset_t *previous) {
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, previous);
}

void signals_block_async(sigset_t *previous) {
    sigset_t mask;
    signals_block(&mask);
    darwin_hold_take(&mask);
    critical_state critical = critical_load();
    if (critical.depth++ == critical.base && (mask & synchronous)) {
        sigset_t pending = 0;
        sigpending(&pending);
        critical.pending = (uint16_t)(pending & synchronous);
    }
    critical_store(critical);
    block_asynchronous();
    if (previous) {
        *previous = mask;
    }
}

void signals_unblock_async(const sigset_t *mask) {
    signals_block(nullptr);
    critical_leave(*mask);
    pthread_sigmask(SIG_SETMASK, mask, nullptr);
}

void signals_thread_started(bool helper) {
    critical_store((critical_state){.depth = 1, .base = helper, .deferred = critical_load().deferred});
    block_asynchronous();
}

void signals_hold(bool keep) {
    signals_block(nullptr);
    darwin_hold_suspend(&(sigset_t){});
    critical_state critical = keep ? critical_load() : (critical_state){};
    critical_store((critical_state){.depth = 1, .deferred = critical.deferred, .pending = critical.pending});
    block_asynchronous();
}

sigset_t signals_pending(void) {
    sigset_t pending = 0;
    sigpending(&pending);
    return pending | critical_load().deferred;
}

// MARK: - Events

static struct {
    semaphore_t wake;
    semaphore_t ended;
    semaphore_t unpaused;
    _Atomic(mach_port_t) events;
    _Atomic bool busy;
    _Atomic bool paused;

    // The broker's description of the last signal of each kind.
    struct {
        _Atomic uint64_t sequence;
        _Atomic int code;
        _Atomic pid_t sender;
        _Atomic int status;
    } received[NSIG];

    uint64_t continued;
    bool stopped;
    mach_port_t suspended[64];
    size_t suspended_count;
    _Atomic uint32_t stops;
    _Atomic bool restoring;
    _Atomic int sending;
} proxy;

enum : uint32_t {
    // Sent by a thread that ran into the default action of a stop signal.
    EVENT_STOP = 0x100,
    EVENT_SETTLE = 0x101,
};

static guest_thread *pick_thread(int number) {
    threads_state *threads = &worker_control->threads;
    sigset_t mask;
    signals_block_async(&mask);
    while (!proxy.stopped && !os_unfair_lock_trylock(&threads->lock)) {
        sched_yield();
    }
    guest_thread *found = nullptr, *oldest = nullptr;
    for (guest_thread *thread = threads->first; thread; thread = thread->next) {
        if (thread->exiting || thread->foreign) {
            continue;
        }
        oldest = thread;
        if (thread->waiting & sigmask(number)) {
            found = thread;
            break;
        }
        if (!(thread->mask & sigmask(number)) && (!found || thread == threads->leader)) {
            found = thread;
        }
    }
    if (!proxy.stopped) {
        os_unfair_lock_unlock(&threads->lock);
    }
    signals_unblock_async(&mask);
    return found ?: oldest;
}

static void suspend_guest(void) {
    if (proxy.stopped) {
        return;
    }
    threads_state *threads = &worker_control->threads;
    sigset_t mask;
    signals_block_async(&mask);
    while (!os_unfair_lock_trylock(&threads->lock)) {
        sched_yield();
    }
    for (guest_thread *thread = threads->first; thread; thread = thread->next) {
        if (!thread->exiting && !thread->foreign && proxy.suspended_count < 64 &&
            thread_suspend(thread->port) == KERN_SUCCESS) {
            proxy.suspended[proxy.suspended_count++] = thread->port;
        }
    }
    proxy.stopped = true;
    os_unfair_lock_unlock(&threads->lock);
    signals_unblock_async(&mask);
}

static void resume_guest(void) {
    proxy.stopped = false;
    while (proxy.suspended_count) {
        thread_resume(proxy.suspended[--proxy.suspended_count]);
    }
}

// EVFILT_SIGNAL does not see pthread_kill(2). kill(2) takes the first thread that does not block the signal right now,
// or any when all do, so the calling thread offers itself and signal_enter passes the signal on.
static void send_signal(int number) {
    sigset_t set = sigmask(number), previous;
    pthread_sigmask(SIG_UNBLOCK, &set, &previous);
    proxy.sending = number;
    (kill)((getpid)(), number);
    proxy.sending = 0;
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
}

static void receive_signal(const darwin_event *event) {
    int number = event->signal.number;
    if (number == SIGSTOP) {
        suspend_guest();
        return;
    }
    proxy.received[number].sequence = event->signal.sequence;
    proxy.received[number].code = event->signal.code;
    proxy.received[number].sender = event->signal.sender;
    proxy.received[number].status = event->signal.status;
    if (number == SIGCONT) {
        proxy.continued = event->signal.sequence;
        resume_guest();
    }
    if (state()->actions[number].sa_handler == SIG_DFL && default_of(number) == ACTION_STOP) {
        guest_thread *thread = pick_thread(number);
        if (!thread || !((thread->mask | thread->waiting) & sigmask(number))) {
            darwin_client_stopped(worker_process.broker, number, event->signal.sequence);
            suspend_guest();
            return;
        }
    }
    while (number == SIGUSR2 && proxy.restoring) {
        sched_yield();
    }
    send_signal(number);
}

static void receive_event(const darwin_event *event) {
    switch ((uint32_t)event->kind) {
    case DARWIN_EVENT_SIGNAL:
        receive_signal(event);
        break;
    case DARWIN_EVENT_GROUP:
        worker_process.parent = event->group.parent;
        worker_process.group = event->group.group;
        worker_process.session = event->group.session;
        worker_process.pty = event->group.pty;
        break;
    case DARWIN_EVENT_DETACH_DEBUGGER:
        jit_detach();
        break;
    case EVENT_STOP:
        ++proxy.stops;
        if (event->signal.sequence > proxy.continued) {
            darwin_client_stopped(worker_process.broker, event->signal.number, event->signal.sequence);
            suspend_guest();
        }
        break;
    case EVENT_SETTLE:
        atomic_store_explicit((_Atomic bool *)(uintptr_t)event->signal.sequence, true, memory_order_release);
        break;
    default:
        break;
    }
}

static void *serve(void *) {
    signals_thread_started(true);
    pthread_setname_np("darwin-signals");
    for (;;) {
        semaphore_wait(proxy.wake);
        mach_port_t events = proxy.events;
        darwin_event event;
        while (events && darwin_client_receive_event(events, &event) == 0) {
            proxy.busy = true;
            while (proxy.paused) {
                proxy.busy = false;
                semaphore_wait(proxy.unpaused);
                proxy.busy = true;
            }
            receive_event(&event);
            proxy.busy = false;
        }
        resume_guest();
        semaphore_signal(proxy.ended);
    }
    return nullptr;
}

int signals_init(void) {
    semaphore_create(mach_task_self(), &proxy.wake, SYNC_POLICY_FIFO, 0);
    semaphore_create(mach_task_self(), &proxy.ended, SYNC_POLICY_FIFO, 0);
    semaphore_create(mach_task_self(), &proxy.unpaused, SYNC_POLICY_FIFO, 0);
    int error = pthread_key_create(&critical_key, nullptr) ?: pthread_key_create(&suspect_key, nullptr);
    if (error) {
        return error;
    }
    sigset_t previous;
    signals_block(&previous);
    pthread_t thread;
    error = pthread_create(&thread, nullptr, serve, nullptr);
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    return error;
}

void signals_pause(void) {
    proxy.paused = true;
    while (proxy.busy) {
        sched_yield();
    }
}

void signals_resume(void) {
    proxy.paused = false;
    semaphore_signal(proxy.unpaused);
}

void signals_attach(mach_port_t events) {
    memset(proxy.received, 0, sizeof(proxy.received));
    proxy.continued = 0;
    proxy.events = events;
    semaphore_signal(proxy.wake);
}

void signals_detach(void) {
    mach_port_t events = proxy.events;
    if (events) {
        mach_port_mod_refs(mach_task_self(), events, MACH_PORT_RIGHT_RECEIVE, -1);
        while (semaphore_wait(proxy.ended) == KERN_ABORTED) {}
        proxy.events = MACH_PORT_NULL;
    }
}

void signals_settle(void) {
    sigset_t previous;
    signals_block_async(&previous);
    mach_port_t events = proxy.events;
    if (events) {
        _Atomic bool done = false;
        darwin_event event = {.kind = (darwin_event_kind)EVENT_SETTLE, .signal.sequence = (uintptr_t)&done};
        broker_message message = {.kind = BROKER_EVENT, .data = &event, .size = sizeof(event)};
        broker_destination destination = {.port = events, .type = MACH_MSG_TYPE_MAKE_SEND_ONCE, .wait = true};
        if (broker_send(destination, &message) == KERN_SUCCESS) {
            while (!atomic_load_explicit(&done, memory_order_acquire)) {
                sched_yield();
            }
        }
    }
    signals_unblock_async(&previous);
}

static void stop_by_default(int number) {
    darwin_event event = {.kind = (darwin_event_kind)EVENT_STOP,
                          .signal = {.sequence = proxy.received[number].sequence ?: UINT64_MAX, .number = number}};
    uint32_t stops = proxy.stops;
    broker_message message = {.kind = BROKER_EVENT, .data = &event, .size = sizeof(event)};
    broker_destination destination = {.port = proxy.events, .type = MACH_MSG_TYPE_MAKE_SEND_ONCE, .wait = true};
    if (broker_send(destination, &message) == KERN_SUCCESS) {
        while (proxy.stops == stops) {
            sched_yield();
        }
    }
}

// MARK: - Actions

static struct sigaction host_actions[NSIG];
static bool host_actions_known[NSIG];

static bool host_action_equal(const struct sigaction *left, const struct sigaction *right) {
    return left->sa_sigaction == right->sa_sigaction && left->sa_mask == right->sa_mask &&
           left->sa_flags == right->sa_flags;
}

static int apply_host_action(int number, const struct sigaction *host, bool force) {
    if (!force && host_actions_known[number] && host_action_equal(&host_actions[number], host)) {
        return 0;
    }
    int result = sigaction(number, host, nullptr);
    if (result == 0) {
        host_actions[number] = *host;
        host_actions_known[number] = true;
    }
    return result;
}

static int install_action(int number, bool force) {
    const struct sigaction *action = &state()->actions[number];
    struct sigaction host = {.sa_handler = action->sa_handler};
    bool custom = action->sa_handler != SIG_DFL && action->sa_handler != SIG_IGN;
    if (custom || is_fault(number) || (action->sa_handler == SIG_DFL && default_of(number) != ACTION_IGNORE)) {
        host.sa_sigaction = glue_signal;
        host.sa_mask = action->sa_mask;
        host.sa_flags = action->sa_flags & ~(custom ? SA_RESETHAND : 0);
        // Those of faults stay blocked only until signal_enter knows what this one is.
        if (!custom || (synchronous & sigmask(number))) {
            sigfillset(&host.sa_mask);
        }
        if (!custom) {
            host.sa_flags = SA_RESTART | SA_ONSTACK;
        }
        host.sa_flags |= SA_SIGINFO;
    }
    if (number == SIGCHLD) {
        host.sa_flags |= action->sa_flags & (SA_NOCLDSTOP | SA_NOCLDWAIT);
    }
    return apply_host_action(number, &host, force);
}

static int install(int number) {
    return install_action(number, false);
}

static darwin_signal_state current_signal_state(void) {
    darwin_signal_state next = {
        .no_child_stop = (state()->actions[SIGCHLD].sa_flags & SA_NOCLDSTOP) != 0,
        .no_child_wait =
            (state()->actions[SIGCHLD].sa_flags & SA_NOCLDWAIT) != 0 || state()->actions[SIGCHLD].sa_handler == SIG_IGN,
        .ignored = signals_ignored(),
    };
    for (int number = 1; number < NSIG; ++number) {
        void (*handler)(int) = state()->actions[number].sa_handler;
        if (handler != SIG_DFL && handler != SIG_IGN) {
            next.caught |= sigmask(number);
        }
    }
    return next;
}

static os_unfair_lock publish_lock = OS_UNFAIR_LOCK_INIT;
static darwin_signal_state published_signals;

int signals_publish(void) {
    os_unfair_lock_lock(&publish_lock);
    darwin_signal_state next = current_signal_state();
    int error = 0;
    if (!worker_process.signals_published || memcmp(&published_signals, &next, sizeof(next)) != 0) {
        published_signals = next;
        worker_process.signals_published = true;
        error = darwin_client_set_signal_state(worker_process.broker, &next);
    }
    os_unfair_lock_unlock(&publish_lock);
    return error;
}

int signals_publish_executed(void) {
    os_unfair_lock_lock(&publish_lock);
    darwin_signal_state next = current_signal_state();
    published_signals = next;
    worker_process.signals_published = true;
    int error = darwin_client_executed(worker_process.broker, &next, &darwin_guest.jit, darwin_self->name);
    os_unfair_lock_unlock(&publish_lock);
    return error;
}

sigset_t signals_ignored(void) {
    sigset_t ignored = 0;
    for (int number = 1; number < NSIG; ++number) {
        if (state()->actions[number].sa_handler == SIG_IGN) {
            ignored |= sigmask(number);
        }
    }
    return ignored;
}

void signals_restored(void) {
    for (int number = 1; number < NSIG; ++number) {
        if (number != SIGKILL && number != SIGSTOP) {
            install_action(number, false);
        }
    }
}

void signals_discard(void) {
    sigset_t pending = 0;
    bool have_pending = sigpending(&pending) == 0;
    struct sigaction ignore = {.sa_handler = SIG_IGN}, initial = {.sa_handler = SIG_DFL};
    for (int number = 1; number < NSIG; ++number) {
        if (number == SIGKILL || number == SIGSTOP) {
            continue;
        }
        if (synchronous & sigmask(number)) {
            apply_host_action(number, &initial, false);
        } else if (!have_pending || (pending & sigmask(number))) {
            apply_host_action(number, &ignore, true);
        }
    }
}

void signals_start(sigset_t ignored) {
    memset(state(), 0, sizeof(*state()));
    for (int number = 1; number < NSIG; ++number) {
        if (ignored & sigmask(number)) {
            state()->actions[number].sa_handler = SIG_IGN;
        }
    }
    for (int number = 1; number < NSIG; ++number) {
        if (number != SIGKILL && number != SIGSTOP) {
            install_action(number, false);
        }
    }
}

int guest_sigaction(int number, const struct sigaction *action, struct sigaction *old) {
    if (number <= 0 || number >= NSIG || (action && (number == SIGKILL || number == SIGSTOP))) {
        errno = EINVAL;
        return -1;
    }
    struct sigaction *current = &state()->actions[number];
    struct sigaction previous = *current;
    if (action) {
        struct sigaction next = *action;
        next.sa_mask = darwin_blockable(next.sa_mask) & ~(sigmask(SIGKILL) | sigmask(SIGSTOP));
        sigset_t mask;
        signals_block_async(&mask);
        *current = next;
        int result = install(number);
        signals_publish();
        signals_unblock_async(&mask);
        if (result != 0) {
            return -1;
        }
    }
    if (old) {
        *old = previous;
    }
    return 0;
}
WORKER_SHIM_AS(sigaction, guest_sigaction)

// MARK: - Handlers

// Rewrites the frame that the kernel made for a signal which signal_leave raised, so that returning from it continues
// what the parent's signal interrupted.
static void restore_context(ucontext_t *context) {
    guest_thread *thread = thread_self();
    const signal_frame *frame = thread->pending_restore;
    thread->pending_restore = nullptr;
    install(SIGUSR2);
    if (thread->pending_signal) {
        thread->pending_signal = false;
        __pthread_kill(thread->port, SIGUSR2);
    }
    proxy.restoring = false;
    _STRUCT_ARM_THREAD_STATE64 *target = &context->uc_mcontext->__ss;
    const _STRUCT_ARM_THREAD_STATE64 *source = &frame->machine.__ss;
    memcpy(target->__x, source->__x, sizeof(target->__x));
    target->__cpsr = source->__cpsr;
    arm_thread_state64_set_pc_fptr(*target, (void *)arm_thread_state64_get_pc(*source));
    arm_thread_state64_set_lr_fptr(*target, (void *)arm_thread_state64_get_lr(*source));
    arm_thread_state64_set_sp(*target, arm_thread_state64_get_sp(*source));
    arm_thread_state64_set_fp(*target, arm_thread_state64_get_fp(*source));
    context->uc_mcontext->__ns = frame->machine.__ns;
    context->uc_sigmask = frame->context.uc_sigmask;
    context->uc_onstack = frame->context.uc_onstack;
    thread->mask = frame->context.uc_sigmask;
    signals_block(nullptr);
    critical_leave(context->uc_sigmask);
    darwin_hold_restore(frame->holds);
}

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

static bool handle_fault(int number, const siginfo_t *info, ucontext_t *context) {
    if (number == SIGILL) {
        return darwin_instruction_emulate(context);
    }
    if (number != SIGSEGV && number != SIGBUS) {
        return false;
    }
    if (jit_handle_fault((uintptr_t)info->si_addr, context) || recover_null_header(info, context)) {
        return true;
    }
    darwin_missing_symbol_check((uintptr_t)arm_thread_state64_get_pc(context->uc_mcontext->__ss));
    darwin_missing_symbol_check((uintptr_t)info->si_addr);
    return false;
}

static bool was_sent(int number, const siginfo_t *info) {
    // The kernel names no sender for a SIGCHLD that is not about a child of this process.
    if (number == SIGCHLD || info->si_pid == (getpid)()) {
        return true;
    }
    // Nor does it for any signal while a debugger is attached (xnu-12377.1.9, bsd/kern/kern_sig.c, psignal_internal).
    const sigset_t raised = sigmask(SIGILL) | sigmask(SIGTRAP) | sigmask(SIGFPE) | sigmask(SIGBUS) | sigmask(SIGSEGV) |
                            sigmask(SIGSYS) | sigmask(SIGPIPE) | sigmask(SIGPROF) | sigmask(SIGVTALRM);
    return !info->si_pid && !(raised & sigmask(number));
}

// Whether an instruction may have caused the signal. XNU keeps one sender for all signals of a process, so it names
// none for many that were sent, and one that an interrupt or a page fault delivers comes with the syndrome of that or
// of any earlier exception (xnu-12377.1.9).
static bool may_be_fault(int number, const siginfo_t *info, const ucontext_t *context) {
    enum { SYSTEM_CALL = 0x15, INSTRUCTION_ABORT = 0x20, DATA_ABORT = 0x24 };

    uint32_t class = context->uc_mcontext->__es.__esr >> 26;
    if (!(synchronous & sigmask(number)) || number == SIGSYS || class == SYSTEM_CALL || was_sent(number, info)) {
        return false;
    }
    return number == SIGSEGV || number == SIGBUS || (class != INSTRUCTION_ABORT && class != DATA_ABORT);
}

static void describe(int number, siginfo_t *info) {
    if (!was_sent(number, info)) {
        return;
    }
    info->si_uid = darwin_cred_current()->ruid;
    if (!proxy.received[number].sequence) {
        info->si_pid = worker_process.id;
        return;
    }
    info->si_code = proxy.received[number].code;
    info->si_pid = proxy.received[number].sender;
    info->si_status = proxy.received[number].status;
}

// Returns false for a signal that the program may see.
static bool handle_critical(int number, bool sent, const ucontext_t *context) {
    critical_state critical = critical_load();
    if (!(synchronous & sigmask(number))) {
        return false;
    }
    if (critical.reporting && !critical.depth) {
        if (!sent) {
            worker_terminate(critical.reporting);
        }
        return true;
    }
    // A thread that is not one of the program may just not be yet.
    if (!critical.depth && thread_self()) {
        return false;
    }
    if (sent && critical.depth == critical.base) {
        return false;
    }
    if (!sent) {
        // Only a fault keeps coming back at once when the thread continues.
        enum { ADDRESS_BITS = 56, FAULT_RETURNS = 8 };

        uintptr_t instruction = (uintptr_t)arm_thread_state64_get_pc(context->uc_mcontext->__ss);
        uintptr_t suspect = (uintptr_t)pthread_getspecific(suspect_key);
        uintptr_t returns = 0;
        if ((critical.deferred & sigmask(number)) && (suspect & ((1ull << ADDRESS_BITS) - 1)) == instruction) {
            returns = (suspect >> ADDRESS_BITS) + 1;
        }
        if (returns == FAULT_RETURNS) {
            if (critical.depth) {
                sigaction(number, &(struct sigaction){.sa_handler = SIG_DFL}, nullptr);
            }
            return critical.depth != 0;
        }
        pthread_setspecific(suspect_key, (const void *)(returns << ADDRESS_BITS | instruction));
    }
    critical.deferred |= (uint16_t)sigmask(number);
    critical_store(critical);
    return true;
}

static void report_crash(int number, const siginfo_t *info, const ucontext_t *context) {
    critical_state critical = critical_load();
    critical.reporting = (uint8_t)number;
    critical_store(critical);
    pthread_sigmask(SIG_UNBLOCK, &synchronous, nullptr);
    darwin_crash_report(number, info, context);
}

bool signal_enter(int number, siginfo_t *info, void *context, signal_frame *frame) {
    ucontext_t *interrupted = context;
    darwin_hold_recall(number, info);
    bool sent = synchronous & sigmask(number) ? !may_be_fault(number, info, interrupted) : was_sent(number, info);
    // A debugger that detached sent it.
    if (number == SIGCONT && !sent) {
        return false;
    }
    sent |= !thread_self() && proxy.sending == number;
    if (handle_critical(number, sent, interrupted)) {
        return false;
    }
    if (!thread_self() && sent) {
        guest_thread *thread = pick_thread(number);
        if (thread) {
            __pthread_kill(thread->port, number);
        }
        return false;
    }
    if (thread_self() && thread_self()->pending_restore) {
        block_asynchronous();
        restore_context(interrupted);
        return false;
    }
    int saved = errno;
    struct sigaction action = state()->actions[number];
    if (action.sa_handler != SIG_IGN && darwin_hold_defer(number, info, interrupted)) {
        return false;
    }
    bool custom = action.sa_handler != SIG_DFL && action.sa_handler != SIG_IGN;
    if (!custom || (synchronous & sigmask(number))) {
        sigset_t handling = interrupted->uc_sigmask | ~synchronous;
        pthread_sigmask(SIG_SETMASK, &handling, nullptr);
    }
    if (handle_fault(number, info, interrupted)) {
        errno = saved;
        return false;
    }
    if (action.sa_handler == SIG_IGN) {
        return false;
    }
    if (action.sa_handler == SIG_DFL) {
        if (default_of(number) == ACTION_TERMINATE) {
            report_crash(number, info, interrupted);
            worker_terminate(number);
        }
        if (default_of(number) == ACTION_STOP) {
            stop_by_default(number);
        }
        errno = saved;
        return false;
    }
    if ((action.sa_flags & SA_RESETHAND) && number != SIGILL && number != SIGTRAP) {
        state()->actions[number] = (struct sigaction){};
        install(number);
    }
    thread_current()->interruptions += !(action.sa_flags & SA_RESTART);
    frame->holds = darwin_hold_suspend(&interrupted->uc_sigmask);
    frame->handler = (void *)action.sa_sigaction;
    frame->generation = worker_control->fork_generation;
    frame->info = *info;
    frame->context = *interrupted;
    frame->machine = *interrupted->uc_mcontext;
    describe(number, &frame->info);
    frame->arguments[0] = (uintptr_t)number;
    frame->arguments[1] = (uintptr_t)&frame->info;
    frame->arguments[2] = (uintptr_t)interrupted;
    sigset_t blocked = interrupted->uc_sigmask | action.sa_mask;
    if (!(action.sa_flags & SA_NODEFER)) {
        blocked |= sigmask(number);
    }
    thread_current()->mask = blocked;
    if (synchronous & sigmask(number)) {
        pthread_sigmask(SIG_SETMASK, &blocked, nullptr);
    }
    errno = saved;
    return true;
}

void signal_leave(signal_frame *frame) {
    guest_thread *thread = thread_self();
    // The handler may have changed it.
    const ucontext_t *interrupted = (const ucontext_t *)frame->arguments[2];
    if (frame->generation == worker_control->fork_generation) {
        thread->mask = interrupted->uc_sigmask;
        darwin_hold_restore(frame->holds);
        return;
    }
    frame->context = *interrupted;
    frame->machine = *interrupted->uc_mcontext;
    // This is a forked child, for which the kernel made no signal frame.
    sigset_t blocked;
    signals_block_async(nullptr);
    proxy.restoring = true;
    sigset_t pending;
    sigpending(&pending);
    thread->pending_signal = (pending & sigmask(SIGUSR2)) != 0;
    thread->pending_restore = frame;
    struct sigaction host = {.sa_sigaction = glue_signal, .sa_mask = UINT32_MAX, .sa_flags = SA_SIGINFO};
    apply_host_action(SIGUSR2, &host, true);
    __pthread_kill(thread->port, SIGUSR2);
    blocked = ~(synchronous | sigmask(SIGUSR2));
    pthread_sigmask(SIG_SETMASK, &blocked, nullptr);
    __builtin_trap();
}

// MARK: - Jumps

enum : unsigned { RESET_ALTERNATE_STACK = 0x80000000 };

typedef struct {
    uint64_t registers[21];
    sigset_t mask;
    int alternate;
} saved_jump;

static_assert(sizeof(saved_jump) <= sizeof(jmp_buf));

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

// MARK: - Masks

int guest_sigmask(int how, const sigset_t *set, sigset_t *old) {
    guest_thread *thread = thread_current();
    sigset_t blockable = set ? darwin_blockable(*set) : 0, previous;
    if (set && how != SIG_UNBLOCK) {
        set = &blockable;
    }
    sigset_t *held = darwin_hold_mask();
    int error = 0;
    if (held) {
        previous = *held;
    } else {
        error = pthread_sigmask(how, set, &previous);
    }
    if (!error && set) {
        sigset_t next = how == SIG_BLOCK ? previous | *set : how == SIG_UNBLOCK ? previous & ~*set : *set;
        // A handler that ran meanwhile put back the mask from before it.
        thread->mask = next & ~(sigmask(SIGKILL) | sigmask(SIGSTOP));
        if (held) {
            *held = thread->mask;
        }
    }
    if (!error && old) {
        *old = previous;
    }
    return error;
}
WORKER_SHIM_AS(pthread_sigmask, guest_sigmask)

static int shim_sigprocmask(int how, const sigset_t *set, sigset_t *old) {
    int error = guest_sigmask(how, set, old);
    return error ? shim_fail(error) : 0;
}
WORKER_SHIM(sigprocmask)

static int shim_sigblock(int mask) {
    sigset_t set = (sigset_t)mask, old = 0;
    guest_sigmask(SIG_BLOCK, &set, &old);
    return (int)old;
}
WORKER_SHIM(sigblock)

static int shim_sigsetmask(int mask) {
    sigset_t set = (sigset_t)mask, old = 0;
    guest_sigmask(SIG_SETMASK, &set, &old);
    return (int)old;
}
WORKER_SHIM(sigsetmask)

static int change_mask(int how, int number) {
    if (number <= 0 || number >= NSIG) {
        return shim_fail(EINVAL);
    }
    sigset_t set = sigmask(number);
    return shim_sigprocmask(how, &set, nullptr);
}

static int shim_sighold(int number) {
    return change_mask(SIG_BLOCK, number);
}
WORKER_SHIM(sighold)

static int shim_sigrelse(int number) {
    return change_mask(SIG_UNBLOCK, number);
}
WORKER_SHIM(sigrelse)

static int shim_sigsuspend(const sigset_t *mask) {
    guest_thread *thread = thread_current();
    sigset_t previous = thread->mask;
    sigset_t set = mask ? darwin_blockable(*mask) : 0;
    thread->mask = set;
    int result = sigsuspend(&set);
    thread->mask = previous;
    return result;
}
WORKER_SHIM(sigsuspend)

static int shim_sigpause(int number) {
    sigset_t set = thread_current()->mask;
    if (number <= 0 || number >= NSIG) {
        return shim_fail(EINVAL);
    }
    set &= ~sigmask(number);
    return shim_sigsuspend(&set);
}
WORKER_SHIM(sigpause)

static int shim_sigwait(const sigset_t *set, int *number) {
    guest_thread *thread = thread_current();
    thread->waiting = *set;
    int error = sigwait(set, number);
    thread->waiting = 0;
    return error;
}
WORKER_SHIM(sigwait)

bool signals_blocked(int number) {
    return (thread_current()->mask & sigmask(number)) != 0;
}

int guest_alternate_stack(const stack_t *stack, stack_t *old) {
    int result = sigaltstack(stack, old);
    if (result == 0 && stack) {
        thread_current()->alternate = *stack;
    }
    return result;
}
WORKER_SHIM_AS(sigaltstack, guest_alternate_stack)

uint64_t signals_interruptions(void) {
    return thread_current()->interruptions;
}

void signals_abort(void) {
    state()->actions[SIGABRT].sa_handler =
        state()->actions[SIGABRT].sa_handler == SIG_IGN ? SIG_DFL : state()->actions[SIGABRT].sa_handler;
    install(SIGABRT);
    guest_sigmask(SIG_UNBLOCK, &(sigset_t){sigmask(SIGABRT)}, nullptr);
    __pthread_kill(thread_current()->port, SIGABRT);
    worker_terminate(SIGABRT);
}
WORKER_SHIM_AS(abort, signals_abort)

int signals_send(int number) {
    proxy.received[number].sequence = 0;
    return (kill)((getpid)(), number);
}

int signals_raise(int number) {
    if (number == SIGSTOP || number == SIGKILL || number == SIGCONT) {
        return guest_kill(worker_process.id, number);
    }
    if (!number) {
        return 0;
    }
    proxy.received[number].sequence = 0;
    int error = __pthread_kill(thread_current()->port, number);
    return error ? shim_fail(errno) : 0;
}

static int shim_raise(int number) {
    if (number < 0 || number >= NSIG) {
        return shim_fail(EINVAL);
    }
    return signals_raise(number);
}
WORKER_SHIM(raise)

static int shim_pthread_kill(pthread_t thread, int number) {
    if (number > 0 && number < NSIG) {
        proxy.received[number].sequence = 0;
    }
    return pthread_kill(thread_native(thread), number);
}
WORKER_SHIM(pthread_kill)
