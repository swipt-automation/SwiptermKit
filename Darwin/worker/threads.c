#include "worker/threads.h"

#include "shared/allocation.h"
#include "worker/control.h"
#include "worker/glue.h"
#include "worker/process.h"
#include "worker/shim.h"

#include <errno.h>
#include <fenv.h>
#include <os/lock.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

enum : size_t {
    DEFAULT_STACK = 512 << 10,
    // The native slots of the first keys. Runtimes look for theirs below PTHREAD_KEYS_MAX.
    NATIVE_FIRST = 320,
    NATIVE_COUNT = PTHREAD_KEYS_MAX - NATIVE_FIRST,
};

static threads_state *state(void) {
    return &worker_control->threads;
}

// MARK: - Thread-specific data

static void reserve_native_keys(void) {
    pthread_key_t others[PTHREAD_KEYS_MAX], native;
    size_t count = 0;
    while (pthread_key_create(&native, nullptr) == 0) {
        if (native - NATIVE_FIRST < NATIVE_COUNT) {
            threads_native_keys[THREAD_FIRST_KEY + native - NATIVE_FIRST] = native;
        } else {
            others[count++] = native;
        }
    }
    while (count) {
        pthread_key_delete(others[--count]);
    }
}

int guest_key_create(pthread_key_t *key, void (*destructor)(void *)) {
    pthread_key_t made;
    if (!thread_key_make(&made)) {
        return EAGAIN;
    }
    state()->keys[made].destructor = destructor;
    *key = made;
    return 0;
}
WORKER_SHIM_AS(pthread_key_create, guest_key_create)

void *guest_getspecific(pthread_key_t key) {
    if (key >= THREAD_KEYS) {
        return nullptr;
    }
    guest_thread *thread = thread_self() ?: thread_current();
    return threads_native_keys[key] ? pthread_getspecific(threads_native_keys[key]) : thread->values[key];
}
WORKER_SHIM_AS(pthread_getspecific, guest_getspecific)

int guest_setspecific(pthread_key_t key, const void *value) {
    if (key >= THREAD_KEYS || !state()->keys[key].used) {
        return EINVAL;
    }
    guest_thread *thread = thread_self() ?: thread_current();
    if (threads_native_keys[key]) {
        return pthread_setspecific(threads_native_keys[key], value);
    }
    thread->values[key] = (void *)value;
    return 0;
}
WORKER_SHIM_AS(pthread_setspecific, guest_setspecific)

static void run_destructors(guest_thread *thread) {
    for (int round = 0; round < PTHREAD_DESTRUCTOR_ITERATIONS; ++round) {
        bool found = false;
        for (size_t key = THREAD_FIRST_KEY; key < state()->key_count; ++key) {
            pthread_key_t native = threads_native_keys[key];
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

static qos_class_t initial_class;

// MARK: - Threads from before a fork

static int shim_pthread_equal(pthread_t left, pthread_t right) {
    return pthread_equal(thread_native(left), thread_native(right));
}
WORKER_SHIM(pthread_equal)

static mach_port_t shim_pthread_mach_thread_np(pthread_t thread) {
    return pthread_mach_thread_np(thread_native(thread));
}
WORKER_SHIM(pthread_mach_thread_np)

static int shim_pthread_threadid_np(pthread_t thread, uint64_t *id) {
    return pthread_threadid_np(thread_native(thread), id);
}
WORKER_SHIM(pthread_threadid_np)

static int shim_pthread_getname_np(pthread_t thread, char *name, size_t size) {
    return pthread_getname_np(thread_native(thread), name, size);
}
WORKER_SHIM(pthread_getname_np)

static int shim_pthread_getschedparam(pthread_t thread, int *policy, struct sched_param *parameters) {
    return pthread_getschedparam(thread_native(thread), policy, parameters);
}
WORKER_SHIM(pthread_getschedparam)

static int shim_pthread_setschedparam(pthread_t thread, int policy, const struct sched_param *parameters) {
    return pthread_setschedparam(thread_native(thread), policy, parameters);
}
WORKER_SHIM(pthread_setschedparam)

static int shim_pthread_get_qos_class_np(pthread_t thread, qos_class_t *class, int *priority) {
    return pthread_get_qos_class_np(thread_native(thread), class, priority);
}
WORKER_SHIM(pthread_get_qos_class_np)

static pthread_override_t shim_pthread_override_qos_class_start_np(pthread_t thread, qos_class_t class, int priority) {
    return pthread_override_qos_class_start_np(thread_native(thread), class, priority);
}
WORKER_SHIM(pthread_override_qos_class_start_np)

static int shim_pthread_cond_signal_thread_np(pthread_cond_t *condition, pthread_t thread) {
    return pthread_cond_signal_thread_np(condition, thread_native(thread));
}
WORKER_SHIM(pthread_cond_signal_thread_np)

static int shim_pthread_join(pthread_t thread, void **value) {
    return pthread_join(thread_native(thread), value);
}
WORKER_SHIM(pthread_join)

static int shim_pthread_detach(pthread_t thread) {
    return pthread_detach(thread_native(thread));
}
WORKER_SHIM(pthread_detach)

// MARK: - Lists

void thread_ended(guest_thread *thread) {
    run_destructors(thread);
    free(thread->line);
    if (threads_unlink(thread)) {
        guest_exit(0);
    }
}

void threads_init(void) {
    reserve_native_keys();
    pthread_get_qos_class_np(pthread_self(), &initial_class, nullptr);
    thread_adopt(&state()->main);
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
    thread_adopt(thread);
    state()->leader = thread;
    threads_link(thread, false);
    return 0;
}

void threads_capture(void) {
    guest_thread *thread = thread_self();
    for (size_t key = THREAD_FIRST_KEY; key < state()->key_count; ++key) {
        if (threads_native_keys[key]) {
            thread->values[key] = pthread_getspecific(threads_native_keys[key]);
        }
    }
    pthread_getname_np(thread->pthread, thread->name, sizeof(thread->name));
    pthread_setcanceltype(PTHREAD_CANCEL_DEFERRED, &thread->cancel_type);
    pthread_setcanceltype(thread->cancel_type, nullptr);
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &thread->cancel_state);
    pthread_setcancelstate(thread->cancel_state, nullptr);
    pthread_get_qos_class_np(thread->pthread, &thread->qos_class, &thread->qos_priority);
}

void threads_restored(guest_thread *thread) {
    threads_state *threads = state();
    threads->leader = threads->first = thread;
    threads->leader_exited = false;
    threads->starting = 0;
    thread->next = nullptr;
    thread->line = nullptr;
    thread->line_size = 0;
    thread->alternate = (stack_t){.ss_flags = SS_DISABLE};
    memset(thread->loader_depth, 0, sizeof(thread->loader_depth));
    if (thread->pthread != pthread_self()) {
        thread->ancestor = thread->pthread;
    }
    thread_adopt(thread);
    for (size_t key = THREAD_FIRST_KEY; key < threads->key_count; ++key) {
        if (threads_native_keys[key]) {
            pthread_setspecific(threads_native_keys[key], thread->values[key]);
        }
    }
    pthread_setname_np(thread->name);
    pthread_setcancelstate(thread->cancel_state, nullptr);
    darwin_gate_current()->cancel_disabled = thread->cancel_state == PTHREAD_CANCEL_DISABLE;
    pthread_setcanceltype(thread->cancel_type, nullptr);
}

void threads_reset(void) {
    free(thread_self()->line);
    threads_clear_values();
    pthread_setname_np("");
    pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, nullptr);
    pthread_setcanceltype(PTHREAD_CANCEL_DEFERRED, nullptr);
    pthread_set_qos_class_self_np(initial_class, 0);
    fesetenv(FE_DFL_ENV);
    memset(state(), 0, sizeof(*state()));
    thread_adopt(&state()->main);
}

// MARK: - Creation

static void *thread_main(void *context) {
    guest_thread *thread = context;
    sigset_t mask = thread->mask;
    thread_adopt(thread);
    mach_port_mod_refs(mach_task_self(), thread->port, MACH_PORT_RIGHT_SEND, 1);
    threads_link(thread, true);
    signals_unblock_async(&mask);
    glue_thread(thread->entry, thread->argument);
}

void thread_returned(void *value) {
    if (thread_self() == state()->leader) {
        // The thread that forked is the only one in the child.
        guest_exit(0);
    }
    pthread_exit(value);
}

void threads_set_qos_clamp(qos_class_t clamp) {
    if (clamp == threads_qos_clamp) {
        return;
    }
    worker_taint();
    threads_qos_clamp = clamp;
    pthread_set_qos_class_self_np(clamp, 0);
    if (clamp == QOS_CLASS_BACKGROUND) {
        setpriority(PRIO_DARWIN_PROCESS, 0, PRIO_DARWIN_BG);
    }
}

static bool exceeds_clamp(qos_class_t class) {
    return threads_qos_clamp != QOS_CLASS_UNSPECIFIED && (class == QOS_CLASS_UNSPECIFIED || class > threads_qos_clamp);
}

static int shim_pthread_set_qos_class_self_np(qos_class_t class, int priority) {
    return class != QOS_CLASS_UNSPECIFIED && exceeds_clamp(class) ? pthread_set_qos_class_self_np(threads_qos_clamp, 0)
                                                                  : pthread_set_qos_class_self_np(class, priority);
}
WORKER_SHIM(pthread_set_qos_class_self_np)

int guest_thread_create(pthread_t *out, const pthread_attr_t *attributes, void *(*entry)(void *), void *argument) {
    threads_reap();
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
    qos_class_t requested;
    int relative;
    if (pthread_attr_get_qos_class_np(&options, &requested, &relative) == 0 && exceeds_clamp(requested)) {
        pthread_attr_set_qos_class_np(&options, threads_qos_clamp, 0);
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
        sigset_t mask;
        signals_block_async(&mask);
        thread->mask = mask;
        threads_expect(1);
        error = pthread_create(out, &options, thread_main, thread);
        signals_unblock_async(&mask);
        if (error) {
            threads_expect(-1);
            arena_munmap(thread->mapping, thread->mapping_size);
        } else {
            threads_forget_ancestor(*out);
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
        if (threads_leader_exits()) {
            guest_exit(0);
        }
    }
    pthread_exit(value);
}
WORKER_SHIM(pthread_exit)

static int shim_pthread_main_np(void) {
    return thread_self() == &state()->main;
}
WORKER_SHIM(pthread_main_np)

static void *shim_pthread_get_stackaddr_np(pthread_t pthread) {
    guest_thread *thread = thread_named(pthread);
    return thread ? (void *)thread->stack_top : pthread_get_stackaddr_np(thread_native(pthread));
}
WORKER_SHIM(pthread_get_stackaddr_np)

static size_t shim_pthread_get_stacksize_np(pthread_t pthread) {
    guest_thread *thread = thread_named(pthread);
    return thread && thread->stack_top - (uintptr_t)thread->mapping <= thread->mapping_size
               ? thread->stack_top - (uintptr_t)thread->mapping - thread->guard_size
               : pthread_get_stacksize_np(thread_native(pthread));
}
WORKER_SHIM(pthread_get_stacksize_np)
