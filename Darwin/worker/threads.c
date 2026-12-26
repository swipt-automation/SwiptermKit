#include "worker/threads.h"

#include "worker/control.h"
#include "worker/glue.h"
#include "worker/shim.h"
#include "worker/process.h"

#include <errno.h>
#include <pthread/qos.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <time.h>
#include <unistd.h>

enum : size_t {
    FIRST_KEY = 1,
    DEFAULT_STACK = 512 << 10,
};

static threads_state *state(void) {
    return &worker_control->threads;
}

// MARK: - Thread-specific data

// A runtime may locate its value in the native thread pointer's storage and then access it
// directly. Keep the native keys private to this worker, outside the guest's fork snapshot.
static pthread_key_t native_keys[THREAD_KEYS];

static void create_native_key(size_t key) {
    pthread_key_t native;
    if (pthread_key_create(&native, nullptr) == 0) {
        native_keys[key] = native;
    }
}

static void delete_native_key(size_t key) {
    if (native_keys[key]) {
        pthread_key_delete(native_keys[key]);
        native_keys[key] = 0;
    }
}

int guest_key_create(pthread_key_t *key, void (*destructor)(void *)) {
    threads_state *threads = state();
    os_unfair_lock_lock(&threads->lock);
    size_t index = FIRST_KEY;
    while (index < THREAD_KEYS && threads->keys[index].used) {
        ++index;
    }
    if (index < THREAD_KEYS) {
        create_native_key(index);
        threads->keys[index] = (thread_key){.used = true, .destructor = destructor};
        threads->key_count = MAX(threads->key_count, index + 1);
        *key = index;
    }
    os_unfair_lock_unlock(&threads->lock);
    return index < THREAD_KEYS ? 0 : EAGAIN;
}
WORKER_SHIM_AS(pthread_key_create, guest_key_create)

int guest_key_delete(pthread_key_t key) {
    threads_state *threads = state();
    if (key >= THREAD_KEYS || !threads->keys[key].used) {
        return EINVAL;
    }
    os_unfair_lock_lock(&threads->lock);
    delete_native_key(key);
    threads->keys[key] = (thread_key){};
    for (guest_thread *thread = threads->first; thread; thread = thread->next) {
        thread->values[key] = nullptr;
    }
    os_unfair_lock_unlock(&threads->lock);
    return 0;
}
WORKER_SHIM_AS(pthread_key_delete, guest_key_delete)

void *guest_getspecific(pthread_key_t key) {
    if (key >= THREAD_KEYS) {
        return nullptr;
    }
    guest_thread *thread = thread_current();
    return native_keys[key] ? pthread_getspecific(native_keys[key]) : thread->values[key];
}
WORKER_SHIM_AS(pthread_getspecific, guest_getspecific)

int guest_setspecific(pthread_key_t key, const void *value) {
    if (key >= THREAD_KEYS || !state()->keys[key].used) {
        return EINVAL;
    }
    guest_thread *thread = thread_current();
    if (native_keys[key]) {
        return pthread_setspecific(native_keys[key], value);
    }
    thread->values[key] = (void *)value;
    return 0;
}
WORKER_SHIM_AS(pthread_setspecific, guest_setspecific)

static void run_destructors(guest_thread *thread) {
    for (int round = 0; round < PTHREAD_DESTRUCTOR_ITERATIONS; ++round) {
        bool found = false;
        for (size_t key = FIRST_KEY; key < state()->key_count; ++key) {
            pthread_key_t native = native_keys[key];
            void *value = native ? pthread_getspecific(native) : thread->values[key];
            void (*destructor)(void *) = state()->keys[key].destructor;
            if (native) {
                pthread_setspecific(native, nullptr);
            } else {
                thread->values[key] = nullptr;
            }
            if (value && destructor) {
                destructor(value);
                found = true;
            }
        }
        if (!found) {
            return;
        }
    }
}

// MARK: - Records

static pthread_key_t record_key, self_key;

guest_thread *thread_self(void) {
    return pthread_getspecific(self_key);
}

static void link_thread(guest_thread *thread, bool started) {
    threads_state *threads = state();
    os_unfair_lock_lock(&threads->lock);
    if (started) {
        --threads->starting;
    }
    thread->shard = threads->created++ % HEAP_SHARDS;
    thread->next = threads->first;
    threads->first = thread;
    os_unfair_lock_unlock(&threads->lock);
}

static void thread_ended(void *context) {
    guest_thread *thread = context;
    pthread_setspecific(self_key, thread);
    run_destructors(thread);
    free(thread->line);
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
    if (last) {
        guest_exit(0);
    }
    if (thread->foreign) {
        pthread_setspecific(self_key, nullptr);
        free(thread);
    }
}

static void adopt(guest_thread *thread) {
    pthread_setspecific(self_key, thread);
    thread->pthread = pthread_self();
    thread->port = pthread_mach_thread_np(thread->pthread);
    pthread_threadid_np(thread->pthread, &thread->id);
    pthread_setspecific(record_key, thread);
}

int threads_init(void) {
    int error = pthread_key_create(&record_key, thread_ended) ?: pthread_key_create(&self_key, nullptr);
    if (!error) {
        adopt(&state()->main);
    }
    return error;
}

guest_thread *thread_current(void) {
    guest_thread *thread = thread_self();
    if (!thread) {
        // A thread of a host framework that runs a callback of the guest.
        thread = calloc(1, sizeof(*thread));
        thread->foreign = true;
        thread->mask = UINT32_MAX;
        adopt(thread);
        link_thread(thread, false);
    }
    return thread;
}

static bool map_stack(guest_thread *thread, size_t size, size_t guard) {
    size_t total = DARWIN_PAGE_ROUND(size) + guard;
    uint8_t *mapping = arena_mmap_aligned(total, DARWIN_PAGE_SIZE, PROT_READ | PROT_WRITE, 0);
    if (mapping == MAP_FAILED || (guard && mprotect(mapping, guard, PROT_NONE) != 0)) {
        return false;
    }
    thread->mapping = mapping;
    thread->mapping_size = total;
    thread->guard_size = guard;
    thread->stack_top = (uintptr_t)mapping + total;
    return true;
}

int threads_start(size_t stack_size) {
    guest_thread *thread = &state()->main;
    if (!map_stack(thread, stack_size, DARWIN_PAGE_SIZE)) {
        return ENOMEM;
    }
    adopt(thread);
    state()->leader = thread;
    link_thread(thread, false);
    return 0;
}

void threads_capture(void) {
    guest_thread *thread = thread_self();
    os_unfair_lock_lock(&state()->lock);
    for (size_t key = FIRST_KEY; key < state()->key_count; ++key) {
        if (native_keys[key]) {
            thread->values[key] = pthread_getspecific(native_keys[key]);
        }
    }
    os_unfair_lock_unlock(&state()->lock);
}

void threads_restored(guest_thread *thread) {
    threads_state *threads = state();
    threads->lock = OS_UNFAIR_LOCK_INIT;
    threads->leader = threads->first = thread;
    threads->leader_exited = false;
    threads->starting = 0;
    thread->next = nullptr;
    thread->line = nullptr;
    thread->line_size = 0;
    adopt(thread);
    for (size_t key = FIRST_KEY; key < threads->key_count; ++key) {
        if (threads->keys[key].used) {
            create_native_key(key);
            if (native_keys[key]) {
                pthread_setspecific(native_keys[key], thread->values[key]);
            }
        }
    }
}

void threads_reset(void) {
    free(thread_self()->line);
    for (size_t key = FIRST_KEY; key < state()->key_count; ++key) {
        delete_native_key(key);
    }
    memset(state(), 0, sizeof(*state()));
    adopt(&state()->main);
}

void threads_suspend(bool suspend) {
    os_unfair_lock_lock(&state()->lock);
    for (guest_thread *thread = state()->first; thread; thread = thread->next) {
        if (thread != thread_self() && !thread->exiting && !thread->foreign) {
            if (suspend) {
                thread_suspend(thread->port);
            } else {
                thread_resume(thread->port);
            }
        }
    }
    os_unfair_lock_unlock(&state()->lock);
}

bool threads_all_exited(void) {
    threads_state *threads = state();
    uint64_t deadline = 0;
    unsigned spins = 0;
    for (;;) {
        bool alive = false;
        bool exiting = false;
        os_unfair_lock_lock(&threads->lock);
        if ((threads->leader && thread_self() != threads->leader) || threads->starting) {
            os_unfair_lock_unlock(&threads->lock);
            return false;
        }
        guest_thread **link = &threads->first;
        while (*link) {
            guest_thread *thread = *link;
            if (thread == threads->leader || thread->foreign) {
                link = &thread->next;
                continue;
            }
            if (!thread->exiting) {
                alive = true;
                break;
            }
            thread_basic_info_data_t info;
            mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
            if (thread_info(thread->port, THREAD_BASIC_INFO, (thread_info_t)&info, &count) == KERN_SUCCESS) {
                exiting = true;
                link = &thread->next;
                continue;
            }
            *link = thread->next;
            mach_port_deallocate(mach_task_self(), thread->port);
            if (thread->mapping) {
                arena_munmap(thread->mapping, thread->mapping_size);
            }
        }
        os_unfair_lock_unlock(&threads->lock);
        if (alive) {
            return false;
        }
        if (!exiting) {
            return true;
        }
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (!deadline) {
            deadline = now + 3000000ull;
        } else if (now >= deadline) {
            return false;
        }
        if (spins++ < 4) {
            sched_yield();
        } else {
            struct timespec delay = {.tv_nsec = 100000};
            nanosleep(&delay, nullptr);
        }
    }
}

// MARK: - Creation

static void reclaim_stacks(void) {
    threads_state *threads = state();
    os_unfair_lock_lock(&threads->lock);
    guest_thread **link = &threads->first;
    while (*link) {
        guest_thread *thread = *link;
        thread_basic_info_data_t info;
        mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
        if (!thread->exiting || thread == threads->leader || !thread->mapping ||
            thread_info(thread->port, THREAD_BASIC_INFO, (thread_info_t)&info, &count) == KERN_SUCCESS) {
            link = &thread->next;
            continue;
        }
        *link = thread->next;
        mach_port_deallocate(mach_task_self(), thread->port);
        arena_munmap(thread->mapping, thread->mapping_size);
    }
    os_unfair_lock_unlock(&threads->lock);
}

static void *thread_main(void *context) {
    guest_thread *thread = context;
    sigset_t mask = thread->mask;
    adopt(thread);
    mach_port_mod_refs(mach_task_self(), thread->port, MACH_PORT_RIGHT_SEND, 1);
    link_thread(thread, true);
    pthread_sigmask(SIG_SETMASK, &mask, nullptr);
    glue_thread(thread->entry, thread->argument);
}

void thread_returned(void *value) {
    if (thread_self() == state()->leader) {
        // The thread that forked is the only one in the child.
        guest_exit(0);
    }
    pthread_exit(value);
}

int guest_thread_create(pthread_t *out, const pthread_attr_t *attributes, void *(*entry)(void *), void *argument) {
    reclaim_stacks();
    pthread_attr_t options;
    pthread_attr_init(&options);
    size_t size = DEFAULT_STACK, guard = DARWIN_PAGE_SIZE;
    void *address = nullptr;
    if (attributes) {
        int detached, inherit, policy, priority;
        struct sched_param parameters;
        qos_class_t class;
        pthread_attr_getstacksize(attributes, &size);
        pthread_attr_getguardsize(attributes, &guard);
        pthread_attr_getstackaddr(attributes, &address);
        pthread_attr_getdetachstate(attributes, &detached);
        pthread_attr_setdetachstate(&options, detached);
        if (pthread_attr_get_qos_class_np((pthread_attr_t *)attributes, &class, &priority) == 0 &&
            class != QOS_CLASS_UNSPECIFIED) {
            pthread_attr_set_qos_class_np(&options, class, priority);
        } else if (pthread_attr_getinheritsched(attributes, &inherit) == 0 && inherit == PTHREAD_EXPLICIT_SCHED) {
            pthread_attr_getschedpolicy(attributes, &policy);
            pthread_attr_getschedparam(attributes, &parameters);
            pthread_attr_setinheritsched(&options, inherit);
            pthread_attr_setschedpolicy(&options, policy);
            pthread_attr_setschedparam(&options, &parameters);
        }
    }
    size_t record = (sizeof(guest_thread) + 63) & ~(size_t)63;
    guest_thread description = {.entry = entry, .argument = argument};
    int error =
        map_stack(&description, address ? record : size + record, address ? 0 : DARWIN_PAGE_ROUND(guard)) ? 0 : EAGAIN;
    if (!error) {
        guest_thread *thread = (guest_thread *)(description.stack_top - record);
        description.stack_top = address ? (uintptr_t)address : (uintptr_t)thread;
        *thread = description;
        size_t usable = address ? size : (uintptr_t)thread - (uintptr_t)thread->mapping - thread->guard_size;
        usable &= ~(size_t)(DARWIN_PAGE_SIZE - 1);
        pthread_attr_setstack(&options, (void *)((description.stack_top & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1)) - usable),
                              usable);
        thread->stack_top &= ~(uintptr_t)(DARWIN_PAGE_SIZE - 1);
        sigset_t all, mask;
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, &mask);
        thread->mask = mask;
        os_unfair_lock_lock(&state()->lock);
        ++state()->starting;
        os_unfair_lock_unlock(&state()->lock);
        error = pthread_create(out, &options, thread_main, thread);
        pthread_sigmask(SIG_SETMASK, &mask, nullptr);
        if (error) {
            os_unfair_lock_lock(&state()->lock);
            --state()->starting;
            os_unfair_lock_unlock(&state()->lock);
            arena_munmap(thread->mapping, thread->mapping_size);
        }
    }
    pthread_attr_destroy(&options);
    return error;
}
WORKER_SHIM_AS(pthread_create, guest_thread_create)

[[noreturn]] static void shim_pthread_exit(void *value) {
    guest_thread *thread = thread_current();
    if (thread == state()->leader) {
        run_destructors(thread);
        os_unfair_lock_lock(&state()->lock);
        size_t others = state()->starting;
        for (guest_thread *item = state()->first; item; item = item->next) {
            others += item != thread && !item->exiting;
        }
        state()->leader_exited = true;
        os_unfair_lock_unlock(&state()->lock);
        if (!others) {
            guest_exit(0);
        }
    }
    pthread_exit(value);
}
WORKER_SHIM(pthread_exit)

static guest_thread *thread_named(pthread_t pthread) {
    os_unfair_lock_lock(&state()->lock);
    guest_thread *thread = state()->first;
    while (thread && thread->pthread != pthread) {
        thread = thread->next;
    }
    os_unfair_lock_unlock(&state()->lock);
    return thread && !thread->foreign ? thread : nullptr;
}

static void *shim_pthread_get_stackaddr_np(pthread_t pthread) {
    guest_thread *thread = thread_named(pthread);
    return thread ? (void *)thread->stack_top : pthread_get_stackaddr_np(pthread);
}
WORKER_SHIM(pthread_get_stackaddr_np)

static size_t shim_pthread_get_stacksize_np(pthread_t pthread) {
    guest_thread *thread = thread_named(pthread);
    return thread && thread->stack_top - (uintptr_t)thread->mapping <= thread->mapping_size
               ? thread->stack_top - (uintptr_t)thread->mapping - thread->guard_size
               : pthread_get_stacksize_np(pthread);
}
WORKER_SHIM(pthread_get_stacksize_np)
