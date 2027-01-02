#include "worker/threads.h"

#include "shared/allocation.h"
#include "shared/gate.h"
#include "shared/lock.h"
#include "worker/arena.h"
#include "worker/control.h"
#include "worker/shim.h"

#include <errno.h>
#include <mach/thread_switch.h>
#include <sched.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <time.h>
#include <unistd.h>

extern uint64_t __thread_selfid(void);

enum : size_t {
    // __TSD_THREAD_SELF and __TSD_ERRNO of libsyscall/os/tsd.h in xnu, where __error and cerror find the address of
    // errno.
    SELF_SLOT = 0,
    ERRNO_SLOT = 1,
};

_Atomic bool worker_tainted;
DARWIN_UNGATED(worker_tainted)
pthread_key_t threads_native_keys[THREAD_KEYS];
DARWIN_UNGATED(threads_native_keys)
qos_class_t threads_qos_clamp;
DARWIN_UNGATED(threads_qos_clamp)

static threads_state *state(void) {
    return &worker_control->threads;
}

// MARK: - Threads from before a fork

pthread_t thread_native(pthread_t thread) {
    const guest_thread *leader = state()->leader;
    return thread && leader && leader->ancestor == thread ? leader->pthread : thread;
}
DARWIN_ENTRY(thread_native)

void threads_forget_ancestor(pthread_t thread) {
    guest_thread *leader = state()->leader;
    if (leader && leader->ancestor == thread) {
        leader->ancestor = nullptr;
    }
}
DARWIN_ENTRY(threads_forget_ancestor)

// MARK: - Lists

void threads_link(guest_thread *thread, bool started) {
    threads_state *threads = state();
    threads_forget_ancestor(thread->pthread);
    os_unfair_lock_lock(&threads->lock);
    if (started) {
        --threads->starting;
    }
    thread->next = threads->first;
    threads->first = thread;
    os_unfair_lock_unlock(&threads->lock);
}
DARWIN_ENTRY(threads_link)

mach_port_t threads_find(uint64_t id) {
    mach_port_t port = MACH_PORT_NULL;
    os_unfair_lock_lock(&state()->lock);
    for (const guest_thread *thread = state()->first; thread && !port; thread = thread->next) {
        if (thread->id == id && !thread->exiting) {
            port = thread->port;
        }
    }
    os_unfair_lock_unlock(&state()->lock);
    return port;
}
DARWIN_ENTRY(threads_find)

void threads_expect(int count) {
    os_unfair_lock_lock(&state()->lock);
    state()->starting += (unsigned)count;
    os_unfair_lock_unlock(&state()->lock);
}
DARWIN_ENTRY(threads_expect)

bool threads_unlink(guest_thread *thread) {
    threads_state *threads = state();
    os_unfair_lock_lock(&threads->lock);
    size_t remaining = threads->starting;
    guest_thread **link = &threads->first;
    while (*link) {
        if (*link == thread && thread->foreign) {
            *link = thread->next;
            continue;
        }
        remaining += *link != thread && !(*link)->exiting && *link != threads->leader;
        link = &(*link)->next;
    }
    thread->exiting = true;
    bool last = threads->leader_exited && !remaining && thread != threads->leader;
    os_unfair_lock_unlock(&threads->lock);
    if (thread->foreign) {
        darwin_gate_current()->record = nullptr;
        process_free(thread);
    }
    return last;
}
DARWIN_ENTRY(threads_unlink)

bool threads_leader_exits(void) {
    const guest_thread *thread = thread_self();
    os_unfair_lock_lock(&state()->lock);
    size_t others = state()->starting;
    for (guest_thread *item = state()->first; item; item = item->next) {
        others += item != thread && !item->exiting;
    }
    state()->leader_exited = true;
    os_unfair_lock_unlock(&state()->lock);
    return !others;
}
DARWIN_ENTRY(threads_leader_exits)

void thread_adopt(guest_thread *thread) {
    darwin_gate *gate = darwin_gate_current() ?: gate_create();
    gate->record = thread;
    thread->storage = (void **)darwin_thread_storage();
    thread->pthread = thread->storage[SELF_SLOT];
    thread->port = gate->port;
    thread->id = __thread_selfid();
    if (!thread->foreign) {
        thread->storage[ERRNO_SLOT] = &thread->error;
    }
}
DARWIN_ENTRY(thread_adopt)

guest_thread *thread_current(void) {
    guest_thread *thread = thread_self();
    if (!thread) {
        // A thread of a host framework that runs a callback of the guest.
        thread = process_calloc(1, sizeof(*thread));
        thread->foreign = true;
        thread->mask = UINT32_MAX;
        thread_adopt(thread);
        threads_link(thread, false);
    }
    return thread;
}
DARWIN_ENTRY(thread_current)

guest_thread *thread_named(pthread_t pthread) {
    pthread = thread_native(pthread);
    os_unfair_lock_lock(&state()->lock);
    guest_thread *thread = state()->first;
    while (thread && thread->pthread != pthread) {
        thread = thread->next;
    }
    os_unfair_lock_unlock(&state()->lock);
    return thread && !thread->foreign ? thread : nullptr;
}
DARWIN_ENTRY(thread_named)

static bool gone(const guest_thread *thread) {
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    return thread_info(thread->port, THREAD_BASIC_INFO, (thread_info_t)&info, &count) != KERN_SUCCESS;
}

static void unmap_stacks(guest_thread *thread) {
    while (thread) {
        guest_thread *next = thread->next;
        arena_munmap(thread->mapping, thread->mapping_size);
        thread = next;
    }
}

void threads_reap(void) {
    threads_state *threads = state();
    guest_thread *ended = nullptr;
    os_unfair_lock_lock(&threads->lock);
    guest_thread **link = &threads->first;
    while (*link) {
        guest_thread *thread = *link;
        if (!thread->exiting || thread == threads->leader || !thread->mapping || !gone(thread)) {
            link = &thread->next;
            continue;
        }
        *link = thread->next;
        mach_port_deallocate(mach_task_self(), thread->port);
        thread->next = ended;
        ended = thread;
    }
    os_unfair_lock_unlock(&threads->lock);
    unmap_stacks(ended);
}
DARWIN_ENTRY(threads_reap)

typedef enum {
    THREADS_NONE,
    THREADS_EXITING,
    THREADS_ALIVE,
} threads_remaining;

static threads_remaining others(guest_thread **ended) {
    threads_state *threads = state();
    threads_remaining result = THREADS_NONE;
    *ended = nullptr;
    os_unfair_lock_lock(&threads->lock);
    if ((threads->leader && thread_self() != threads->leader) || threads->starting) {
        os_unfair_lock_unlock(&threads->lock);
        return THREADS_ALIVE;
    }
    guest_thread **link = &threads->first;
    while (*link) {
        guest_thread *thread = *link;
        if (thread == threads->leader || thread->foreign) {
            link = &thread->next;
            continue;
        }
        if (!thread->exiting) {
            result = THREADS_ALIVE;
            break;
        }
        if (!gone(thread)) {
            result = THREADS_EXITING;
            link = &thread->next;
            continue;
        }
        *link = thread->next;
        mach_port_deallocate(mach_task_self(), thread->port);
        if (thread->mapping) {
            thread->next = *ended;
            *ended = thread;
        }
    }
    os_unfair_lock_unlock(&threads->lock);
    return result;
}

bool threads_all_exited(void) {
    enum : uint64_t { SPINS = 64, PATIENCE = 3 * NSEC_PER_MSEC };

    uint64_t deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + PATIENCE;
    for (unsigned spins = 0;; ++spins) {
        guest_thread *ended;
        threads_remaining remaining = others(&ended);
        unmap_stacks(ended);
        if (remaining != THREADS_EXITING) {
            return remaining == THREADS_NONE;
        }
        if (spins < SPINS) {
            darwin_yield();
        } else if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < deadline) {
            thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1);
        } else {
            return false;
        }
    }
}
DARWIN_ENTRY(threads_all_exited)

// MARK: - Keys

static void clear_values(size_t key) {
    for (guest_thread *thread = state()->first; thread; thread = thread->next) {
        thread->values[key] = nullptr;
        if (threads_native_keys[key] && !thread->exiting) {
            thread->storage[threads_native_keys[key]] = nullptr;
        }
    }
}

bool thread_key_make(pthread_key_t *key) {
    threads_state *threads = state();
    os_unfair_lock_lock(&threads->lock);
    size_t index = THREAD_FIRST_KEY;
    while (index < THREAD_KEYS && threads->keys[index].used) {
        ++index;
    }
    if (index < THREAD_KEYS) {
        threads->keys[index] = (thread_key){.used = true};
        threads->key_count = MAX(threads->key_count, index + 1);
    }
    os_unfair_lock_unlock(&threads->lock);
    *key = index;
    return index < THREAD_KEYS;
}
DARWIN_ENTRY(thread_key_make)

int guest_key_delete(pthread_key_t key) {
    threads_state *threads = state();
    if (key >= THREAD_KEYS || !threads->keys[key].used) {
        return EINVAL;
    }
    os_unfair_lock_lock(&threads->lock);
    threads->keys[key] = (thread_key){};
    clear_values(key);
    os_unfair_lock_unlock(&threads->lock);
    return 0;
}
DARWIN_ENTRY(guest_key_delete)
WORKER_CALL_AS(pthread_key_delete, guest_key_delete)

void threads_clear_values(void) {
    os_unfair_lock_lock(&state()->lock);
    for (size_t key = THREAD_FIRST_KEY; key < state()->key_count; ++key) {
        clear_values(key);
    }
    os_unfair_lock_unlock(&state()->lock);
}
DARWIN_ENTRY(threads_clear_values)
