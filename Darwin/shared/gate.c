#include "shared/gate.h"

#include "shared/allocation.h"
#include "shared/lock.h"
#include "shared/log.h"

#include <mach/thread_switch.h>
#include <os/lock.h>
#include <pthread.h>
#include <time.h>

extern int __pthread_kill(mach_port_t thread, int signal);
extern int __pthread_sigmask(int how, const sigset_t *set, sigset_t *old);

extern const char gate_wait_begin[], gate_wait_end[], gate_wait_interrupted[], gate_wait_closed[];

void gate_park(darwin_gate *gate);
void gate_test_cancel(darwin_gate *gate);
bool gate_finish(darwin_gate *gate, intptr_t result);

uintptr_t darwin_gate_key;
DARWIN_UNGATED(darwin_gate_key)
darwin_gate_hooks darwin_hooks;
bool (*darwin_signal_interrupts)(int number);

static os_unfair_lock gates_lock = OS_UNFAIR_LOCK_INIT;
static darwin_gate *gates;
// Those that stand at a closed gate wait for this.
static darwin_condition opened;

static const sigset_t all_signals = ~(sigset_t)0;

enum : size_t { GATE_ENTRY_INDEX = GATE_FUNCTION / sizeof(uintptr_t) };

// For a thread inside. The one that closes the gates holds the lock until it opens them, so that no thread is suspended
// when the lock wakes it.
static void lock_gates(void) {
    darwin_gate *gate = darwin_gate_current();
    gate->resting = true;
    os_unfair_lock_lock(&gates_lock);
    gate->resting = false;
}

void darwin_gate_init(uintptr_t key, const darwin_gate_hooks *hooks) {
    darwin_hooks = *hooks;
    darwin_gate_key = key;
}
DARWIN_UNGATED(darwin_gate_init)

// For what the thread calls while it has no gate of its own. All signals are blocked.
static void stand_in(darwin_gate *gate) {
    ((darwin_gate **)darwin_thread_storage())[darwin_gate_key] = gate;
}

darwin_gate *gate_create(void) {
    sigset_t previous;
    __pthread_sigmask(SIG_SETMASK, &all_signals, &previous);
    int saved = errno;
    darwin_gate substitute = {.host_bypass = 1};
    stand_in(&substitute);
    darwin_gate *gate = process_calloc(1, sizeof(*gate));
    if (!gate) {
        __builtin_trap();
    }
    gate->port = mach_thread_self();
    mach_port_deallocate(mach_task_self(), gate->port);
    // It may have been before the gate was there.
    gate->canceled = true;
    gate->host_bypass = 1;
    os_unfair_lock_lock(&gates_lock);
    gate->next = gates;
    gates = gate;
    os_unfair_lock_unlock(&gates_lock);
    darwin_hooks.store(gate);
    gate->host_bypass = 0;
    errno = saved;
    __pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    return gate;
}

void darwin_gate_destroy(darwin_gate *gate) {
    sigset_t previous;
    __pthread_sigmask(SIG_SETMASK, &all_signals, &previous);
    darwin_gate substitute = {.host_bypass = 1};
    stand_in(&substitute);
    os_unfair_lock_lock(&gates_lock);
    for (darwin_gate **link = &gates; *link; link = &(*link)->next) {
        if (*link == gate) {
            *link = gate->next;
            break;
        }
    }
    os_unfair_lock_unlock(&gates_lock);
    if (gate->reply) {
        mach_port_mod_refs(mach_task_self(), gate->reply, MACH_PORT_RIGHT_RECEIVE, -1);
    }
    process_free(gate->state);
    process_free(gate);
    stand_in(nullptr);
    __pthread_sigmask(SIG_SETMASK, &previous, nullptr);
}
DARWIN_UNGATED(darwin_gate_destroy)

uint32_t darwin_host_bypass_enter(void) {
    darwin_gate *gate = darwin_gate_current() ?: (darwin_gate_key ? gate_create() : nullptr);
    if (!gate) {
        return 0;
    }
    uint32_t previous = gate->host_bypass;
    gate->host_bypass = previous + 1;
    return previous;
}
DARWIN_UNGATED(darwin_host_bypass_enter)

void darwin_host_bypass_leave(uint32_t previous) {
    darwin_gate *gate = darwin_gate_current();
    if (gate) {
        gate->host_bypass = previous;
    }
}
DARWIN_UNGATED(darwin_host_bypass_leave)

uint32_t darwin_host_bypass_suspend(void) {
    darwin_gate *gate = darwin_gate_current();
    if (!gate) {
        return 0;
    }
    uint32_t previous = gate->host_bypass;
    gate->host_bypass = 0;
    return previous;
}
DARWIN_UNGATED(darwin_host_bypass_suspend)

void gate_test_cancel(darwin_gate *gate) {
    gate->canceled = false;
    bool disabled = darwin_hooks.cancel();
    gate->cancel_disabled = disabled;
    if (disabled || gate->canceling) {
        gate->canceled = true;
    }
}

// Leaves the kernel layer with the signals pending, which are blocked. Returns what the thread blocks then.
static sigset_t release(darwin_gate *gate) {
    int number = gate->number;
    sigset_t faults = gate->faults;
    // The wait did not end because of a signal that it blocked.
    gate->masked = gate->masked && number && !(gate->waiting & sigmask(number));
    gate->faults = 0;
    gate->suspect = gate->returns = 0;
    gate->signaled = gate->kicked = false;
    gate->cancelable = false;
    gate->inside = false;
    if (number) {
        __pthread_kill(gate->port, number);
    }
    for (int fault = 1; faults >> (fault - 1); ++fault) {
        if (faults & sigmask(fault)) {
            __pthread_kill(gate->port, fault);
        }
    }
    return gate->masked ? gate->waiting : gate->mask;
}

static void deliver(darwin_gate *gate) {
    __pthread_sigmask(SIG_SETMASK, &all_signals, nullptr);
    sigset_t mask = gate->mask, next = release(gate);
    __pthread_sigmask(SIG_SETMASK, &next, nullptr);
    // The program can have ignored it since.
    gate->number = 0;
    if (gate->masked) {
        gate->masked = false;
        __pthread_sigmask(SIG_SETMASK, &mask, nullptr);
    }
}

bool darwin_gate_return(ucontext_t *context, int error) {
    darwin_gate *gate = darwin_gate_current();
    bool restarts = error == EINTR && gate->restarts && !gate->kicked;
    if (gate->signaled) {
        restarts = restarts && !(gate->number && darwin_signal_interrupts(gate->number));
        context->uc_sigmask = release(gate);
    } else {
        gate->masked = false;
        gate->kicked = false;
        gate->cancelable = false;
        gate->inside = false;
    }
    // The next call does what follows.
    return restarts;
}

void darwin_gate_follow_up(void) {
    darwin_gate *gate = darwin_gate_current();
    if (darwin_hooks.follow_up && gate) {
        gate->follows = true;
    }
}

void darwin_gate_mask(int how, const sigset_t *set, sigset_t *old) {
    const sigset_t asynchronous = ~DARWIN_SYNCHRONOUS;
    darwin_gate *gate = darwin_gate_current();
    sigset_t previous;
    __pthread_sigmask(SIG_SETMASK, &asynchronous, &previous);
    bool signaled = gate && gate->signaled;
    if (signaled) {
        previous = gate->mask;
    }
    sigset_t next = !set ? previous : how == SIG_BLOCK ? previous | *set : how == SIG_UNBLOCK ? previous & ~*set : *set;
    if (signaled) {
        gate->mask = next;
    } else {
        __pthread_sigmask(SIG_SETMASK, &next, nullptr);
    }
    if (old) {
        *old = previous;
    }
}
DARWIN_ENTRY(darwin_gate_mask)

void darwin_gate_repost(void) {
    const darwin_gate *gate = darwin_gate_current();
    if (gate->number) {
        __pthread_kill(gate->port, gate->number);
    }
}

// Returns whether the call starts over.
bool gate_finish(darwin_gate *gate, intptr_t result) {
    int saved = errno;
    bool interrupted = (int)result == -1 && saved == EINTR, restarts = interrupted && gate->restarts;
    bool kicked = gate->kicked, cancels = kicked && interrupted && gate->cancelable;
    gate->cancelable = false;
    gate->kicked = false;
    if (!gate->signaled) {
#ifdef DARWIN_WORKER
        // It was the host that interrupted the call.
        restarts |= interrupted && kicked;
#else
        restarts = interrupted && kicked;
#endif
        gate->masked = false;
        gate->inside = false;
    }
    // A signal can have come right before that.
    if (gate->signaled) {
        restarts = restarts && !(gate->number && darwin_signal_interrupts(gate->number));
        deliver(gate);
    }
    if (cancels) {
        gate_test_cancel(gate);
    }
    if (gate->follows) {
        gate->follows = false;
        DARWIN_HOST_BYPASS;
        darwin_hooks.follow_up();
    }
    errno = saved;
    return restarts;
}

void darwin_gate_enter(void) {
    darwin_gate *gate = darwin_gate_current() ?: gate_create();
    if (gate->inside) {
        __builtin_trap();
    }
    gate->inside = true;
    gate->frame[GATE_ENTRY_INDEX] = (uintptr_t)__builtin_return_address(0);
    gate->restarts = gate->cancelable = false;
    atomic_signal_fence(memory_order_seq_cst);
    if (gate->closed) {
        gate_park(gate);
    }
}
DARWIN_UNGATED(darwin_gate_enter)

void darwin_gate_leave(void) {
    darwin_gate *gate = darwin_gate_current();
    gate_finish(gate, 0);
}
DARWIN_UNGATED(darwin_gate_leave)

void darwin_gate_defer(int number, const siginfo_t *info, ucontext_t *context) {
    darwin_gate *gate = darwin_gate_current();
    if (DARWIN_SYNCHRONOUS & sigmask(number)) {
        gate->faults |= sigmask(number);
    } else if (gate->number) {
        __pthread_kill(gate->port, number);
    } else {
        gate->number = number;
        gate->info = *info;
    }
    if (!gate->signaled) {
        gate->mask = context->uc_sigmask;
        gate->signaled = true;
    }
    context->uc_sigmask |= ~DARWIN_SYNCHRONOUS;
    _STRUCT_ARM_THREAD_STATE64 *state = &context->uc_mcontext->__ss;
    uintptr_t pc = (uintptr_t)arm_thread_state64_get_pc(*state);
    if (pc >= (uintptr_t)gate_wait_begin && pc < (uintptr_t)gate_wait_end) {
        arm_thread_state64_set_pc_fptr(*state, (void *)gate_wait_interrupted);
    }
}

void darwin_gate_recall(int number, siginfo_t *info) {
    darwin_gate *gate = darwin_gate_current();
    if (!gate || gate->number != number || gate->signaled) {
        return;
    }
    *info = gate->info;
    gate->number = 0;
}

sigset_t darwin_gate_catch(ucontext_t *context) {
    darwin_gate *gate = darwin_gate_current();
    sigset_t blocked = context->uc_sigmask;
    if (gate && gate->masked) {
        gate->masked = false;
        context->uc_sigmask = gate->mask;
    }
    return blocked;
}

bool darwin_gate_doubts(ucontext_t *context) {
    // Only a fault keeps coming back at once when the thread continues.
    enum { FAULT_RETURNS = 8 };

    darwin_gate *gate = darwin_gate_current();
    uintptr_t instruction = (uintptr_t)arm_thread_state64_get_pc(context->uc_mcontext->__ss);
    if (gate->suspect != instruction) {
        gate->suspect = instruction;
        gate->returns = 0;
        gate->earlier = gate->faults;
    }
    if (++gate->returns <= FAULT_RETURNS) {
        return true;
    }
    gate->suspect = 0;
    gate->faults = gate->earlier;
    if (gate->signaled && !gate->number && !gate->faults) {
        gate->signaled = false;
        context->uc_sigmask = gate->mask;
    }
    return false;
}

void darwin_gate_abandon(void) {
    darwin_gate *gate = darwin_gate_current();
    if (gate) {
        gate->inside = gate->restarts = gate->cancelable = false;
        gate->canceled = gate->canceling = gate->cancel_disabled = gate->cancel_pending = false;
        gate->signaled = gate->kicked = gate->masked = gate->follows = false;
        gate->number = gate->reporting = 0;
        gate->faults = gate->mask = gate->waiting = gate->earlier = 0;
        gate->suspect = gate->returns = 0;
        gate->host_bypass = 0;
    }
}
DARWIN_UNGATED(darwin_gate_abandon)

void darwin_gate_report(int number) {
    const sigset_t faults = DARWIN_SYNCHRONOUS;
    (darwin_gate_current() ?: gate_create())->reporting = number;
    __pthread_sigmask(SIG_UNBLOCK, &faults, nullptr);
}
DARWIN_UNGATED(darwin_gate_report)

void darwin_gate_report_end(void) {
    darwin_gate_current()->reporting = 0;
}
DARWIN_UNGATED(darwin_gate_report_end)

static bool pc_of(mach_port_t thread, arm_thread_state64_t *state, uintptr_t *pc) {
    mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(thread, ARM_THREAD_STATE64, (thread_state_t)state, &count) != KERN_SUCCESS) {
        return false;
    }
    *pc = (uintptr_t)arm_thread_state64_get_pc(*state);
    return true;
}

// The thread is suspended.
static void end_wait(mach_port_t thread) {
    arm_thread_state64_t state;
    uintptr_t pc = 0;
    // In the kernel, it stands after the instruction, or before it once the system call is to be made again.
    if (pc_of(thread, &state, &pc) && pc == (uintptr_t)gate_wait_end &&
        (thread_abort_safely(thread) != KERN_SUCCESS || !pc_of(thread, &state, &pc))) {
        pc = 0;
    }
    if (pc >= (uintptr_t)gate_wait_begin && pc < (uintptr_t)gate_wait_end) {
        arm_thread_state64_set_pc_fptr(state, (void *)gate_wait_interrupted);
        thread_set_state(thread, ARM_THREAD_STATE64, (thread_state_t)&state, ARM_THREAD_STATE64_COUNT);
    }
}

// Suspends the thread before it looks, so that either sees what the other did.
void darwin_gate_cancel(mach_port_t thread, darwin_cancel_stage stage) {
    lock_gates();
    for (darwin_gate *gate = gates; gate; gate = gate->next) {
        if (gate->port == thread) {
            const bool other = gate != darwin_gate_current();
            gate->canceled = true;
            gate->canceling = stage == DARWIN_CANCEL_BEGINS;
            if (stage == DARWIN_CANCEL_SUCCEEDED) {
                gate->cancel_pending = true;
            }
            if (other && thread_suspend(thread) != KERN_SUCCESS) {
                break;
            }
            if (gate->inside && gate->cancelable && !gate->cancel_disabled) {
                gate->kicked = stage != DARWIN_CANCEL_FAILED;
                if (other && stage == DARWIN_CANCEL_SUCCEEDED) {
                    end_wait(thread);
                }
            }
            if (other) {
                thread_resume(thread);
            }
            break;
        }
    }
    os_unfair_lock_unlock(&gates_lock);
}
DARWIN_ENTRY(darwin_gate_cancel)

// MARK: - Closing

void darwin_gate_rest(void) {
    darwin_gate *gate = darwin_gate_current();
    atomic_signal_fence(memory_order_seq_cst);
    gate->resting = true;
}

// The one who closes a gate suspends its thread before it looks, so that either sees what the other did.
static void resume(darwin_gate *gate) {
    int saved = errno;
    do {
        gate->resting = true;
        for (;;) {
            uint32_t sequence = opened.sequence;
            if (!gate->closed) {
                break;
            }
            __ulock_wait(DARWIN_ULOCK_WAIT, &opened.sequence, sequence, 0);
        }
        gate->resting = false;
        atomic_signal_fence(memory_order_seq_cst);
    } while (gate->closed);
    errno = saved;
}

void darwin_gate_resume(void) {
    resume(darwin_gate_current());
}

void gate_park(darwin_gate *gate) {
    resume(gate);
}

void darwin_gate_serve(void) {
    (darwin_gate_current() ?: gate_create())->serves = true;
}
DARWIN_UNGATED(darwin_gate_serve)

// The last destructors of a thread can make a gate that stays behind.
static bool ended(kern_return_t result) {
    return result == KERN_TERMINATED || result == KERN_INVALID_ARGUMENT || result == MACH_SEND_INVALID_DEST;
}

static bool hold(darwin_gate *gate, bool suspend, uint64_t *report_at) {
    arm_thread_state64_t state;
    mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
    kern_return_t result = thread_suspend(gate->port);
    if (result == KERN_SUCCESS) {
        // One that is about to end does not stop.
        result = thread_get_state(gate->port, ARM_THREAD_STATE64, (thread_state_t)&state, &count);
    }
    if (ended(result)) {
        return true;
    }
    if (result != KERN_SUCCESS) {
        __builtin_trap();
    }
    uintptr_t pc = (uintptr_t)arm_thread_state64_get_pc(state);
    uintptr_t entry = gate->frame[GATE_ENTRY_INDEX] & ~(uintptr_t)GATE_SIGNED_INT32;
    bool stops =
        !gate->inside || gate->resting || (pc >= (uintptr_t)gate_wait_begin && pc <= (uintptr_t)gate_wait_closed);
    gate->suspended = stops && suspend;
    if (!gate->suspended) {
        thread_resume(gate->port);
    }
    if (!stops && *report_at && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= *report_at) {
        *report_at = 0;
        int saved = errno;
        darwin_log("darwin: still waiting for gate %p after 5 seconds (thread %#x, entry %p, PC %p)\n", (void *)gate,
                   gate->port, (void *)entry, (void *)pc);
        errno = saved;
    }
    return stops;
}

static bool hold_others(const darwin_gate *self, bool suspend, bool serving, uint64_t *report_at) {
    bool all = true;
    for (darwin_gate *gate = gates; gate; gate = gate->next) {
        if (gate != self && !gate->held && gate->serves == serving) {
            gate->closed = true;
            gate->held = hold(gate, suspend && !serving, report_at);
            all &= gate->held;
        }
    }
    return all;
}

void darwin_gates_close(bool suspend) {
    enum { SPINS = 64 };

    const darwin_gate *self = darwin_gate_current();
    lock_gates();
    uint64_t report_at = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 5 * NSEC_PER_SEC;
    // Those that serve have to until all others stopped.
    for (unsigned tries = 0;
         !hold_others(self, suspend, false, &report_at) || !hold_others(self, suspend, true, &report_at); ++tries) {
        if (tries < SPINS) {
            darwin_yield();
        } else {
            thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1);
        }
    }
}

void darwin_gates_open(void) {
    for (darwin_gate *gate = gates; gate; gate = gate->next) {
        gate->closed = gate->held = false;
        if (gate->suspended) {
            gate->suspended = false;
            thread_resume(gate->port);
        }
    }
    darwin_condition_broadcast(&opened);
    os_unfair_lock_unlock(&gates_lock);
}

void darwin_gates_forked(void) {
    gates_lock = OS_UNFAIR_LOCK_INIT;
    darwin_gate *gate = darwin_gate_current();
    gates = gate;
    gate->next = nullptr;
    gate->port = mach_thread_self();
    mach_port_deallocate(mach_task_self(), gate->port);
    gate->reply = MACH_PORT_NULL;
    gate->canceling = false;
}
DARWIN_UNGATED(darwin_gates_forked)
