#pragma once

#include <os/lock.h>
#include <stdatomic.h>
#include <stdint.h>

// What the kernel layer uses in place of the locks of pthread. It leaves neither with a lock held, except for a fork.

// The operations of xnu-12377.1.9, bsd/sys/ulock.h.
extern int __ulock_wait(uint32_t operation, void *address, uint64_t value, uint32_t timeout);
extern int __ulock_wake(uint32_t operation, void *address, uint64_t value);
extern int swtch_pri(int priority);

static inline void darwin_yield(void) {
    swtch_pri(0);
}

enum : uint32_t {
    DARWIN_ULOCK_WAIT = 0x01000001,
    DARWIN_ULOCK_WAKE_ALL = 0x01000101,
};

typedef struct {
    _Atomic uint32_t sequence;
} darwin_condition;

// Returns at any time, with the lock held.
static inline void darwin_condition_wait(darwin_condition *condition, os_unfair_lock_t lock) {
    uint32_t sequence = condition->sequence;
    os_unfair_lock_unlock(lock);
    __ulock_wait(DARWIN_ULOCK_WAIT, &condition->sequence, sequence, 0);
    os_unfair_lock_lock(lock);
}

static inline void darwin_condition_broadcast(darwin_condition *condition) {
    ++condition->sequence;
    __ulock_wake(DARWIN_ULOCK_WAKE_ALL, &condition->sequence, 0);
}

typedef struct {
    os_unfair_lock lock;
    _Atomic bool done;
} darwin_once;

static inline void darwin_run_once(darwin_once *once, void (*initialize)(void)) {
    if (atomic_load_explicit(&once->done, memory_order_acquire)) {
        return;
    }
    os_unfair_lock_lock(&once->lock);
    if (!once->done) {
        initialize();
        atomic_store_explicit(&once->done, true, memory_order_release);
    }
    os_unfair_lock_unlock(&once->lock);
}

static inline bool darwin_flag_trylock(_Atomic bool *busy) {
    return !atomic_exchange_explicit(busy, true, memory_order_acquire);
}

static inline void darwin_flag_unlock(_Atomic bool *busy) {
    atomic_store_explicit(busy, false, memory_order_release);
}

// A thread that holds it shared may take it so again.
typedef struct {
    os_unfair_lock lock;
    darwin_condition changed;
    uint32_t readers;
    bool writer;
} darwin_shared_lock;

static inline void darwin_shared_lock_read(darwin_shared_lock *lock) {
    os_unfair_lock_lock(&lock->lock);
    while (lock->writer) {
        darwin_condition_wait(&lock->changed, &lock->lock);
    }
    ++lock->readers;
    os_unfair_lock_unlock(&lock->lock);
}

static inline void darwin_shared_lock_write(darwin_shared_lock *lock) {
    os_unfair_lock_lock(&lock->lock);
    while (lock->writer || lock->readers) {
        darwin_condition_wait(&lock->changed, &lock->lock);
    }
    lock->writer = true;
    os_unfair_lock_unlock(&lock->lock);
}

static inline void darwin_shared_lock_release(darwin_shared_lock *lock) {
    os_unfair_lock_lock(&lock->lock);
    if (lock->writer) {
        lock->writer = false;
    } else {
        --lock->readers;
    }
    if (!lock->readers) {
        darwin_condition_broadcast(&lock->changed);
    }
    os_unfair_lock_unlock(&lock->lock);
}
