#include "shared/hold.h"

#include <errno.h>
#include <stdlib.h>

extern int __pthread_kill(mach_port_t thread, int signal);

typedef struct {
    volatile uint32_t depth;
    volatile bool waiting;
    // What the thread blocks once no signal waits.
    sigset_t mask;
    int number;
    siginfo_t info;
} hold_state;

// A handler cannot use thread-local variables, which may need malloc(3).
static pthread_key_t state_key;

static hold_state *current(void) {
    return state_key ? pthread_getspecific(state_key) : nullptr;
}

static hold_state *create(void) {
    hold_state *state = calloc(1, sizeof(*state));
    // A handler may have created it meanwhile.
    hold_state *existing = current();
    if (existing) {
        free(state);
        return existing;
    }
    if (state) {
        pthread_setspecific(state_key, state);
    }
    return state;
}

int darwin_hold_init(void) {
    return pthread_key_create(&state_key, free);
}

void darwin_hold(void) {
    if (!state_key) {
        return;
    }
    hold_state *state = pthread_getspecific(state_key) ?: create();
    if (state) {
        ++state->depth;
    }
}

static void resume(hold_state *state) {
    sigset_t mask = state->mask;
    state->waiting = false;
    (pthread_sigmask)(SIG_SETMASK, &mask, nullptr);
    // The program can have ignored it since.
    state->number = 0;
}

void darwin_unhold(void) {
    hold_state *state = current();
    if (state && --state->depth == 0 && state->waiting) {
        resume(state);
    }
}

uint32_t darwin_hold_depth(void) {
    const hold_state *state = current();
    return state ? state->depth : 0;
}

uint32_t darwin_hold_suspend(sigset_t *mask) {
    uint32_t depth = darwin_hold_depth();
    darwin_hold_take(mask);
    darwin_hold_restore(0);
    return depth;
}

void darwin_hold_restore(uint32_t depth) {
    hold_state *state = current();
    if (state) {
        state->depth = depth;
    }
}

void darwin_hold_forked(uint32_t depth) {
    hold_state *state = current();
    if (state) {
        state->number = 0;
        state->depth = depth;
        if (!depth && state->waiting) {
            resume(state);
        }
    }
}

bool darwin_hold_defer(int number, const siginfo_t *info, ucontext_t *context) {
    static const sigset_t synchronous =
        sigmask(SIGSEGV) | sigmask(SIGBUS) | sigmask(SIGILL) | sigmask(SIGFPE) | sigmask(SIGTRAP) | sigmask(SIGSYS);

    hold_state *state = current();
    if (!state || !state->depth || (synchronous & sigmask(number))) {
        return false;
    }
    int saved = errno;
    sigset_t blocked = context->uc_sigmask | ~synchronous;
    (pthread_sigmask)(SIG_SETMASK, &blocked, nullptr);
    if (!state->waiting) {
        state->mask = context->uc_sigmask;
        state->waiting = true;
    }
    state->number = number;
    state->info = *info;
    context->uc_sigmask = blocked;
    __pthread_kill(pthread_mach_thread_np(pthread_self()), number);
    errno = saved;
    return true;
}

void darwin_hold_recall(int number, siginfo_t *info) {
    hold_state *state = current();
    if (state && state->number == number) {
        *info = state->info;
        state->number = 0;
    }
}

sigset_t *darwin_hold_mask(void) {
    hold_state *state = current();
    return state && state->waiting ? &state->mask : nullptr;
}

bool darwin_hold_take(sigset_t *mask) {
    hold_state *state = current();
    if (!state || !state->waiting) {
        return false;
    }
    *mask = state->mask;
    state->waiting = false;
    return true;
}
