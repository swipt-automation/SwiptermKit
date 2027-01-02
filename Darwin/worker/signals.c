#include "worker/signals.h"

#include "broker/message.h"
#include "broker/protocol.h"
#include "runner/process/process.h"
#include "runner/runtime.h"
#include "shared/copy.h"
#include "shared/lock.h"
#include "shared/wait.h"
#include "worker/control.h"
#include "worker/glue.h"
#include "worker/handlers.h"
#include "worker/jit.h"
#include "worker/process.h"
#include "worker/shim.h"

#include <errno.h>
#include <mach/arm/thread_status.h>
#include <mach/semaphore.h>
#include <mach/task.h>
#include <os/lock.h>
#include <string.h>
#include <sys/param.h>
#include <unistd.h>

extern int __pthread_kill(mach_port_t thread, int signal);
extern int __pthread_sigmask(int how, const sigset_t *set, sigset_t *old);
extern int __sigaltstack(const stack_t *stack, stack_t *old);

static_assert(sizeof(signal_frame) <= SIGNAL_FRAME_SIZE);

static const sigset_t synchronous = DARWIN_SYNCHRONOUS;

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

// MARK: - Masks of the runtime

static void block_asynchronous(void) {
    sigset_t asynchronous = ~synchronous;
    __pthread_sigmask(SIG_SETMASK, &asynchronous, nullptr);
}

void signals_block(sigset_t *previous) {
    darwin_gate_mask(SIG_SETMASK, &(sigset_t){~(sigset_t)0}, previous);
}
DARWIN_ENTRY(signals_block)

void signals_block_async(sigset_t *previous) {
    darwin_gate_mask(SIG_SETMASK, &(sigset_t){~synchronous}, previous);
}
DARWIN_ENTRY(signals_block_async)

void signals_unblock_async(const sigset_t *mask) {
    darwin_gate_mask(SIG_SETMASK, mask, nullptr);
}
DARWIN_ENTRY(signals_unblock_async)

void signals_hold(void) {
    block_asynchronous();
    darwin_gate_abandon();
}
DARWIN_UNGATED(signals_hold)

sigset_t signals_pending(void) {
    const darwin_gate *gate = darwin_gate_current();
    sigset_t pending = 0;
    sigpending(&pending);
    return pending | gate->faults | (gate->number ? sigmask(gate->number) : 0);
}
DARWIN_ENTRY(signals_pending)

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
    // Whether the proxy closed the gates for a stop.
    bool stopped;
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
    os_unfair_lock_lock(&threads->lock);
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
    os_unfair_lock_unlock(&threads->lock);
    return found ?: oldest;
}

static void suspend_guest(void) {
    if (!proxy.stopped) {
        darwin_gates_close(true);
        proxy.stopped = true;
    }
}

static void resume_guest(void) {
    if (proxy.stopped) {
        proxy.stopped = false;
        darwin_gates_open();
    }
}

// EVFILT_SIGNAL does not see pthread_kill(2). kill(2) takes the first thread that does not block the signal right now,
// or any when all do, so the calling thread offers itself and signal_enter passes the signal on.
static void send_signal(int number) {
    while (number == SIGUSR2 && proxy.restoring) {
        darwin_yield();
    }
    sigset_t set = sigmask(number), previous;
    __pthread_sigmask(SIG_UNBLOCK, &set, &previous);
    proxy.sending = number;
    (kill)((getpid)(), number);
    proxy.sending = 0;
    __pthread_sigmask(SIG_SETMASK, &previous, nullptr);
}

// Returns the signal that the program gets.
static int receive_signal(const darwin_event *event) {
    int number = event->signal.number;
    if (number == SIGSTOP) {
        suspend_guest();
        return 0;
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
            suspend_guest();
            darwin_client_stopped(worker_process.broker, number, event->signal.sequence);
            return 0;
        }
    }
    return number;
}

static int receive_event(const darwin_event *event) {
    switch ((uint32_t)event->kind) {
    case DARWIN_EVENT_SIGNAL:
        return receive_signal(event);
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
        if (event->signal.sequence > proxy.continued) {
            suspend_guest();
            darwin_client_stopped(worker_process.broker, event->signal.number, event->signal.sequence);
        }
        // The thread that waits for this must not go on before it is suspended.
        ++proxy.stops;
        break;
    case EVENT_SETTLE:
        atomic_store_explicit((_Atomic bool *)(uintptr_t)event->signal.sequence, true, memory_order_release);
        break;
    default:
        break;
    }
    return 0;
}

void signals_serve(void) {
    block_asynchronous();
    darwin_gate_serve();
    for (;;) {
        semaphore_wait(proxy.wake);
        mach_port_t events = proxy.events;
        darwin_event event;
        while (events && darwin_client_receive_event(events, &event) == 0) {
            proxy.busy = true;
            // A thread that is suspended may be about to wait for the pause.
            while (proxy.paused && !proxy.stopped) {
                proxy.busy = false;
                semaphore_wait(proxy.unpaused);
                proxy.busy = true;
            }
            darwin_gate_enter();
            int number = receive_event(&event);
            darwin_gate_leave();
            if (number) {
                send_signal(number);
            }
            proxy.busy = false;
        }
        darwin_gate_enter();
        resume_guest();
        darwin_gate_leave();
        semaphore_signal(proxy.ended);
    }
}
DARWIN_UNGATED(signals_serve)

static bool interrupts(int number) {
    const struct sigaction *action = &state()->actions[number];
    return action->sa_handler != SIG_DFL && action->sa_handler != SIG_IGN && !(action->sa_flags & SA_RESTART);
}

void signals_prepare(void) {
    semaphore_create(mach_task_self(), &proxy.wake, SYNC_POLICY_FIFO, 0);
    semaphore_create(mach_task_self(), &proxy.ended, SYNC_POLICY_FIFO, 0);
    semaphore_create(mach_task_self(), &proxy.unpaused, SYNC_POLICY_FIFO, 0);
    darwin_signal_interrupts = interrupts;
}
DARWIN_ENTRY(signals_prepare)

void signals_pause(void) {
    proxy.paused = true;
    darwin_gate_rest();
    while (proxy.busy) {
        darwin_yield();
    }
    darwin_gate_resume();
}
DARWIN_ENTRY(signals_pause)

void signals_resume(void) {
    proxy.paused = false;
    semaphore_signal(proxy.unpaused);
}
DARWIN_ENTRY(signals_resume)

void signals_attach(mach_port_t events) {
    memset(proxy.received, 0, sizeof(proxy.received));
    proxy.continued = 0;
    proxy.events = events;
    semaphore_signal(proxy.wake);
}
DARWIN_ENTRY(signals_attach)

void signals_detach(void) {
    mach_port_t events = proxy.events;
    if (events) {
        mach_port_mod_refs(mach_task_self(), events, MACH_PORT_RIGHT_RECEIVE, -1);
        darwin_gate_rest();
        while (semaphore_wait(proxy.ended) == KERN_ABORTED) {}
        darwin_gate_resume();
        proxy.events = MACH_PORT_NULL;
    }
}
DARWIN_ENTRY(signals_detach)

void signals_settle(void) {
    mach_port_t events = proxy.events;
    if (events) {
        _Atomic bool done = false;
        darwin_event event = {.kind = (darwin_event_kind)EVENT_SETTLE, .signal.sequence = (uintptr_t)&done};
        broker_message message = {.kind = BROKER_EVENT, .data = &event, .size = sizeof(event)};
        broker_destination destination = {.port = events, .type = MACH_MSG_TYPE_MAKE_SEND_ONCE, .wait = true};
        if (broker_send(destination, &message) == KERN_SUCCESS) {
            darwin_gate_rest();
            while (!atomic_load_explicit(&done, memory_order_acquire)) {
                darwin_yield();
            }
            darwin_gate_resume();
        }
    }
}
DARWIN_ENTRY(signals_settle)

static void stop_by_default(int number) {
    darwin_event event = {.kind = (darwin_event_kind)EVENT_STOP,
                          .signal = {.sequence = proxy.received[number].sequence ?: UINT64_MAX, .number = number}};
    uint32_t stops = proxy.stops;
    broker_message message = {.kind = BROKER_EVENT, .data = &event, .size = sizeof(event)};
    broker_destination destination = {.port = proxy.events, .type = MACH_MSG_TYPE_MAKE_SEND_ONCE, .wait = true};
    if (broker_send(destination, &message) == KERN_SUCCESS) {
        while (proxy.stops == stops) {
            darwin_yield();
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
        host.sa_sigaction = darwin_hooks.arrive;
        // Until signals_deliver knows what the thread has to block.
        host.sa_mask = ~(sigset_t)0;
        host.sa_flags = (custom ? action->sa_flags & ~SA_RESETHAND : SA_RESTART | SA_ONSTACK) | SA_SIGINFO;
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
DARWIN_ENTRY(signals_publish)

int signals_publish_executed(void) {
    os_unfair_lock_lock(&publish_lock);
    darwin_signal_state next = current_signal_state();
    published_signals = next;
    worker_process.signals_published = true;
    int error = darwin_client_executed(worker_process.broker, &next, &darwin_guest.jit, darwin_self->name);
    os_unfair_lock_unlock(&publish_lock);
    return error;
}
DARWIN_ENTRY(signals_publish_executed)

sigset_t signals_ignored(void) {
    sigset_t ignored = 0;
    for (int number = 1; number < NSIG; ++number) {
        if (state()->actions[number].sa_handler == SIG_IGN) {
            ignored |= sigmask(number);
        }
    }
    return ignored;
}
DARWIN_ENTRY(signals_ignored)

void signals_restored(void) {
    for (int number = 1; number < NSIG; ++number) {
        if (number != SIGKILL && number != SIGSTOP) {
            install_action(number, false);
        }
    }
}
DARWIN_ENTRY(signals_restored)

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
DARWIN_ENTRY(signals_discard)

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
DARWIN_ENTRY(signals_start)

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
        *current = next;
        int result = install(number);
        signals_publish();
        if (result != 0) {
            return -1;
        }
    }
    return !old || copyout(&previous, old, sizeof(previous)) ? 0 : -1;
}
DARWIN_ENTRY(guest_sigaction)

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
}

static bool handle_fault(int *number, siginfo_t *info, ucontext_t *context) {
    if (*number == SIGILL) {
        return darwin_instruction_emulate(number, info, context);
    }
    if (*number != SIGSEGV && *number != SIGBUS) {
        return false;
    }
    bool inside = darwin_gate_inside();
    if (!inside) {
        darwin_gate_enter();
    }
    bool handled = jit_handle_fault((uintptr_t)info->si_addr, context);
    if (!inside) {
        darwin_gate_leave();
    }
    return handled;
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

// Whether the runtime put signals off outside of the kernel layer. It leaves those of faults alone even then.
static bool puts_off(const guest_thread *thread, sigset_t blocked) {
    const sigset_t unblockable = synchronous | sigmask(SIGKILL) | sigmask(SIGSTOP), all = ~(sigset_t)0;
    return (blocked | unblockable) == all && (thread->mask | unblockable) != all;
}

signal_verdict signals_filter(int *arrived, siginfo_t *info, ucontext_t *context) {
    int number = *arrived;
    const guest_thread *thread = thread_self();
    const darwin_gate *gate = darwin_gate_current();
    darwin_gate_recall(number, info);
    bool raised = (synchronous & sigmask(number)) != 0;
    bool sent = raised ? !may_be_fault(number, info, context) : was_sent(number, info);
    // A debugger that detached sent it.
    if (number == SIGCONT && !sent) {
        return SIGNAL_DONE;
    }
    sent |= !thread && proxy.sending == number;
    if (raised && gate && gate->reporting) {
        *arrived = gate->reporting;
        return sent ? SIGNAL_DONE : SIGNAL_TERMINATES;
    }
    bool inside = gate && gate->inside;
    if (thread && thread->pending_restore && !inside) {
        block_asynchronous();
        restore_context(context);
        return SIGNAL_DONE;
    }
    if (!inside && !thread && sent) {
        darwin_gate_enter();
        const guest_thread *target = pick_thread(number);
        if (target) {
            __pthread_kill(target->port, number);
        }
        darwin_gate_leave();
        return SIGNAL_DONE;
    }
    if (!inside && raised && sent && thread && puts_off(thread, context->uc_sigmask)) {
        __pthread_kill(thread->port, number);
        context->uc_sigmask |= sigmask(number);
        return SIGNAL_DONE;
    }
    if (raised && !sent) {
        int saved = errno;
        sigset_t handling = context->uc_sigmask | ~synchronous;
        __pthread_sigmask(SIG_SETMASK, &handling, nullptr);
        bool handled = handle_fault(arrived, info, context);
        errno = saved;
        if (handled) {
            return SIGNAL_DONE;
        }
        number = *arrived;
        if (!inside || !darwin_gate_doubts(context)) {
            if (copy_recover(number, info, context)) {
                return SIGNAL_DONE;
            }
            if (inside) {
                return SIGNAL_CRASHES;
            }
        }
    }
    if (inside) {
        if (state()->actions[number].sa_handler != SIG_IGN) {
            darwin_gate_defer(number, info, context);
        }
        return SIGNAL_DONE;
    }
    return raised && !sent ? SIGNAL_FAULTS : SIGNAL_ARRIVES;
}
DARWIN_UNGATED(signals_filter)

signal_verdict signals_deliver(int number, const siginfo_t *info, ucontext_t *interrupted, signal_frame *frame) {
    int saved = errno;
    struct sigaction action = state()->actions[number];
    sigset_t blocked = darwin_gate_catch(interrupted) | action.sa_mask;
    if (action.sa_handler == SIG_IGN) {
        return SIGNAL_DONE;
    }
    if (action.sa_handler == SIG_DFL) {
        if (default_of(number) == ACTION_TERMINATE) {
            return SIGNAL_CRASHES;
        }
        if (default_of(number) == ACTION_STOP) {
            stop_by_default(number);
        }
        errno = saved;
        return SIGNAL_DONE;
    }
    if ((action.sa_flags & SA_RESETHAND) && number != SIGILL && number != SIGTRAP) {
        state()->actions[number] = (struct sigaction){};
        install(number);
    }
    frame->handler = (void *)action.sa_sigaction;
    frame->generation = worker_control->fork_generation;
    frame->info = *info;
    frame->context = *interrupted;
    frame->machine = *interrupted->uc_mcontext;
    describe(number, &frame->info);
    frame->arguments[0] = (uintptr_t)number;
    frame->arguments[1] = (uintptr_t)&frame->info;
    frame->arguments[2] = (uintptr_t)interrupted;
    if (!(action.sa_flags & SA_NODEFER)) {
        blocked |= sigmask(number);
    }
    thread_current()->mask = blocked;
    __pthread_sigmask(SIG_SETMASK, &blocked, nullptr);
    errno = saved;
    return SIGNAL_RUNS;
}
DARWIN_UNGATED(signals_deliver)

void signal_leave(signal_frame *frame) {
    darwin_host_bypass_leave(frame->host_bypass);
    guest_thread *thread = thread_self();
    // The handler may have changed it.
    const ucontext_t *interrupted = (const ucontext_t *)frame->arguments[2];
    if (frame->generation == worker_control->fork_generation) {
        thread->mask = interrupted->uc_sigmask;
        return;
    }
    frame->context = *interrupted;
    frame->machine = *interrupted->uc_mcontext;
    // This is a forked child, for which the kernel made no signal frame.
    block_asynchronous();
    proxy.restoring = true;
    sigset_t pending;
    sigpending(&pending);
    thread->pending_signal = (pending & sigmask(SIGUSR2)) != 0;
    thread->pending_restore = frame;
    struct sigaction host = {.sa_sigaction = darwin_hooks.arrive, .sa_mask = UINT32_MAX, .sa_flags = SA_SIGINFO};
    apply_host_action(SIGUSR2, &host, true);
    __pthread_kill(thread->port, SIGUSR2);
    sigset_t blocked = ~(synchronous | sigmask(SIGUSR2));
    __pthread_sigmask(SIG_SETMASK, &blocked, nullptr);
    __builtin_trap();
}
DARWIN_UNGATED(signal_leave)

// MARK: - Masks

int guest_sigmask(int how, const sigset_t *set, sigset_t *old) {
    guest_thread *thread = thread_current();
    sigset_t changed = 0, previous;
    if (set && how != SIG_BLOCK && how != SIG_UNBLOCK && how != SIG_SETMASK) {
        return EINVAL;
    }
    if (set && !copyin(set, &changed, sizeof(changed))) {
        return EFAULT;
    }
    if (how != SIG_UNBLOCK) {
        changed = darwin_blockable(changed);
    }
    darwin_gate_mask(how, set ? &changed : nullptr, &previous);
    if (set) {
        sigset_t next = how == SIG_BLOCK ? previous | changed : how == SIG_UNBLOCK ? previous & ~changed : changed;
        thread->mask = next & ~(sigmask(SIGKILL) | sigmask(SIGSTOP));
    }
    return !old || copyout(&previous, old, sizeof(previous)) ? 0 : EFAULT;
}
DARWIN_ENTRY(guest_sigmask)
WORKER_CALL_AS(pthread_sigmask, guest_sigmask)

static int shim_sigprocmask(int how, const sigset_t *set, sigset_t *old) {
    int error = guest_sigmask(how, set, old);
    return error ? shim_fail(error) : 0;
}
WORKER_CALL(sigprocmask)

static int shim_sigblock(int mask) {
    sigset_t set = (sigset_t)mask, old = 0;
    guest_sigmask(SIG_BLOCK, &set, &old);
    return (int)old;
}
WORKER_CALL(sigblock)

static int shim_sigsetmask(int mask) {
    sigset_t set = (sigset_t)mask, old = 0;
    guest_sigmask(SIG_SETMASK, &set, &old);
    return (int)old;
}
WORKER_CALL(sigsetmask)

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
WORKER_CALL(sighold)

static int shim_sigrelse(int number) {
    return change_mask(SIG_UNBLOCK, number);
}
WORKER_CALL(sigrelse)

static int shim___sigsuspend(sigset_t mask) {
    guest_thread *thread = thread_current();
    sigset_t previous = thread->mask;
    thread->mask = darwin_blockable(mask);
    int result;
    do {
        result = wait_sigsuspend(thread->mask);
    } while (wait_masked_disturbed(result, previous));
    thread->mask = previous;
    return result;
}
WORKER_CALL_CANCELABLE(__sigsuspend)

static int shim_sigpause(int number) {
    sigset_t set = thread_current()->mask;
    if (number <= 0 || number >= NSIG) {
        return shim_fail(EINVAL);
    }
    set &= ~sigmask(number);
    return shim___sigsuspend(set);
}
WORKER_CALL_CANCELABLE(sigpause)

int signals_wait(const sigset_t *set, int *number) {
    guest_thread *thread = thread_current();
    if (!copyin(set, &thread->waiting, sizeof(thread->waiting))) {
        return -1;
    }
    int result;
    do {
        result = (int)DARWIN_WAIT_RESTARTING(SYS___sigwait_nocancel, set, number);
    } while (wait_disturbed(result));
    thread->waiting = 0;
    return result;
}
DARWIN_ENTRY_CANCELABLE(signals_wait)

bool signals_blocked(int number) {
    return (thread_current()->mask & sigmask(number)) != 0;
}
DARWIN_ENTRY(signals_blocked)

int guest_alternate_stack(const stack_t *stack, stack_t *old) {
    stack_t next;
    if (stack && !copyin(stack, &next, sizeof(next))) {
        return -1;
    }
    int result = __sigaltstack(stack ? &next : nullptr, old);
    if (result == 0 && stack) {
        thread_current()->alternate = next;
    }
    return result;
}
DARWIN_ENTRY(guest_alternate_stack)
WORKER_CALL_AS(__sigaltstack, guest_alternate_stack)

void signals_catch(int number) {
    if (state()->actions[number].sa_handler == SIG_IGN) {
        state()->actions[number].sa_handler = SIG_DFL;
    }
    install(number);
}
DARWIN_ENTRY(signals_catch)

int signals_send(int number) {
    proxy.received[number].sequence = 0;
    return (kill)((getpid)(), number);
}
DARWIN_ENTRY(signals_send)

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
DARWIN_ENTRY(signals_raise)

static int shim_raise(int number) {
    if (number < 0 || number >= NSIG) {
        return shim_fail(EINVAL);
    }
    return signals_raise(number);
}
WORKER_CALL(raise)

void signals_forget(int number) {
    if (number > 0 && number < NSIG) {
        proxy.received[number].sequence = 0;
    }
}
DARWIN_ENTRY(signals_forget)
