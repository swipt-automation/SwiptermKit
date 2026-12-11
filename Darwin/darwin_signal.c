#include "darwin_internal.h"
#include "darwin_libc.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

// MARK: - Classification

static bool signal_default_ignored(int signal) {
    switch (signal) {
    case SIGCHLD:
    case SIGURG:
    case SIGWINCH:
    case SIGINFO:
    case SIGCONT:
        return true;
    default:
        return false;
    }
}

static bool signal_default_stops(int signal) {
    return signal == SIGSTOP || signal == SIGTSTP || signal == SIGTTIN || signal == SIGTTOU;
}

static uint64_t signal_bit(int signal) {
    return 1ULL << signal;
}

static const uint64_t stop_signals = (1ULL << SIGSTOP) | (1ULL << SIGTSTP) | (1ULL << SIGTTIN) | (1ULL << SIGTTOU);

// MARK: - Posting

static void discard_pending_locked(darwin_process *process, uint64_t signals) {
    atomic_fetch_and_explicit(&process->pending, ~signals, memory_order_acq_rel);
    if (process->domain == nullptr) {
        return;
    }
    pthread_mutex_lock(&process->domain->lock);
    for (darwin_thread *thread = process->threads; thread != nullptr; thread = thread->next) {
        atomic_fetch_and_explicit(&thread->pending, ~signals, memory_order_acq_rel);
    }
    pthread_mutex_unlock(&process->domain->lock);
}

void darwin_process_report_stop_locked(darwin_process *process) {
    darwin_process *parent = process->ppid == 0 ? nullptr : darwin_process_find_locked(process->container, process->ppid);
    if (parent != nullptr && (parent->signals.actions[SIGCHLD].sa_flags & SA_NOCLDSTOP) == 0) {
        darwin_signal_post_locked(parent, nullptr, SIGCHLD);
    }
    pthread_cond_broadcast(&process->container->cond);
}

static void set_stopped_locked(darwin_process *process, bool stopped) {
    darwin_domain *domain = process->domain;
    if (domain == nullptr) {
        process->stopped = stopped;
        return;
    }
    pthread_mutex_lock(&domain->lock);
    process->stopped = stopped;
    for (darwin_thread *thread = process->threads; thread != nullptr; thread = thread->next) {
        if (!stopped) {
            darwin_thread_continue_locked(thread);
        } else if (thread->running) {
            darwin_thread_kick(thread);
        }
    }
    pthread_cond_broadcast(&domain->cond);
    pthread_mutex_unlock(&domain->lock);
}

void darwin_process_job_control_locked(darwin_process *process, int signal) {
    if (signal == SIGCONT || signal == SIGKILL) {
        discard_pending_locked(process, stop_signals);
        if (process->stopped) {
            set_stopped_locked(process, false);
            if (signal == SIGCONT) {
                process->continued = true;
                darwin_process_report_stop_locked(process);
            }
        }
    } else if (signal_default_stops(signal)) {
        discard_pending_locked(process, signal_bit(SIGCONT));
    }
}

// Whether a thread that may receive the signal blocks it, so that sigwait(2) can still take it.
static bool signal_held_locked(darwin_process *process, darwin_thread *target, int signal) {
    darwin_domain *domain = process->domain;
    if (domain == nullptr) {
        return false;
    }
    bool held = false;
    pthread_mutex_lock(&domain->lock);
    for (darwin_thread *thread = process->threads; thread != nullptr && !held; thread = thread->next) {
        held = !thread->exited && (target == nullptr || thread == target) && sigismember(&thread->mask, signal);
    }
    pthread_mutex_unlock(&domain->lock);
    return held;
}

// Whether every thread that may take the signal blocks it.
static bool signal_blocked_locked(darwin_process *process, darwin_thread *target, int signal) {
    darwin_domain *domain = process->domain;
    if (domain == nullptr) {
        return false;
    }
    bool blocked = true;
    pthread_mutex_lock(&domain->lock);
    for (darwin_thread *thread = process->threads; thread != nullptr && blocked; thread = thread->next) {
        blocked = thread->exited || (target != nullptr && thread != target) || sigismember(&thread->mask, signal);
    }
    pthread_mutex_unlock(&domain->lock);
    return blocked;
}

static void stop_locked(darwin_process *process, int signal) {
    if (process->stopped) {
        return;
    }
    set_stopped_locked(process, true);
    process->stop_signal = signal;
    process->stop_reported = false;
    process->continued = false;
    darwin_process_report_stop_locked(process);
}

void darwin_signal_post_locked(darwin_process *process, darwin_thread *target, int signal) {
    if (process->state != DARWIN_PROCESS_RUNNING) {
        return;
    }
    if ((signal == SIGTSTP || signal == SIGTTIN || signal == SIGTTOU) &&
        process->signals.actions[signal].sa_handler == SIG_DFL &&
        darwin_pgrp_orphaned_locked(process->container, process->pgid)) {
        return;
    }
    darwin_process_job_control_locked(process, signal);
    darwin_event_signal_locked(process, signal);
    darwin_dispatch_signal_locked(process, signal);
    if (process->invocation != nullptr && signal == SIGWINCH) {
        darwin_invocation_resize_locked(process->invocation);
        return;
    }
    if (signal != SIGKILL && signal != SIGSTOP) {
        const struct sigaction *action = &process->signals.actions[signal];
        if (action->sa_handler == SIG_IGN ||
            (action->sa_handler == SIG_DFL && signal_default_ignored(signal) && !signal_held_locked(process, target, signal))) {
            return;
        }
    }
    if (process->invocation != nullptr) {
        if (!signal_default_stops(signal)) {
            darwin_invocation_terminate_locked(process->invocation, signal);
        } else {
            stop_locked(process, signal);
        }
        return;
    }
    // A stop signal with its default action stops the process as it is posted, as in a real kernel, rather than once a
    // thread takes it, so that waits go on through the stop instead of ending to take it. Blocked, it stays pending.
    if (signal_default_stops(signal) &&
        (signal == SIGSTOP || process->signals.actions[signal].sa_handler == SIG_DFL) &&
        (signal == SIGSTOP || !signal_blocked_locked(process, target, signal))) {
        stop_locked(process, signal);
        darwin_ticker_notify_locked(process->container);
        return;
    }
    if (target != nullptr) {
        atomic_fetch_or_explicit(&target->pending, signal_bit(signal), memory_order_release);
    } else {
        atomic_fetch_or_explicit(&process->pending, signal_bit(signal), memory_order_release);
    }
    pthread_cond_broadcast(&process->container->cond);
    darwin_domain *domain = process->domain;
    if (domain == nullptr) {
        return;
    }
    bool unblockable = signal == SIGKILL || signal == SIGSTOP;
    pthread_mutex_lock(&domain->lock);
    for (darwin_thread *thread = process->threads; thread != nullptr; thread = thread->next) {
        if (thread->exited || (target != nullptr && thread != target)) {
            continue;
        }
        darwin_thread_wake(thread);
        if (!unblockable && sigismember(&thread->mask, signal)) {
            continue;
        }
        // A thread suspended while stopped takes the signal once the process continues (SIGKILL continued it).
        if (thread->running && !thread->suspended) {
            darwin_thread_kick(thread);
        }
    }
    pthread_mutex_unlock(&domain->lock);
    darwin_ticker_notify_locked(process->container);
}

void darwin_signal_group_locked(darwin_container *container, pid_t pgid, int signal) {
    for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
        if (process->pgid == pgid && process->state == DARWIN_PROCESS_RUNNING) {
            darwin_signal_post_locked(process, nullptr, signal);
        }
    }
}

int darwin_signal_send(darwin_process *sender, pid_t pid, int signal) {
    darwin_container *container = sender->container;
    if (signal < 0 || signal >= NSIG) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&container->lock);
    bool found = false;
    bool permitted = false;
    for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
        if (process->state != DARWIN_PROCESS_RUNNING) {
            continue;
        }
        bool match = pid > 0     ? process->pid == pid
                     : pid == 0  ? process->pgid == sender->pgid
                     : pid == -1 ? process != sender
                                 : process->pgid == -pid;
        if (!match) {
            continue;
        }
        found = true;
        // As kill(2): the sender is the superuser, or its real or effective user is the real or saved user of the
        // target, or it continues a process of its session.
        const darwin_cred *from = darwin_process_cred(sender);
        const darwin_cred *to = darwin_process_cred(process);
        if (from->uid != 0 && from->ruid != to->ruid && from->ruid != to->svuid && from->uid != to->ruid &&
            from->uid != to->svuid && !(signal == SIGCONT && process->sid == sender->sid)) {
            continue;
        }
        permitted = true;
        if (signal != 0) {
            darwin_signal_post_locked(process, nullptr, signal);
        }
    }
    pthread_mutex_unlock(&container->lock);
    if (!found || !permitted) {
        errno = found ? EPERM : ESRCH;
        return -1;
    }
    return 0;
}

// MARK: - Delivery

static uint64_t blocked_set(const darwin_thread *thread) {
    uint64_t blocked = 0;
    for (int signal = 1; signal < NSIG; ++signal) {
        if (sigismember(&thread->mask, signal) && signal != SIGKILL && signal != SIGSTOP) {
            blocked |= signal_bit(signal);
        }
    }
    return blocked;
}

uint64_t darwin_signals_deliverable(darwin_thread *thread) {
    uint64_t pending = atomic_load_explicit(&thread->pending, memory_order_acquire) |
                       atomic_load_explicit(&thread->process->pending, memory_order_acquire);
    return pending & ~blocked_set(thread);
}

bool darwin_signal_interrupts(darwin_thread *thread) {
    darwin_process *process = thread->process;
    if (process->reducer != nullptr && process->reducer != thread) {
        return true;
    }
    uint64_t deliverable = darwin_signals_deliverable(thread);
    for (int signal = 1; signal < NSIG; ++signal) {
        if (process->signals.actions[signal].sa_handler == SIG_DFL && signal_default_ignored(signal)) {
            deliverable &= ~signal_bit(signal);
        }
    }
    return deliverable != 0;
}

static bool claim(darwin_thread *thread, int signal) {
    uint64_t bit = signal_bit(signal);
    if ((atomic_fetch_and_explicit(&thread->pending, ~bit, memory_order_acq_rel) & bit) != 0) {
        return true;
    }
    return (atomic_fetch_and_explicit(&thread->process->pending, ~bit, memory_order_acq_rel) & bit) != 0;
}

static void park_on_host_stack(void *argument) {
    darwin_thread *thread = argument;
    darwin_run_release(thread);
    if (!darwin_run_acquire(thread)) {
        darwin_thread_exit();
    }
}

static void process_stop(darwin_thread *thread, int signal) {
    darwin_process *process = thread->process;
    darwin_container *container = process->container;
    pthread_mutex_lock(&container->lock);
    stop_locked(process, signal);
    darwin_ticker_notify_locked(container);
    pthread_mutex_unlock(&container->lock);
    darwin_call_on_host_stack(park_on_host_stack, thread);
}

typedef struct {
    struct sigaction action;
    int signal;
} handler_call;

static void handler_run(void *argument) {
    handler_call *call = argument;
    void *handler = darwin_guest_function((const void *)call->action.sa_handler);
    if ((call->action.sa_flags & SA_SIGINFO) != 0) {
        siginfo_t info = {.si_signo = call->signal, .si_code = SI_USER};
        // A signal delivered asynchronously shows the handler the interrupted registers, and resumes with its changes.
        darwin_thread *thread = darwin_thread_current();
        darwin_async_frame *frame = thread->async_frame;
        if (frame == nullptr) {
            DARWIN_GUEST_CALL(void (*)(void *, int, siginfo_t *, void *))(handler, call->signal, &info, nullptr);
            return;
        }
        struct __darwin_mcontext64 mcontext = {.__ss = frame->thread_state, .__ns = frame->neon_state};
        ucontext_t context = {.uc_mcsize = sizeof(mcontext), .uc_mcontext = &mcontext};
        thread->async_frame = nullptr;
        DARWIN_GUEST_CALL(void (*)(void *, int, siginfo_t *, void *))(handler, call->signal, &info, &context);
        thread->async_frame = frame;
        frame->thread_state = mcontext.__ss;
        frame->neon_state = mcontext.__ns;
    } else {
        DARWIN_GUEST_CALL(void (*)(void *, int))(handler, call->signal);
    }
}

static void handler_invoke(darwin_thread *thread, const struct sigaction *action, int signal) {
    handler_call call = {.action = *action, .signal = signal};
    darwin_altstack *altstack = &thread->altstack;
    uintptr_t sp = (uintptr_t)__builtin_frame_address(0);
    uintptr_t low = (uintptr_t)altstack->base;
    bool on_altstack = altstack->enabled && sp >= low && sp < low + altstack->size;
    if ((action->sa_flags & SA_ONSTACK) != 0 && altstack->enabled && !on_altstack) {
        darwin_call_switched(handler_run, &call, (low + altstack->size) & ~(uintptr_t)15);
    } else {
        handler_run(&call);
    }
}

static bool has_handler(const struct sigaction *action, int signal) {
    return signal != SIGKILL && signal != SIGSTOP && action->sa_handler != SIG_DFL && action->sa_handler != SIG_IGN;
}

static uint64_t handled_set(const darwin_process *process) {
    uint64_t handled = 0;
    for (int signal = 1; signal < NSIG; ++signal) {
        if (has_handler(&process->signals.actions[signal], signal)) {
            handled |= signal_bit(signal);
        }
    }
    return handled;
}

// Delivers the deliverable signals, leaving those with handlers pending unless `handlers`. Returns whether every
// handler that ran had SA_RESTART.
static bool deliver(darwin_thread *thread, bool handlers) {
    darwin_process *process = thread->process;
    int saved_errno = errno;
    char drain[64];
    while (read(thread->wake[0], drain, sizeof(drain)) > 0) {
    }
    bool restart = true;
    for (;;) {
        uint64_t deliverable = darwin_signals_deliverable(thread);
        if (!handlers) {
            deliverable &= ~handled_set(process);
        }
        if (deliverable == 0) {
            break;
        }
        int signal = __builtin_ctzll(deliverable);
        if (!claim(thread, signal)) {
            continue;
        }
        struct sigaction action = process->signals.actions[signal];
        if (signal == SIGKILL || signal == SIGSTOP || action.sa_handler == SIG_DFL) {
            if (signal_default_ignored(signal)) {
                continue;
            }
            if (signal_default_stops(signal)) {
                process_stop(thread, signal);
                continue;
            }
            darwin_process_terminate(signal, nullptr);
        }
        if (action.sa_handler == SIG_IGN) {
            continue;
        }
        if ((action.sa_flags & SA_RESETHAND) != 0) {
            process->signals.actions[signal].sa_handler = SIG_DFL;
            process->signals.actions[signal].sa_flags &= ~SA_SIGINFO;
        }
        if ((action.sa_flags & SA_RESTART) == 0) {
            restart = false;
        }
        sigset_t saved = thread->mask;
        if (thread->restore_suspend_mask) {
            thread->restore_suspend_mask = false;
            saved = thread->suspend_mask;
        }
        thread->mask |= action.sa_mask;
        if ((action.sa_flags & SA_NODEFER) == 0) {
            sigaddset(&thread->mask, signal);
        }
        thread->handlers_run++;
        handler_invoke(thread, &action, signal);
        thread->mask = saved;
    }
    if (handlers && thread->restore_suspend_mask) {
        thread->restore_suspend_mask = false;
        thread->mask = thread->suspend_mask;
    }
    darwin_domain *domain = process->domain;
    pthread_mutex_lock(&domain->lock);
    bool doomed = darwin_thread_doomed_locked(thread);
    bool held = darwin_thread_held_locked(thread);
    pthread_mutex_unlock(&domain->lock);
    if (doomed) {
        darwin_thread_exit();
    }
    if (held) {
        darwin_call_on_host_stack(park_on_host_stack, thread);
    }
    errno = saved_errno;
    return restart;
}

bool darwin_signals_deliver(void) {
    return deliver(darwin_thread_current(), true);
}

bool darwin_signals_settle(bool restartable) {
    darwin_thread *thread = darwin_thread_current();
    deliver(thread, false);
    if ((darwin_signals_deliverable(thread) & handled_set(thread->process)) == 0) {
        return false;
    }
    thread->interrupted_restartable = restartable;
    return true;
}

bool darwin_call_restarts(int error) {
    darwin_thread *thread = darwin_thread_current();
    bool restartable = thread->interrupted_restartable;
    thread->interrupted_restartable = false;
    if (darwin_signals_deliverable(thread) == 0 && !restartable) {
        return false;
    }
    return darwin_signals_deliver() && restartable && error == EINTR;
}

void darwin_signals_reset_on_exec(darwin_process *process) {
    for (int signal = 1; signal < NSIG; ++signal) {
        struct sigaction *action = &process->signals.actions[signal];
        if (action->sa_handler != SIG_IGN) {
            action->sa_handler = SIG_DFL;
            action->sa_flags = 0;
            sigemptyset(&action->sa_mask);
        }
    }
}

// MARK: - Alarms

uint64_t darwin_alarms_fire_locked(darwin_container *container, uint64_t now) {
    uint64_t next = 0;
    for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
        if (process->alarm_deadline == 0 || process->state != DARWIN_PROCESS_RUNNING) {
            continue;
        }
        if (process->alarm_deadline <= now) {
            darwin_signal_post_locked(process, nullptr, SIGALRM);
            process->alarm_deadline = process->alarm_interval == 0 ? 0 : now + process->alarm_interval;
        }
        if (process->alarm_deadline != 0 && (next == 0 || process->alarm_deadline < next)) {
            next = process->alarm_deadline;
        }
    }
    return next;
}

static uint64_t timeval_ns(const struct timeval *value) {
    return (uint64_t)value->tv_sec * 1000000000 + (uint64_t)value->tv_usec * 1000;
}

static struct timeval ns_timeval(uint64_t value) {
    return (struct timeval){.tv_sec = (time_t)(value / 1000000000), .tv_usec = (suseconds_t)(value % 1000000000 / 1000)};
}

int shim_setitimer(int which, const struct itimerval *value, struct itimerval *old) {
    if (which != ITIMER_REAL) {
        if (old != nullptr) {
            memset(old, 0, sizeof(*old));
        }
        return 0;
    }
    darwin_process *process = darwin_process_current();
    darwin_container *container = process->container;
    pthread_mutex_lock(&container->lock);
    uint64_t now = darwin_monotonic_ns();
    if (old != nullptr) {
        old->it_interval = ns_timeval(process->alarm_interval);
        old->it_value = ns_timeval(process->alarm_deadline > now ? process->alarm_deadline - now : 0);
    }
    if (value != nullptr) {
        uint64_t delay = timeval_ns(&value->it_value);
        process->alarm_deadline = delay == 0 ? 0 : now + delay;
        process->alarm_interval = timeval_ns(&value->it_interval);
        darwin_ticker_notify_locked(container);
    }
    pthread_mutex_unlock(&container->lock);
    return 0;
}
DARWIN_SHIM(setitimer)

int shim_getitimer(int which, struct itimerval *value) {
    return shim_setitimer(which, nullptr, value);
}
DARWIN_SHIM(getitimer)

unsigned int shim_alarm(unsigned int seconds) {
    struct itimerval value = {.it_value = {.tv_sec = seconds}}, old;
    shim_setitimer(ITIMER_REAL, &value, &old);
    return (unsigned int)old.it_value.tv_sec + (old.it_value.tv_usec > 0 ? 1 : 0);
}
DARWIN_SHIM(alarm)

useconds_t shim_ualarm(useconds_t microseconds, useconds_t interval) {
    struct itimerval value = {
        .it_value = {.tv_sec = microseconds / 1000000, .tv_usec = microseconds % 1000000},
        .it_interval = {.tv_sec = interval / 1000000, .tv_usec = interval % 1000000},
    };
    struct itimerval old;
    shim_setitimer(ITIMER_REAL, &value, &old);
    return (useconds_t)(old.it_value.tv_sec * 1000000 + old.it_value.tv_usec);
}
DARWIN_SHIM(ualarm)

// MARK: - Shims

int shim_kill(pid_t pid, int signal) {
    int result = darwin_signal_send(darwin_process_current(), pid, signal);
    darwin_signals_deliver();
    return result;
}
DARWIN_SHIM(kill)

int shim_killpg(pid_t pgid, int signal) {
    return shim_kill(-pgid, signal);
}
DARWIN_SHIM(killpg)

int shim_raise(int signal) {
    darwin_thread *thread = darwin_thread_current();
    darwin_container *container = thread->process->container;
    if (signal <= 0 || signal >= NSIG) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&container->lock);
    darwin_signal_post_locked(thread->process, thread, signal);
    pthread_mutex_unlock(&container->lock);
    darwin_signals_deliver();
    return 0;
}
DARWIN_SHIM(raise)

int shim_sigaction(int signal, const struct sigaction *action, struct sigaction *old) {
    if (signal <= 0 || signal >= NSIG) {
        errno = EINVAL;
        return -1;
    }
    darwin_process *process = darwin_process_current();
    if (old != nullptr) {
        *old = process->signals.actions[signal];
    }
    if (action != nullptr) {
        if (signal == SIGKILL || signal == SIGSTOP) {
            errno = EINVAL;
            return -1;
        }
        process->signals.actions[signal] = *action;
        if (action->sa_handler == SIG_IGN || (action->sa_handler == SIG_DFL && signal_default_ignored(signal))) {
            pthread_mutex_lock(&process->container->lock);
            discard_pending_locked(process, signal_bit(signal));
            pthread_mutex_unlock(&process->container->lock);
        }
    }
    return 0;
}
DARWIN_SHIM(sigaction)

void (*shim_signal(int signal, void (*handler)(int)))(int) {
    struct sigaction action = {.sa_handler = handler, .sa_flags = SA_RESTART}, old;
    if (shim_sigaction(signal, &action, &old) != 0) {
        return SIG_ERR;
    }
    return old.sa_handler;
}
DARWIN_SHIM(signal)
DARWIN_SHIM_AS(bsd_signal, shim_signal)

int shim_siginterrupt(int signal, int flag) {
    darwin_process *process = darwin_process_current();
    if (signal <= 0 || signal >= NSIG) {
        errno = EINVAL;
        return -1;
    }
    if (flag != 0) {
        process->signals.actions[signal].sa_flags &= ~SA_RESTART;
    } else {
        process->signals.actions[signal].sa_flags |= SA_RESTART;
    }
    return 0;
}
DARWIN_SHIM(siginterrupt)

int shim_sigprocmask(int how, const sigset_t *set, sigset_t *old) {
    darwin_thread *thread = darwin_thread_current();
    if (old != nullptr) {
        *old = thread->mask;
    }
    if (set != nullptr) {
        switch (how) {
        case SIG_BLOCK:
            thread->mask |= *set;
            break;
        case SIG_UNBLOCK:
            thread->mask &= ~*set;
            break;
        case SIG_SETMASK:
            thread->mask = *set;
            break;
        default:
            errno = EINVAL;
            return -1;
        }
        sigdelset(&thread->mask, SIGKILL);
        sigdelset(&thread->mask, SIGSTOP);
        darwin_signals_deliver();
    }
    return 0;
}
DARWIN_SHIM(sigprocmask)

int shim_pthread_sigmask(int how, const sigset_t *set, sigset_t *old) {
    return shim_sigprocmask(how, set, old) == 0 ? 0 : errno;
}
DARWIN_SHIM(pthread_sigmask)

int shim_sigsetmask(int mask) {
    sigset_t set = (sigset_t)mask, old;
    shim_sigprocmask(SIG_SETMASK, &set, &old);
    return (int)old;
}
DARWIN_SHIM(sigsetmask)

int shim_sigblock(int mask) {
    sigset_t set = (sigset_t)mask, old;
    shim_sigprocmask(SIG_BLOCK, &set, &old);
    return (int)old;
}
DARWIN_SHIM(sigblock)

int shim_sigpending(sigset_t *set) {
    darwin_thread *thread = darwin_thread_current();
    *set = (sigset_t)((atomic_load_explicit(&thread->pending, memory_order_acquire) |
                       atomic_load_explicit(&thread->process->pending, memory_order_acquire)) >> 1);
    return 0;
}
DARWIN_SHIM(sigpending)

int shim_sigaltstack(const stack_t *stack, stack_t *old) {
    darwin_thread *thread = darwin_thread_current();
    darwin_altstack *altstack = &thread->altstack;
    uintptr_t sp = (uintptr_t)__builtin_frame_address(0);
    bool on_stack = altstack->enabled && sp >= (uintptr_t)altstack->base &&
                    sp < (uintptr_t)altstack->base + altstack->size;
    if (old != nullptr) {
        old->ss_sp = altstack->base;
        old->ss_size = altstack->size;
        old->ss_flags = !altstack->enabled ? SS_DISABLE : on_stack ? SS_ONSTACK : 0;
    }
    if (stack != nullptr) {
        if (on_stack) {
            errno = EPERM;
            return -1;
        }
        if ((stack->ss_flags & SS_DISABLE) != 0) {
            altstack->enabled = false;
        } else {
            if (stack->ss_size < MINSIGSTKSZ) {
                errno = ENOMEM;
                return -1;
            }
            *altstack = (darwin_altstack){.base = stack->ss_sp, .size = stack->ss_size, .enabled = true};
        }
    }
    return 0;
}
DARWIN_SHIM(sigaltstack)

static bool signal_wait(void *argument) {
    darwin_thread *thread = *(darwin_thread **)argument;
    struct pollfd descriptor = {.fd = thread->wake[0], .events = POLLIN};
    while (!darwin_signal_interrupts(thread)) {
        (void)poll(&descriptor, 1, -1);
        char drain[64];
        while (read(thread->wake[0], drain, sizeof(drain)) > 0) {
        }
    }
    return true;
}

int shim_sigsuspend(const sigset_t *mask) {
    darwin_thread *thread = darwin_thread_current();
    thread->suspend_mask = thread->mask;
    thread->restore_suspend_mask = true;
    thread->mask = *mask;
    darwin_block(signal_wait, &thread, sizeof(thread));
    darwin_signals_deliver();
    errno = EINTR;
    return -1;
}
DARWIN_SHIM(sigsuspend)

int shim_pause(void) {
    sigset_t mask = darwin_thread_current()->mask;
    return shim_sigsuspend(&mask);
}
DARWIN_SHIM(pause)

// MARK: - XSI and BSD compatibility

static int signal_mask_one(int how, int signal, sigset_t *old) {
    if (signal <= 0 || signal >= NSIG) {
        errno = EINVAL;
        return -1;
    }
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, signal);
    return shim_sigprocmask(how, &set, old);
}

int shim_sighold(int signal) {
    return signal_mask_one(SIG_BLOCK, signal, nullptr);
}
DARWIN_SHIM(sighold)

int shim_sigrelse(int signal) {
    return signal_mask_one(SIG_UNBLOCK, signal, nullptr);
}
DARWIN_SHIM(sigrelse)

int shim_sigignore(int signal) {
    struct sigaction action = {.sa_handler = SIG_IGN};
    return shim_sigaction(signal, &action, nullptr);
}
DARWIN_SHIM(sigignore)

void (*shim_sigset(int signal, void (*handler)(int)))(int) {
    sigset_t previous;
    struct sigaction old;
    if (handler == SIG_HOLD) {
        if (signal_mask_one(SIG_BLOCK, signal, &previous) != 0 || shim_sigaction(signal, nullptr, &old) != 0) {
            return SIG_ERR;
        }
    } else {
        struct sigaction action = {.sa_handler = handler};
        if (shim_sigaction(signal, &action, &old) != 0 || signal_mask_one(SIG_UNBLOCK, signal, &previous) != 0) {
            return SIG_ERR;
        }
    }
    return sigismember(&previous, signal) ? SIG_HOLD : old.sa_handler;
}
DARWIN_SHIM(sigset)

int shim_sigpause(int signal) {
    if (signal <= 0 || signal >= NSIG) {
        errno = EINVAL;
        return -1;
    }
    sigset_t mask = darwin_thread_current()->mask;
    sigdelset(&mask, signal);
    return shim_sigsuspend(&mask);
}
DARWIN_SHIM(sigpause)

int shim_sigvec(int signal, struct sigvec *vector, struct sigvec *old) {
    struct sigaction action;
    struct sigaction previous;
    if (vector != nullptr) {
        action = (struct sigaction){
            .sa_handler = vector->sv_handler,
            .sa_mask = (sigset_t)vector->sv_mask,
            .sa_flags = vector->sv_flags ^ SV_INTERRUPT,
        };
    }
    if (shim_sigaction(signal, vector == nullptr ? nullptr : &action, &previous) != 0) {
        return -1;
    }
    if (old != nullptr) {
        *old = (struct sigvec){
            .sv_handler = previous.sa_handler,
            .sv_mask = (int)previous.sa_mask,
            .sv_flags = previous.sa_flags ^ SV_INTERRUPT,
        };
    }
    return 0;
}
DARWIN_SHIM(sigvec)

void shim_psignal(int signal, const char *message) {
    const char *name = signal > 0 && signal < NSIG ? sys_siglist[signal] : "Unknown signal";
    char line[512];
    int length = message != nullptr && *message != '\0' ? snprintf(line, sizeof(line), "%s: %s\n", message, name)
                                                         : snprintf(line, sizeof(line), "%s\n", name);
    (void)darwin_fd_write(STDERR_FILENO, line, (size_t)length < sizeof(line) ? (size_t)length : sizeof(line) - 1);
}
DARWIN_SHIM(psignal)

typedef struct {
    darwin_thread *thread;
    uint64_t set;
} sigwait_request;

static bool sigwait_ready(void *argument) {
    sigwait_request *request = argument;
    darwin_thread *thread = request->thread;
    struct pollfd descriptor = {.fd = thread->wake[0], .events = POLLIN};
    for (;;) {
        uint64_t pending = atomic_load_explicit(&thread->pending, memory_order_acquire) |
                           atomic_load_explicit(&thread->process->pending, memory_order_acquire);
        if ((pending & request->set) != 0 || darwin_signal_interrupts(thread)) {
            return true;
        }
        (void)poll(&descriptor, 1, -1);
        char drain[64];
        while (read(thread->wake[0], drain, sizeof(drain)) > 0) {
        }
    }
}

int shim_sigwait(const sigset_t *set, int *signal_out) {
    darwin_thread *thread = darwin_thread_current();
    sigwait_request request = {.thread = thread, .set = (uint64_t)*set << 1};
    for (;;) {
        uint64_t pending = atomic_load_explicit(&thread->pending, memory_order_acquire) |
                           atomic_load_explicit(&thread->process->pending, memory_order_acquire);
        uint64_t ready = pending & request.set;
        if (ready != 0) {
            int signal = __builtin_ctzll(ready);
            if (claim(thread, signal)) {
                *signal_out = signal;
                return 0;
            }
            continue;
        }
        darwin_block(sigwait_ready, &request, sizeof(request));
        darwin_signals_deliver();
    }
}
DARWIN_SHIM(sigwait)

typedef struct {
    darwin_thread *thread;
    uint64_t deadline;
} sleep_request;

static bool sleep_wait(void *argument) {
    sleep_request *request = argument;
    struct pollfd descriptor = {.fd = request->thread->wake[0], .events = POLLIN};
    for (;;) {
        uint64_t now = darwin_monotonic_ns();
        if (now >= request->deadline) {
            return true;
        }
        if (darwin_signal_interrupts(request->thread)) {
            return false;
        }
        uint64_t remaining = (request->deadline - now + 999999) / 1000000;
        (void)poll(&descriptor, 1, remaining > INT32_MAX ? INT32_MAX : (int)remaining);
        char drain[64];
        while (read(request->thread->wake[0], drain, sizeof(drain)) > 0) {
        }
    }
}

int shim_nanosleep(const struct timespec *duration, struct timespec *remaining) {
    if (duration->tv_nsec < 0 || duration->tv_nsec >= 1000000000 || duration->tv_sec < 0) {
        errno = EINVAL;
        return -1;
    }
    sleep_request request = {
        .thread = darwin_thread_current(),
        .deadline = darwin_monotonic_ns() + (uint64_t)duration->tv_sec * 1000000000 + (uint64_t)duration->tv_nsec,
    };
    if (darwin_block(sleep_wait, &request, sizeof(request))) {
        return 0;
    }
    if (remaining != nullptr) {
        uint64_t now = darwin_monotonic_ns();
        uint64_t left = request.deadline > now ? request.deadline - now : 0;
        remaining->tv_sec = (time_t)(left / 1000000000);
        remaining->tv_nsec = (long)(left % 1000000000);
    }
    darwin_signals_deliver();
    errno = EINTR;
    return -1;
}
DARWIN_SHIM(nanosleep)

unsigned int shim_sleep(unsigned int seconds) {
    struct timespec duration = {.tv_sec = seconds}, remaining = {0};
    return shim_nanosleep(&duration, &remaining) == 0 ? 0 : (unsigned int)remaining.tv_sec;
}
DARWIN_SHIM(sleep)

int shim_usleep(useconds_t microseconds) {
    struct timespec duration = {.tv_sec = microseconds / 1000000, .tv_nsec = (long)(microseconds % 1000000) * 1000};
    return shim_nanosleep(&duration, nullptr);
}
DARWIN_SHIM(usleep)

// MARK: - setjmp

enum : size_t {
    JMP_SP_OFFSET = 96,
    JMP_MASK_OFFSET = 168,
    JMP_SAVED_OFFSET = 172,
};

int darwin_jmp_save(void *env, int save) {
    uint8_t *buffer = env;
    uint32_t mask = (uint32_t)darwin_thread_current()->mask;
    memcpy(buffer + JMP_MASK_OFFSET, &mask, sizeof(mask));
    uint32_t saved = save != 0;
    memcpy(buffer + JMP_SAVED_OFFSET, &saved, sizeof(saved));
    return 0;
}

void darwin_jmp_restore(void *env) {
    uint8_t *buffer = env;
    uintptr_t sp;
    memcpy(&sp, buffer + JMP_SP_OFFSET, sizeof(sp));
    darwin_cleanup_leave(darwin_thread_current(), sp);
    uint32_t saved;
    memcpy(&saved, buffer + JMP_SAVED_OFFSET, sizeof(saved));
    if (saved != 0) {
        uint32_t mask;
        memcpy(&mask, buffer + JMP_MASK_OFFSET, sizeof(mask));
        darwin_thread_current()->mask = (sigset_t)mask;
        darwin_signals_deliver();
    }
}
