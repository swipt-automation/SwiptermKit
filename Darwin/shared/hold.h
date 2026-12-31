#pragma once

#include <os/lock.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/ucontext.h>

// A handler of the program for a signal can need any lock, slot or record of the runtime that the thread it interrupts
// uses. It waits until its thread holds none of them.
void darwin_hold(void);
void darwin_unhold(void);

// Without it, nothing waits.
int darwin_hold_init(void);
uint32_t darwin_hold_depth(void);
// Lets handlers run although the thread holds something, for one of a fault, which cannot wait. It may not return.
// Changes `mask` when a signal waits.
uint32_t darwin_hold_suspend(sigset_t *mask);
void darwin_hold_restore(uint32_t depth);
// Adopts the holds of the thread that forked. `depth` is what they were before the locks that the child made anew.
void darwin_hold_forked(uint32_t depth);
// Puts a signal off when the thread holds something. It stays pending in the kernel, which blocks all others that can
// wait as well.
bool darwin_hold_defer(int number, const siginfo_t *info, ucontext_t *context);
// Fills in the description of a signal that was put off.
void darwin_hold_recall(int number, siginfo_t *info);
// The mask that comes back with the last hold, or null when no signal waits.
sigset_t *darwin_hold_mask(void);
// Leaves the signal that waits to the caller, who has to restore the mask that this returns.
bool darwin_hold_take(sigset_t *mask);

static inline void darwin_mutex_lock(pthread_mutex_t *mutex) {
    darwin_hold();
    pthread_mutex_lock(mutex);
}

static inline bool darwin_mutex_trylock(pthread_mutex_t *mutex) {
    darwin_hold();
    if (pthread_mutex_trylock(mutex) == 0) {
        return true;
    }
    darwin_unhold();
    return false;
}

static inline void darwin_mutex_unlock(pthread_mutex_t *mutex) {
    pthread_mutex_unlock(mutex);
    darwin_unhold();
}

static inline void darwin_unfair_lock(os_unfair_lock_t lock) {
    darwin_hold();
    os_unfair_lock_lock(lock);
}

static inline bool darwin_unfair_trylock(os_unfair_lock_t lock) {
    darwin_hold();
    if (os_unfair_lock_trylock(lock)) {
        return true;
    }
    darwin_unhold();
    return false;
}

static inline void darwin_unfair_unlock(os_unfair_lock_t lock) {
    os_unfair_lock_unlock(lock);
    darwin_unhold();
}

static inline bool darwin_flag_trylock(_Atomic bool *busy) {
    darwin_hold();
    if (!atomic_exchange_explicit(busy, true, memory_order_acquire)) {
        return true;
    }
    darwin_unhold();
    return false;
}

static inline void darwin_flag_unlock(_Atomic bool *busy) {
    atomic_store_explicit(busy, false, memory_order_release);
    darwin_unhold();
}

static inline void darwin_once(pthread_once_t *once, void (*initialize)(void)) {
    darwin_hold();
    pthread_once(once, initialize);
    darwin_unhold();
}
