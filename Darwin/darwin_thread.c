#include "darwin_internal.h"
#include "darwin_libc.h"

#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/getsect.h>
#include <mach/mach.h>
#include <os/lock.h>
#include <setjmp.h>
#include <Block.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/resource.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>
#include <xlocale.h>

enum : uint64_t {
    // How long a member waits for a busy owner before asking it to park.
    DOMAIN_QUANTUM_NS = 20 * 1000 * 1000,
    // Retries for a thread that runs host code, which acts on a request once it returns to guest code or waits: doubling
    // from the first to the last.
    TICKER_RETRY_NS = 1000 * 1000,
    TICKER_RETRY_MAX_NS = 64 * 1000 * 1000,
    THREAD_REGISTRY_SIZE = 1024,
};

static pthread_key_t thread_key;

[[noreturn]] static void borrow_park(darwin_thread *thread);

// Threads by host thread, looked up without locks because the thread being looked up may be suspended holding them.
static struct {
    _Atomic(pthread_t) pthread;
    _Atomic(darwin_thread *) thread;
} thread_registry[THREAD_REGISTRY_SIZE];

static void thread_register(darwin_thread *thread) {
    for (size_t index = 0; index < THREAD_REGISTRY_SIZE; ++index) {
        pthread_t empty = nullptr;
        if (atomic_compare_exchange_strong(&thread_registry[index].pthread, &empty, thread->pthread)) {
            atomic_store(&thread_registry[index].thread, thread);
            return;
        }
    }
}

static void thread_unregister(darwin_thread *thread) {
    for (size_t index = 0; index < THREAD_REGISTRY_SIZE; ++index) {
        if (atomic_load(&thread_registry[index].pthread) == thread->pthread) {
            atomic_store(&thread_registry[index].thread, nullptr);
            atomic_store(&thread_registry[index].pthread, nullptr);
            return;
        }
    }
}

static darwin_thread *thread_registered(pthread_t pthread) {
    for (size_t index = 0; index < THREAD_REGISTRY_SIZE; ++index) {
        if (atomic_load(&thread_registry[index].pthread) == pthread) {
            return atomic_load(&thread_registry[index].thread);
        }
    }
    return nullptr;
}

void darwin_debug_dump_threads(void) {
    for (size_t index = 0; index < THREAD_REGISTRY_SIZE; ++index) {
        pthread_t pthread = atomic_load(&thread_registry[index].pthread);
        darwin_thread *thread = atomic_load(&thread_registry[index].thread);
        if (pthread == nullptr || thread == nullptr || pthread == pthread_self()) {
            continue;
        }
        mach_port_t port = pthread_mach_thread_np(pthread);
        if (thread_suspend(port) != KERN_SUCCESS) {
            continue;
        }
        arm_thread_state64_t state;
        mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
        if (thread_get_state(port, ARM_THREAD_STATE64, (thread_state_t)&state, &count) == KERN_SUCCESS) {
            char at[384];
            darwin_log("darwin: pid %d thread %p%s:\n", thread->process->pid, (void *)thread,
                       thread->process->main_thread == thread ? " (main)" : "");
            darwin_describe_address(arm_thread_state64_get_pc(state), at, sizeof(at));
            darwin_log("  pc %s\n", at);
            darwin_describe_address(arm_thread_state64_get_lr(state), at, sizeof(at));
            darwin_log("  lr %s\n", at);
            uintptr_t fp = arm_thread_state64_get_fp(state);
            for (int frame = 0; frame < 40 && fp != 0 && (fp & 7) == 0; ++frame) {
                uintptr_t record[2];
                vm_size_t read = 0;
                if (vm_read_overwrite(mach_task_self(), fp, sizeof(record), (vm_address_t)record, &read) !=
                    KERN_SUCCESS) {
                    break;
                }
                darwin_describe_address(record[1], at, sizeof(at));
                darwin_log("  %d %s\n", frame, at);
                if (record[0] <= fp) {
                    break;
                }
                fp = record[0];
            }
        }
        thread_resume(port);
    }
}

uint64_t darwin_monotonic_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

darwin_thread *darwin_thread_current(void) {
    return pthread_getspecific(thread_key);
}

darwin_process *darwin_process_current(void) {
    darwin_thread *thread = darwin_thread_current();
    return thread == nullptr ? nullptr : thread->process;
}

darwin_domain *darwin_domain_current(void) {
    darwin_process *process = darwin_process_current();
    return process == nullptr ? nullptr : process->domain;
}

// MARK: - Thread records

static darwin_thread *thread_record_alloc(darwin_process *process) {
    darwin_thread *thread = calloc(1, sizeof(*thread));
    if (thread == nullptr) {
        return nullptr;
    }
    thread->process = process;
    thread->wake[0] = thread->wake[1] = -1;
    pthread_cond_init(&thread->sync_cond, nullptr);
    return thread;
}

static darwin_thread *thread_record_create(darwin_process *process) {
    darwin_thread *thread = thread_record_alloc(process);
    if (thread != nullptr && pipe(thread->wake) == 0) {
        for (int index = 0; index < 2; ++index) {
            fcntl(thread->wake[index], F_SETFL, O_NONBLOCK);
            fcntl(thread->wake[index], F_SETFD, FD_CLOEXEC);
        }
    }
    return thread;
}

static void thread_bind(darwin_thread *thread) {
    thread->pthread = pthread_self();
    uintptr_t top = (uintptr_t)pthread_get_stackaddr_np(thread->pthread);
    thread->host_stack_low = top - pthread_get_stacksize_np(thread->pthread);
    // Guest stack overflows fault on the guard page, so fault handling needs its own stack.
    thread->signal_stack = malloc(DARWIN_SIGNAL_STACK_SIZE);
    stack_t stack = {.ss_sp = thread->signal_stack, .ss_size = DARWIN_SIGNAL_STACK_SIZE};
    sigaltstack(&stack, nullptr);
    pthread_setspecific(thread_key, thread);
    thread_register(thread);
}

// The reaper runs no guest code, so nothing wakes it from guest waits.
darwin_thread *darwin_thread_reaper_create(darwin_process *process) {
    return thread_record_alloc(process);
}

darwin_thread *darwin_thread_create_locked(darwin_process *process) {
    darwin_thread *thread = thread_record_create(process);
    thread->next = process->threads;
    process->threads = thread;
    process->thread_count++;
    return thread;
}

darwin_thread *darwin_thread_fork_locked(darwin_thread *thread, darwin_process *child) {
    darwin_thread *copy = darwin_thread_create_locked(child);
    copy->stack_top = thread->stack_top;
    copy->stack_size = thread->stack_size;
    copy->stack_pages = thread->stack_pages;
    copy->stack_pages_size = thread->stack_pages_size;
    copy->tlv_table = thread->tlv_table;
    copy->tlv_capacity = thread->tlv_capacity;
    if (thread->specific_capacity > 0) {
        copy->specifics = malloc(thread->specific_capacity * sizeof(void *));
        memcpy(copy->specifics, thread->specifics, thread->specific_capacity * sizeof(void *));
        copy->specific_capacity = thread->specific_capacity;
    }
    if (thread->tlv_exit_count > 0) {
        copy->tlv_exits = malloc(thread->tlv_exit_count * sizeof(darwin_tlv_exit));
        memcpy(copy->tlv_exits, thread->tlv_exits, thread->tlv_exit_count * sizeof(darwin_tlv_exit));
        copy->tlv_exit_count = thread->tlv_exit_count;
    }
    copy->mask = thread->mask;
    copy->altstack = thread->altstack;
    copy->shadow = thread->shadow;
    child->main_thread = copy;
    return copy;
}

void darwin_thread_free(darwin_thread *thread) {
    for (int index = 0; index < 2; ++index) {
        if (thread->wake[index] >= 0) {
            close(thread->wake[index]);
        }
    }
    pthread_cond_destroy(&thread->sync_cond);
    free(thread->specifics);
    free(thread->tlv_exits);
    free(thread->held);
    free(thread->dl_error);
    darwin_dispatch_thread_free(thread);
    free(thread);
}

static void thread_unlink_locked(darwin_process *process, darwin_thread *thread) {
    for (darwin_thread **link = &process->threads; *link != nullptr; link = &(*link)->next) {
        if (*link == thread) {
            *link = thread->next;
            return;
        }
    }
}

typedef struct {
    darwin_thread *thread;
    darwin_thread_entry entry;
    void *argument;
} launch_request;

static void *launch_main(void *raw) {
    launch_request request = *(launch_request *)raw;
    free(raw);
    darwin_thread *thread = request.thread;
    thread_bind(thread);
    darwin_dispatch_thread_start(thread);
    thread->host_stack_top = ((uintptr_t)__builtin_frame_address(0) - 256) & ~(uintptr_t)15;
    if (!darwin_run_acquire(thread)) {
        darwin_thread_exit();
    }
    darwin_libc_thread_locale_apply();
    request.entry(thread, request.argument);
    __builtin_unreachable();
}

bool darwin_thread_launch(darwin_thread *thread, darwin_thread_entry entry, void *argument) {
    launch_request *request = malloc(sizeof(*request));
    *request = (launch_request){.thread = thread, .entry = entry, .argument = argument};
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, DARWIN_HOST_STACK_SIZE);
    pthread_attr_setdetachstate(&attributes, thread->joinable ? PTHREAD_CREATE_JOINABLE : PTHREAD_CREATE_DETACHED);
    pthread_t pthread;
    int result = pthread_create(&pthread, &attributes, launch_main, request);
    pthread_attr_destroy(&attributes);
    if (result != 0) {
        free(request);
        return false;
    }
    thread->pthread = pthread;
    return true;
}

void darwin_thread_unlink_locked(darwin_thread *thread) {
    darwin_process *process = thread->process;
    if (thread->running) {
        thread->running = false;
        process->running--;
    }
    thread_unlink_locked(process, thread);
    process->thread_count--;
}

static darwin_cpu_time host_thread_cpu_time(pthread_t pthread) {
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(pthread_mach_thread_np(pthread), THREAD_BASIC_INFO, (thread_info_t)&info, &count) != KERN_SUCCESS) {
        return (darwin_cpu_time){};
    }
    return (darwin_cpu_time){
        .user = (uint64_t)info.user_time.seconds * 1000000000 + (uint64_t)info.user_time.microseconds * 1000,
        .system = (uint64_t)info.system_time.seconds * 1000000000 + (uint64_t)info.system_time.microseconds * 1000,
    };
}

void darwin_thread_charge_locked(darwin_thread *thread) {
    darwin_cpu_time time = host_thread_cpu_time(pthread_self());
    thread->process->exited_time.user += time.user;
    thread->process->exited_time.system += time.system;
}

darwin_cpu_time darwin_process_cpu_time(darwin_process *process) {
    darwin_domain *domain = process->domain;
    pthread_mutex_lock(&domain->lock);
    darwin_cpu_time total = process->exited_time;
    for (darwin_thread *thread = process->threads; thread != nullptr; thread = thread->next) {
        if (thread->exited || thread->pthread == nullptr) {
            continue;
        }
        darwin_cpu_time time = host_thread_cpu_time(thread->pthread);
        total.user += time.user;
        total.system += time.system;
    }
    pthread_mutex_unlock(&domain->lock);
    return total;
}

void darwin_call_on_host_stack(void (*function)(void *), void *argument) {
    darwin_thread *thread = darwin_thread_current();
    uintptr_t sp = (uintptr_t)__builtin_frame_address(0);
    if (thread->host_stack_top == 0 || (sp > thread->host_stack_low && sp <= thread->host_stack_top)) {
        function(argument);
    } else {
        darwin_call_switched(function, argument, thread->host_stack_top);
    }
}

// MARK: - Run state

bool darwin_thread_doomed_locked(darwin_thread *thread) {
    darwin_process *process = thread->process;
    return process->reducer != nullptr && process->reducer != thread;
}

bool darwin_thread_held_locked(darwin_thread *thread) {
    darwin_process *process = thread->process;
    return (process->freezer != nullptr && process->freezer != thread) || process->stopped || process->preempted ||
           process->domain->owner != process;
}

static bool attend_locked(darwin_thread *thread);
static bool thread_hooked(const darwin_thread *thread);

void darwin_thread_kick(darwin_thread *thread) {
    if (attend_locked(thread)) {
        darwin_ticker_wake(thread->process->container);
    }
}

void darwin_thread_wake(darwin_thread *thread) {
    char byte = 0;
    (void)write(thread->wake[1], &byte, 1);
    pthread_mutex_lock(&thread->process->sync_lock);
    pthread_cond_signal(&thread->sync_cond);
    pthread_mutex_unlock(&thread->process->sync_lock);
}

// Called with the domain lock held.
static void kick_running_locked(darwin_process *process, darwin_thread *except) {
    for (darwin_thread *thread = process->threads; thread != nullptr; thread = thread->next) {
        if (thread != except && thread->running) {
            darwin_thread_kick(thread);
        }
    }
}

void darwin_run_release(darwin_thread *thread) {
    darwin_domain *domain = thread->process->domain;
    pthread_mutex_lock(&domain->lock);
    if (thread->running) {
        thread->running = false;
        thread->process->running--;
    }
    pthread_cond_broadcast(&domain->cond);
    pthread_mutex_unlock(&domain->lock);
}

static struct timespec realtime_after(uint64_t nanoseconds) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    uint64_t total = (uint64_t)now.tv_nsec + nanoseconds;
    return (struct timespec){.tv_sec = now.tv_sec + (time_t)(total / 1000000000), .tv_nsec = (long)(total % 1000000000)};
}

bool darwin_run_acquire(darwin_thread *thread) {
    darwin_process *process = thread->process;
    darwin_domain *domain = process->domain;
    pthread_mutex_lock(&domain->lock);
    atomic_store_explicit(&thread->blocked, true, memory_order_relaxed);
    bool waiting = false;
    bool result;
    for (;;) {
        if (darwin_thread_doomed_locked(thread)) {
            result = false;
            break;
        }
        if (!darwin_thread_held_locked(thread)) {
            thread->running = true;
            process->running++;
            result = true;
            break;
        }
        bool frozen = (process->freezer != nullptr && process->freezer != thread) || process->stopped;
        darwin_process *owner = domain->owner;
        if (!frozen && owner != process) {
            if (!waiting) {
                waiting = true;
                domain->waiters++;
            }
            if (owner == nullptr || owner->running == 0) {
                darwin_domain_switch_locked(domain, process);
                if (owner != nullptr) {
                    owner->preempted = false;
                }
                continue;
            }
            struct timespec deadline = realtime_after(DOMAIN_QUANTUM_NS);
            if (pthread_cond_timedwait(&domain->cond, &domain->lock, &deadline) == ETIMEDOUT &&
                domain->owner == owner && owner->running > 0 && !owner->preempted) {
                owner->preempted = true;
                kick_running_locked(owner, nullptr);
                pthread_mutex_unlock(&domain->lock);
                darwin_ticker_notify(process->container);
                pthread_mutex_lock(&domain->lock);
            }
            continue;
        }
        if (process->preempted && owner == process && domain->waiters == 0) {
            process->preempted = false;
            continue;
        }
        pthread_cond_wait(&domain->cond, &domain->lock);
    }
    if (waiting && --domain->waiters == 0 && domain->owner != nullptr && domain->owner->preempted) {
        domain->owner->preempted = false;
        pthread_cond_broadcast(&domain->cond);
    }
    atomic_store_explicit(&thread->blocked, false, memory_order_relaxed);
    pthread_mutex_unlock(&domain->lock);
    return result;
}

void darwin_process_freeze(darwin_thread *thread) {
    darwin_process *process = thread->process;
    darwin_domain *domain = process->domain;
    pthread_mutex_lock(&domain->lock);
    process->freezer = thread;
    if (process->running > 1) {
        kick_running_locked(process, thread);
        pthread_mutex_unlock(&domain->lock);
        darwin_ticker_notify(process->container);
        pthread_mutex_lock(&domain->lock);
        while (process->running > 1) {
            pthread_cond_wait(&domain->cond, &domain->lock);
        }
    }
    pthread_mutex_unlock(&domain->lock);
}

void darwin_process_thaw(darwin_thread *thread) {
    darwin_domain *domain = thread->process->domain;
    pthread_mutex_lock(&domain->lock);
    thread->process->freezer = nullptr;
    pthread_cond_broadcast(&domain->cond);
    pthread_mutex_unlock(&domain->lock);
}

// Has the threads of a process that ends, other than `thread`, end. Called with the domain lock held.
static void reduce_others_locked(darwin_process *process, darwin_thread *thread) {
    for (darwin_thread *other = process->threads; other != nullptr; other = other->next) {
        if (other != thread) {
            darwin_thread_continue_locked(other);
            if (other->running || !atomic_load_explicit(&other->blocked, memory_order_relaxed)) {
                darwin_thread_kick(other);
            }
            darwin_thread_wake(other);
        }
    }
    pthread_cond_broadcast(&process->domain->cond);
}

bool darwin_process_reduce(darwin_thread *thread) {
    darwin_process *process = thread->process;
    darwin_domain *domain = process->domain;
    pthread_mutex_lock(&domain->lock);
    if (process->reducer != nullptr && process->reducer != thread) {
        pthread_mutex_unlock(&domain->lock);
        return false;
    }
    process->reducer = thread;
    if (process->thread_count > 1) {
        reduce_others_locked(process, thread);
        pthread_mutex_unlock(&domain->lock);
        darwin_container *container = process->container;
        pthread_mutex_lock(&container->lock);
        pthread_cond_broadcast(&container->cond);
        darwin_ticker_notify_locked(container);
        pthread_mutex_unlock(&container->lock);
        pthread_mutex_lock(&domain->lock);
        while (process->thread_count > 1) {
            pthread_cond_wait(&domain->cond, &domain->lock);
        }
    }
    process->reducer = nullptr;
    darwin_thread *exited = nullptr;
    for (darwin_thread **link = &process->threads; *link != nullptr;) {
        darwin_thread *other = *link;
        if (other != thread) {
            *link = other->next;
            other->next = exited;
            exited = other;
        } else {
            link = &other->next;
        }
    }
    pthread_mutex_unlock(&domain->lock);
    while (exited != nullptr) {
        darwin_thread *next = exited->next;
        pthread_join(exited->pthread, nullptr);
        darwin_thread_free(exited);
        exited = next;
    }
    return true;
}

static void *reaper_main(void *argument) {
    darwin_thread *thread = argument;
    thread_bind(thread);
    darwin_process_finish(thread, thread->process->reap_status);
    return nullptr;
}

static bool reaper_start(darwin_thread *reaper) {
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_t pthread;
    bool started = pthread_create(&pthread, &attributes, reaper_main, reaper) == 0;
    pthread_attr_destroy(&attributes);
    return started;
}

// Starts the reaper of `process` if the host could not before. Called with the container and domain locks held.
static void reaper_retry_locked(darwin_container *container, darwin_process *process) {
    if (process->reap_pending && reaper_start(process->reducer)) {
        process->reap_pending = false;
        container->reaps_pending--;
    }
}

void darwin_reapers_retry_locked(darwin_container *container) {
    for (darwin_process *process = container->processes; process != nullptr && container->reaps_pending != 0;
         process = process->next) {
        darwin_domain *domain = process->domain;
        if (domain != nullptr) {
            pthread_mutex_lock(&domain->lock);
            reaper_retry_locked(container, process);
            pthread_mutex_unlock(&domain->lock);
        }
    }
}

// Makes `thread`, the last thread of its process besides a reaper that the host could not start, end the process in
// the reaper's place, which nothing else would start any more. Returns the record of the reaper to free, or nullptr
// when there is no such reaper. Called with the container and domain locks held.
static darwin_thread *reaper_take_locked(darwin_container *container, darwin_thread *thread) {
    darwin_process *process = thread->process;
    if (!process->reap_pending || process->thread_count - process->leaving != 2) {
        return nullptr;
    }
    darwin_thread *reaper = process->reducer;
    darwin_thread_unlink_locked(reaper);
    process->reducer = thread;
    process->reap_pending = false;
    container->reaps_pending--;
    return reaper;
}

// The thread that ends the process has the record that the process was created with. If the host cannot start it, the
// other threads end meanwhile; whenever a thread of the container leaves its process or a process is freed, what
// starting it takes may be free again, and it is tried again then (darwin_reapers_retry_locked). The last other
// thread of the process to leave ends the process itself instead (reaper_take_locked).
bool darwin_process_reduce_elsewhere(darwin_thread *thread, int status) {
    darwin_process *process = thread->process;
    darwin_container *container = process->container;
    darwin_domain *domain = process->domain;
    pthread_mutex_lock(&container->lock);
    pthread_mutex_lock(&domain->lock);
    if (process->reducer != nullptr || process->thread_count == 1 || process->reaper == nullptr) {
        pthread_mutex_unlock(&domain->lock);
        pthread_mutex_unlock(&container->lock);
        return process->reducer != nullptr && process->reducer != thread;
    }
    // The new thread is the process's from here on, and ends it once the others are gone, this one too.
    darwin_thread *reaper = process->reaper;
    process->reaper = nullptr;
    reaper->next = process->threads;
    process->threads = reaper;
    process->thread_count++;
    process->reducer = reaper;
    process->reap_status = status;
    pthread_mutex_unlock(&domain->lock);
    pthread_mutex_unlock(&container->lock);
    if (!reaper_start(reaper)) {
        pthread_mutex_lock(&container->lock);
        pthread_mutex_lock(&domain->lock);
        process->reap_pending = true;
        container->reaps_pending++;
        reduce_others_locked(process, reaper);
        pthread_mutex_unlock(&domain->lock);
        darwin_ticker_notify_locked(container);
        pthread_mutex_unlock(&container->lock);
    }
    return true;
}

// MARK: - Blocking

typedef struct {
    darwin_thread *thread;
    darwin_wait_function wait;
    void *argument;
    size_t size;
    bool done;
} block_request;

enum : size_t {
    BLOCK_ARGUMENT_LIMIT = 256,
};

static void block_on_host_stack(void *argument) {
    // The request and the wait argument live on the guest stack, which other members of the domain replace while
    // the thread is released, so the wait runs on host-stack copies.
    block_request request = *(block_request *)argument;
    alignas(16) uint8_t copy[BLOCK_ARGUMENT_LIMIT];
    memcpy(copy, request.argument, request.size);
    atomic_store_explicit(&request.thread->blocked, true, memory_order_relaxed);
    darwin_run_release(request.thread);
    bool done = request.wait(copy);
    if (!darwin_run_acquire(request.thread)) {
        darwin_thread_exit();
    }
    memcpy(request.argument, copy, request.size);
    ((block_request *)argument)->done = done;
}

bool darwin_block(darwin_wait_function wait, void *argument, size_t size) {
    block_request request = {.thread = darwin_thread_current(), .wait = wait, .argument = argument, .size = size};
    darwin_call_on_host_stack(block_on_host_stack, &request);
    return request.done;
}

// MARK: - Call resources

void darwin_call_hold(void *object, void (*release)(void *object)) {
    darwin_thread *thread = darwin_thread_current();
    if (thread == nullptr) {
        return;
    }
    if (thread->held_count == thread->held_capacity) {
        thread->held_capacity = thread->held_capacity == 0 ? 8 : thread->held_capacity * 2;
        thread->held = realloc(thread->held, thread->held_capacity * sizeof(darwin_held));
    }
    thread->held[thread->held_count++] = (darwin_held){.object = object, .release = release};
}

void darwin_call_unhold(void *object) {
    darwin_thread *thread = darwin_thread_current();
    for (uint32_t index = thread == nullptr ? 0 : thread->held_count; index > 0; --index) {
        if (thread->held[index - 1].object == object) {
            memmove(&thread->held[index - 1], &thread->held[index],
                    (thread->held_count - index) * sizeof(darwin_held));
            thread->held_count--;
            return;
        }
    }
}

void *darwin_call_alloc(size_t size) {
    void *pointer = calloc(1, size);
    darwin_call_hold(pointer, free);
    return pointer;
}

void darwin_call_free(void *pointer) {
    darwin_call_unhold(pointer);
    free(pointer);
}

void darwin_thread_drop_held(darwin_thread *thread) {
    while (thread->held_count > 0) {
        darwin_held held = thread->held[--thread->held_count];
        held.release(held.object);
    }
}

// MARK: - Thread exit

static void thread_detach_host(darwin_thread *thread) {
    thread_unregister(thread);
    darwin_libc_thread_locale_release();
    stack_t disabled = {.ss_flags = SS_DISABLE};
    sigaltstack(&disabled, nullptr);
    free(thread->signal_stack);
    thread->signal_stack = nullptr;
    pthread_setspecific(thread_key, nullptr);
}

// A thread that the runtime ends leaves its frames, and the pthread cleanup handlers on them, which host code such as
// pthread_cond_wait pushes while it waits: those do not run when a process ends, and pthread_exit would run them on
// stacks that are gone. Where an exit point resumes host code, the handlers that code pushed stay.
static void cleanup_abandon(darwin_thread *thread) {
    pthread_self()->__cleanup_stack = thread->exit_point != nullptr ? thread->exit_cleanup : nullptr;
}

void darwin_thread_retire(darwin_thread *thread) {
    cleanup_abandon(thread);
    if (thread->borrowed) {
        thread->process = nullptr;
        if (thread->exit_point == nullptr) {
            borrow_park(thread);
        }
        longjmp(*(jmp_buf *)thread->exit_point, 1);
    }
    bool nested = thread->exit_point != nullptr;
    thread_detach_host(thread);
    darwin_thread_free(thread);
    // Host frames below guest code of the finished process, as dispatch_sync, cannot unwind into it, and libdispatch
    // traps when a thread exits while it runs a queue.
    while (nested) {
        pause();
    }
    pthread_exit(nullptr);
}

[[noreturn]] static void thread_exit_on_host_stack(darwin_thread *thread) {
    darwin_thread_drop_held(thread);
    cleanup_abandon(thread);
    if (thread->exit_point != nullptr) {
        // Back in host code, the thread ends where it next may (see attend_locked), which the ticker sees to.
        if (!thread->borrowed) {
            darwin_ticker_notify(thread->process->container);
        }
        longjmp(*(jmp_buf *)thread->exit_point, 1);
    }
    if (thread->borrowed) {
        borrow_park(thread);
    }
    darwin_process *process = thread->process;
    darwin_domain *domain = process->domain;
    darwin_container *container = process->container;
    pthread_mutex_lock(&container->lock);
    pthread_mutex_lock(&domain->lock);
    bool last = process->thread_count == 1 && !darwin_thread_doomed_locked(thread);
    darwin_thread *reaper = reaper_take_locked(container, thread);
    // Once it has looked, the thread is no longer one that reaper_take_locked waits for.
    if (!last && reaper == nullptr) {
        process->leaving++;
    }
    pthread_mutex_unlock(&domain->lock);
    pthread_mutex_unlock(&container->lock);
    if (reaper != nullptr) {
        darwin_thread_free(reaper);
        darwin_process_finish(thread, process->reap_status);
    }
    if (last) {
        darwin_process_finish(thread, 0);
    }
    darwin_interp_thread_exit(thread);
    if (thread->running && thread->stack_pages != nullptr) {
        mprotect(thread->stack_pages, DARWIN_PAGE_SIZE, PROT_READ | PROT_WRITE);
        darwin_pages_free(domain, thread->stack_pages, thread->stack_pages_size);
    }
    thread_detach_host(thread);
    pthread_mutex_lock(&container->lock);
    pthread_mutex_lock(&domain->lock);
    bool joinable = thread->joinable;
    if (thread->running) {
        thread->running = false;
        process->running--;
    }
    darwin_thread_charge_locked(thread);
    process->thread_count--;
    process->leaving--;
    if (joinable) {
        thread->exited = true;
    } else {
        thread_unlink_locked(process, thread);
    }
    pthread_cond_broadcast(&domain->cond);
    pthread_mutex_unlock(&domain->lock);
    darwin_reapers_retry_locked(container);
    pthread_cond_broadcast(&container->cond);
    pthread_mutex_unlock(&container->lock);
    if (!joinable) {
        darwin_thread_free(thread);
    }
    pthread_exit(nullptr);
}

static void thread_exit_trampoline(void *argument) {
    thread_exit_on_host_stack(argument);
}

void darwin_thread_exit(void) {
    darwin_thread *thread = darwin_thread_current();
    darwin_call_on_host_stack(thread_exit_trampoline, thread);
    __builtin_unreachable();
}

// MARK: - Borrowed threads

enum : size_t {
    BORROW_HOST_STACK_SIZE = 512 * 1024,
    BORROW_CACHE_SIZE = 8,
    BORROW_DEPTH = 64,
};

static _Atomic uint64_t next_serial = 1;
static pthread_key_t borrow_key;
// The pthread key of darwin_thread_current, which shim entry stubs read directly from the thread's TSD.
uint64_t darwin_thread_key_slot;

// A host thread that runs as threads of processes keeps a record per process, so that its thread-specific data and
// thread-local variables last from one borrowing to the next; the record is linked into its process only while the
// host thread runs as it.
typedef struct {
    darwin_process_ref ref;
    darwin_thread *thread;
    uint64_t used;
} borrow_entry;

typedef struct {
    void *host_stack;
    void *signal_stack;
    borrow_entry entries[BORROW_CACHE_SIZE];
    uint64_t clock;
    // Return addresses of the shim calls that entry stubs adopted the thread for, innermost last.
    uintptr_t returns[BORROW_DEPTH];
    uint32_t depth;
    stack_t outer_altstack;
    // Borrowings of the host thread under way, which allow pthread_kill on a workqueue thread.
    uint32_t killable;
} borrow_state;

static void borrow_state_free(void *raw) {
    borrow_state *state = raw;
    for (size_t index = 0; index < BORROW_CACHE_SIZE; ++index) {
        if (state->entries[index].thread != nullptr) {
            darwin_thread_free(state->entries[index].thread);
        }
    }
    munmap(state->host_stack, BORROW_HOST_STACK_SIZE);
    free(state->signal_stack);
    free(state);
}

static borrow_state *borrow_state_current(void) {
    borrow_state *state = pthread_getspecific(borrow_key);
    if (state == nullptr) {
        state = calloc(1, sizeof(*state));
        state->host_stack =
            mmap(nullptr, BORROW_HOST_STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        state->signal_stack = malloc(DARWIN_SIGNAL_STACK_SIZE);
        pthread_setspecific(borrow_key, state);
    }
    return state;
}

uint64_t darwin_process_serial_next(void) {
    return atomic_fetch_add(&next_serial, 1);
}

darwin_process_ref darwin_context_current(void) {
    darwin_thread *thread = darwin_thread_current();
    if (thread == nullptr) {
        return (darwin_process_ref){0};
    }
    darwin_process *process = thread->process;
    return (darwin_process_ref){.container = process->container, .pid = process->pid, .serial = process->serial};
}

// Lets the current workqueue thread receive pthread_kill, which libpthread refuses for those threads (ENOTSUP) unless
// they allow it; other threads ignore the call. libpthread exports it only privately. Without it, a borrowed workqueue
// thread does not get the runtime signal, so it stops, takes signals and ends only where it looks for requests itself,
// once back from guest code, or in a wait that the runtime hooks or suspends (see attend_locked).
typedef int (*workqueue_setkill)(int enable);
static workqueue_setkill setkill;

static void borrow_killable(borrow_state *state, bool enable) {
    if (setkill == nullptr) {
        return;
    }
    if (enable ? state->killable++ == 0 : state->killable > 0 && --state->killable == 0) {
        setkill(enable);
    }
}

// Links the record of the current host thread for the process `ref` names into it and makes it the current thread.
// Returns nullptr when the process is gone or exiting.
static darwin_thread *borrow_begin(darwin_process_ref ref) {
    darwin_container *container = ref.container;
    if (container == nullptr) {
        return nullptr;
    }
    borrow_state *state = borrow_state_current();
    pthread_mutex_lock(&container->lock);
    darwin_process *process = darwin_process_find_locked(container, ref.pid);
    if (process == nullptr || process->serial != ref.serial || process->domain == nullptr ||
        process->invocation != nullptr) {
        pthread_mutex_unlock(&container->lock);
        return nullptr;
    }
    darwin_domain *domain = process->domain;
    pthread_mutex_lock(&domain->lock);
    if (process->reducer != nullptr) {
        pthread_mutex_unlock(&domain->lock);
        pthread_mutex_unlock(&container->lock);
        return nullptr;
    }
    borrow_entry *entry = nullptr;
    borrow_entry *oldest = &state->entries[0];
    for (size_t index = 0; index < BORROW_CACHE_SIZE; ++index) {
        borrow_entry *candidate = &state->entries[index];
        if (candidate->thread != nullptr && candidate->ref.serial == ref.serial) {
            entry = candidate;
            break;
        }
        if (candidate->used < oldest->used) {
            oldest = candidate;
        }
    }
    if (entry == nullptr) {
        entry = oldest;
        if (entry->thread != nullptr) {
            darwin_thread_free(entry->thread);
        }
        entry->thread = thread_record_create(process);
        entry->ref = ref;
    }
    entry->used = ++state->clock;
    // The record keeps the process from finishing until it is unlinked again.
    darwin_thread *thread = entry->thread;
    thread->process = process;
    thread->borrowed = true;
    thread->next = process->threads;
    process->threads = thread;
    process->thread_count++;
    if (process->main_thread != nullptr) {
        thread->mask = process->main_thread->mask;
    }
    pthread_mutex_unlock(&domain->lock);
    pthread_mutex_unlock(&container->lock);
    thread->pthread = pthread_self();
    // The runtime signal must reach the thread while it runs guest code.
    borrow_killable(state, true);
    darwin_dispatch_thread_start(thread);
    thread->host_stack_low = (uintptr_t)state->host_stack;
    thread->host_stack_top = (uintptr_t)state->host_stack + BORROW_HOST_STACK_SIZE;
    thread->stack_top = (uintptr_t)pthread_get_stackaddr_np(thread->pthread);
    thread->stack_size = pthread_get_stacksize_np(thread->pthread);
    stack_t altstack = {.ss_sp = state->signal_stack, .ss_size = DARWIN_SIGNAL_STACK_SIZE};
    sigaltstack(&altstack, &state->outer_altstack);
    pthread_setspecific(thread_key, thread);
    thread_register(thread);
    if (!darwin_run_acquire(thread)) {
        return nullptr;
    }
    darwin_libc_thread_locale_apply();
    return thread;
}

// Ends the process of the borrowed `thread` in place of `reaper` (see reaper_take_locked). Retiring the record of a
// borrowed thread leaves through its exit point, which is here, so the host thread goes on as if it left the process.
static void borrow_reap(darwin_thread *thread, darwin_thread *reaper) {
    darwin_thread_free(reaper);
    void *exit_point = thread->exit_point;
    struct __darwin_pthread_handler_rec *exit_cleanup = thread->exit_cleanup;
    jmp_buf finished;
    thread->exit_point = &finished;
    thread->exit_cleanup = pthread_self()->__cleanup_stack;
    if (setjmp(finished) == 0) {
        darwin_process_finish(thread, thread->process->reap_status);
    }
    thread->exit_point = exit_point;
    thread->exit_cleanup = exit_cleanup;
}

// Unlinks the borrowed record of the current host thread from its process, unless the process already did when it
// retired the thread.
static void borrow_end(darwin_thread *thread) {
    darwin_thread_drop_held(thread);
    darwin_libc_thread_locale_release();
    darwin_process *process = thread->process;
    if (process != nullptr) {
        darwin_domain *domain = process->domain;
        darwin_container *container = process->container;
        pthread_mutex_lock(&container->lock);
        pthread_mutex_lock(&domain->lock);
        darwin_thread *reaper = reaper_take_locked(container, thread);
        if (reaper == nullptr) {
            darwin_thread_charge_locked(thread);
            darwin_thread_unlink_locked(thread);
            pthread_cond_broadcast(&domain->cond);
        }
        pthread_mutex_unlock(&domain->lock);
        if (reaper == nullptr) {
            darwin_reapers_retry_locked(container);
            pthread_cond_broadcast(&container->cond);
        }
        pthread_mutex_unlock(&container->lock);
        if (reaper != nullptr) {
            borrow_reap(thread, reaper);
        }
    }
    thread_unregister(thread);
    thread->exit_point = nullptr;
    pthread_setspecific(thread_key, nullptr);
    borrow_state *state = pthread_getspecific(borrow_key);
    borrow_killable(state, false);
    if ((state->outer_altstack.ss_flags & SS_DISABLE) != 0) {
        stack_t disabled = {.ss_flags = SS_DISABLE};
        sigaltstack(&disabled, nullptr);
    } else {
        sigaltstack(&state->outer_altstack, nullptr);
    }
}

void darwin_thread_exit_if_doomed(void) {
    darwin_thread *thread = darwin_thread_current();
    darwin_domain *domain = thread->process->domain;
    pthread_mutex_lock(&domain->lock);
    bool doomed = darwin_thread_doomed_locked(thread);
    pthread_mutex_unlock(&domain->lock);
    if (doomed) {
        darwin_thread_exit();
    }
}

bool darwin_context_run(darwin_process_ref context, void (*function)(void *), void *argument) {
    darwin_thread *outer = darwin_thread_current();
    if (outer != nullptr && outer->process->serial == context.serial) {
        // A thread of a process that ends runs no more of its code, such as the work of a synchronous dispatch that it
        // waited for in host code; it ends once back in its own code. Otherwise it stops or takes signals before it
        // enters guest code, as it would on its way back to it.
        darwin_domain *domain = outer->process->domain;
        pthread_mutex_lock(&domain->lock);
        bool doomed = darwin_thread_doomed_locked(outer);
        bool pending = darwin_thread_held_locked(outer) || darwin_signals_deliverable(outer) != 0;
        pthread_mutex_unlock(&domain->lock);
        if (doomed) {
            return false;
        }
        if (pending) {
            darwin_signals_deliver();
        }
        void *enclosing = outer->exit_point;
        struct __darwin_pthread_handler_rec *enclosing_cleanup = outer->exit_cleanup;
        jmp_buf exit_buffer;
        outer->exit_point = &exit_buffer;
        outer->exit_cleanup = pthread_self()->__cleanup_stack;
        if (setjmp(exit_buffer) == 0) {
            function(argument);
        }
        outer->exit_point = enclosing;
        outer->exit_cleanup = enclosing_cleanup;
        return true;
    }
    if (outer != nullptr) {
        thread_unregister(outer);
        pthread_setspecific(thread_key, nullptr);
    }
    locale_t outer_locale = uselocale(LC_GLOBAL_LOCALE);
    darwin_thread *thread = borrow_begin(context);
    bool ran = thread != nullptr;
    if (ran) {
        jmp_buf exit_buffer;
        thread->exit_point = &exit_buffer;
        thread->exit_cleanup = pthread_self()->__cleanup_stack;
        if (setjmp(exit_buffer) == 0) {
            function(argument);
            darwin_libc_thread_cleanup();
        }
        borrow_end(thread);
    } else if (darwin_thread_current() != nullptr) {
        borrow_end(darwin_thread_current());
    }
    uselocale(outer_locale);
    if (outer != nullptr) {
        pthread_setspecific(thread_key, outer);
        thread_register(outer);
    }
    return ran;
}

static darwin_process_ref resident_user;
static os_unfair_lock resident_lock = OS_UNFAIR_LOCK_INIT;

void darwin_context_note_resident_user(void) {
    darwin_process_ref ref = darwin_context_current();
    os_unfair_lock_lock(&resident_lock);
    resident_user = ref;
    os_unfair_lock_unlock(&resident_lock);
}

// The process that guest code at `caller`, running on a host thread of no process, belongs to: the one whose queue
// the host thread runs a work item of, the one that holds the image of the code, the one the host thread last ran as,
// or the one that last loaded resident images.
static darwin_process_ref adopt_target(uintptr_t caller) {
    darwin_process_ref queue = darwin_dispatch_queue_process();
    if (queue.container != nullptr) {
        return queue;
    }
    darwin_image *image = caller == 0 ? nullptr : darwin_image_find_global(caller);
    if (image != nullptr && image->tier != DARWIN_IMAGE_RESIDENT) {
        darwin_domain *domain = image->tier == DARWIN_IMAGE_POOLED ? image->lease : image->domain;
        if (domain != nullptr) {
            pthread_mutex_lock(&domain->lock);
            darwin_process *owner = domain->owner;
            darwin_process_ref ref = owner == nullptr ? (darwin_process_ref){0}
                                                      : (darwin_process_ref){.container = owner->container,
                                                                             .pid = owner->pid,
                                                                             .serial = owner->serial};
            pthread_mutex_unlock(&domain->lock);
            if (ref.container != nullptr) {
                return ref;
            }
        }
    }
    borrow_state *state = pthread_getspecific(borrow_key);
    borrow_entry *latest = nullptr;
    for (size_t index = 0; state != nullptr && index < BORROW_CACHE_SIZE; ++index) {
        if (state->entries[index].thread != nullptr && (latest == nullptr || state->entries[index].used > latest->used)) {
            latest = &state->entries[index];
        }
    }
    if (latest != nullptr) {
        return latest->ref;
    }
    os_unfair_lock_lock(&resident_lock);
    darwin_process_ref ref = resident_user;
    os_unfair_lock_unlock(&resident_lock);
    return ref;
}

darwin_process_ref darwin_code_process(uintptr_t code) {
    uintptr_t address = darwin_guest_address(code);
    if (darwin_image_find_global(address) == nullptr) {
        return (darwin_process_ref){0};
    }
    return adopt_target(address);
}

darwin_thread *darwin_adopt_record(uintptr_t caller) {
    darwin_process_ref ref = adopt_target(caller);
    if (ref.container == nullptr) {
        return nullptr;
    }
    borrow_state *state = borrow_state_current();
    borrow_entry *entry = nullptr;
    borrow_entry *oldest = &state->entries[0];
    for (size_t index = 0; index < BORROW_CACHE_SIZE; ++index) {
        borrow_entry *candidate = &state->entries[index];
        if (candidate->thread != nullptr && candidate->ref.serial == ref.serial) {
            entry = candidate;
            break;
        }
        if (candidate->used < oldest->used) {
            oldest = candidate;
        }
    }
    pthread_mutex_lock(&ref.container->lock);
    darwin_process *process = darwin_process_find_locked(ref.container, ref.pid);
    if (process == nullptr || process->serial != ref.serial || process->domain == nullptr) {
        pthread_mutex_unlock(&ref.container->lock);
        return nullptr;
    }
    if (entry == nullptr) {
        entry = oldest;
        if (entry->thread != nullptr) {
            darwin_thread_free(entry->thread);
        }
        entry->thread = thread_record_create(process);
        entry->ref = ref;
    }
    entry->thread->process = process;
    entry->used = ++state->clock;
    pthread_mutex_unlock(&ref.container->lock);
    return entry->thread;
}

bool darwin_context_enter(darwin_process_ref ref) {
    if (darwin_thread_current() != nullptr) {
        return false;
    }
    if (borrow_begin(ref) != nullptr) {
        return true;
    }
    if (darwin_thread_current() != nullptr) {
        borrow_end(darwin_thread_current());
    }
    return false;
}

void darwin_context_leave(void) {
    darwin_thread *thread = darwin_thread_current();
    if (thread != nullptr && thread->borrowed) {
        darwin_libc_thread_cleanup();
        borrow_end(thread);
    }
}

// Called by the shim entry stub when guest code calls into the runtime on a host thread that is no thread of a
// process. Returns false when no process can be found, and the call then runs without one.
// `frame` is the caller's frame record, whose return address is that of the interpreted guest code when the caller is
// the interpreter's native call.
bool darwin_adopt_enter(uintptr_t return_address, const uintptr_t *frame) {
    darwin_process_ref ref = adopt_target(darwin_interp_return_address(return_address) ? frame[1] : return_address);
    darwin_thread *thread = borrow_begin(ref);
    if (thread == nullptr) {
        if (darwin_thread_current() != nullptr) {
            borrow_end(darwin_thread_current());
        }
        return false;
    }
    borrow_state *state = pthread_getspecific(borrow_key);
    state->returns[state->depth++] = return_address;
    return true;
}

uintptr_t darwin_adopt_leave(void) {
    borrow_state *state = pthread_getspecific(borrow_key);
    uintptr_t return_address = state->returns[--state->depth];
    darwin_thread *thread = darwin_thread_current();
    if (thread != nullptr) {
        darwin_libc_thread_cleanup();
        borrow_end(thread);
    }
    return return_address;
}

// A borrowed thread that exits outside darwin_context_run has no frame to return to: guest frames of an entry stub's
// call lie between it and the host code that called the guest. It leaves its process and parks.
[[noreturn]] static void borrow_park(darwin_thread *thread) {
    borrow_end(thread);
    for (;;) {
        pause();
    }
}

typedef struct {
    void (^block)(void);
} wrapped_block;

static void wrapped_block_invoke(void *argument) {
    darwin_guest_call_block(((wrapped_block *)argument)->block);
}

void *darwin_context_wrap_block(const void *raw) {
    void (^block)(void) = (void (^)(void))raw;
    darwin_process_ref context = darwin_context_current();
    if (context.container == nullptr) {
        return Block_copy(block);
    }
    void (^copy)(void) = Block_copy(block);
    void (^wrapper)(void) = ^{
        wrapped_block request = {.block = copy};
        darwin_context_run(context, wrapped_block_invoke, &request);
    };
    void (^result)(void) = Block_copy(wrapper);
    // The wrapper's copy retained the captured block.
    Block_release(copy);
    return result;
}

// MARK: - Ticker

static void *ticker_main(void *argument) {
    darwin_container *container = argument;
    pthread_mutex_lock(&container->lock);
    while (!container->ticker_stopping) {
        uint64_t now = darwin_monotonic_ns();
        uint64_t next = darwin_alarms_fire_locked(container, now);
        // The earliest time a thread is to be looked at again.
        uint64_t outstanding = 0;
        for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
            darwin_domain *domain = process->domain;
            if (process->state != DARWIN_PROCESS_RUNNING || domain == nullptr) {
                continue;
            }
            pthread_mutex_lock(&domain->lock);
            for (darwin_thread *thread = process->threads; thread != nullptr; thread = thread->next) {
                bool doomed = darwin_thread_doomed_locked(thread);
                bool pending =
                    doomed || darwin_thread_held_locked(thread) || darwin_signals_deliverable(thread) != 0;
                // Threads that wait in the runtime are woken there, and suspended or hooked ones are looked at
                // again when the process continues or their wait returns.
                if (!pending || thread->suspended || thread_hooked(thread) ||
                    (!thread->running && (!doomed || atomic_load_explicit(&thread->blocked, memory_order_relaxed)))) {
                    thread->attend_at = 0;
                    thread->attend_delay = 0;
                    continue;
                }
                if (thread->attend_at <= now) {
                    if (!attend_locked(thread)) {
                        continue;
                    }
                    thread->attend_delay = thread->attend_delay == 0 ? TICKER_RETRY_NS
                                           : thread->attend_delay >= TICKER_RETRY_MAX_NS / 2
                                               ? TICKER_RETRY_MAX_NS
                                               : thread->attend_delay * 2;
                    thread->attend_at = now + thread->attend_delay;
                }
                outstanding = outstanding == 0 || thread->attend_at < outstanding ? thread->attend_at : outstanding;
            }
            pthread_mutex_unlock(&domain->lock);
        }
        if (outstanding != 0) {
            next = next == 0 || next > outstanding ? outstanding : next;
        }
        pthread_mutex_unlock(&container->lock);
        if (next == 0) {
            semaphore_wait(container->ticker_semaphore);
        } else {
            uint64_t delay = next > now ? next - now : 0;
            semaphore_timedwait(container->ticker_semaphore,
                                (mach_timespec_t){.tv_sec = (unsigned int)(delay / 1000000000),
                                                  .tv_nsec = (clock_res_t)(delay % 1000000000)});
        }
        pthread_mutex_lock(&container->lock);
    }
    pthread_mutex_unlock(&container->lock);
    return nullptr;
}

void darwin_ticker_notify_locked(darwin_container *container) {
    if (!container->ticker_started) {
        container->ticker_started = true;
        pthread_attr_t attributes;
        pthread_attr_init(&attributes);
        pthread_create(&container->ticker, &attributes, ticker_main, container);
        pthread_attr_destroy(&attributes);
    }
    semaphore_signal(container->ticker_semaphore);
}

void darwin_ticker_wake(darwin_container *container) {
    semaphore_signal(container->ticker_semaphore);
}

void darwin_ticker_notify(darwin_container *container) {
    pthread_mutex_lock(&container->lock);
    darwin_ticker_notify_locked(container);
    pthread_mutex_unlock(&container->lock);
}

void darwin_ticker_stop(darwin_container *container) {
    pthread_mutex_lock(&container->lock);
    bool started = container->ticker_started;
    container->ticker_stopping = true;
    semaphore_signal(container->ticker_semaphore);
    pthread_mutex_unlock(&container->lock);
    if (started) {
        pthread_join(container->ticker, nullptr);
    }
}

// MARK: - Runtime signal

static void redirect_to_host(ucontext_t *context, darwin_thread *thread, void (*function)(void)) {
    context->uc_mcontext->__ss.__sp = thread->host_stack_top;
    context->uc_mcontext->__ss.__fp = 0;
    context->uc_mcontext->__ss.__lr = 0;
    context->uc_mcontext->__ss.__pc = (uint64_t)(uintptr_t)function;
}

// The bounds of the stack of the thread that `address` is in, its guest stack or its host stack.
static bool stack_bounds(const darwin_thread *thread, uintptr_t address, uintptr_t *low, uintptr_t *top) {
    uintptr_t guest_low = thread->stack_top - thread->stack_size;
    if (address >= guest_low && address < thread->stack_top) {
        *low = guest_low;
        *top = thread->stack_top;
        return true;
    }
    if (address >= thread->host_stack_low && address < thread->host_stack_top) {
        *low = thread->host_stack_low;
        *top = thread->host_stack_top;
        return true;
    }
    return false;
}

// The handlers are those of live frames, newest first, which may lie on either stack of the thread: host code that
// waits on the host stack may run a signal handler on the guest stack, say. The newest handler on the target stack at
// or above `sp` is of a frame that stays, as are those older than it. Of the newer ones, those on the target stack are
// below `sp`, so of frames that the jump leaves, and those on the other stack are taken to be: frames there that stay
// would be between the target and that handler, and would have called back to the target stack to set it, which host
// code that pushes handlers does not do. Dropping the handler of a frame that stays loses only that handler, which a
// pop there restores past.
void darwin_cleanup_leave(darwin_thread *thread, uintptr_t sp) {
    uintptr_t low;
    uintptr_t top;
    if (!stack_bounds(thread, sp, &low, &top)) {
        return;
    }
    struct __darwin_pthread_handler_rec **link = &pthread_self()->__cleanup_stack;
    while (*link != nullptr) {
        uintptr_t record = (uintptr_t)*link;
        uintptr_t record_low;
        uintptr_t record_top;
        if (record >= sp && record < top) {
            break;
        }
        if ((record >= low && record < sp) || stack_bounds(thread, record, &record_low, &record_top)) {
            *link = (*link)->__next;
        } else {
            link = &(*link)->__next;
        }
    }
}

static void redirect_to_delivery(ucontext_t *context, darwin_thread *thread) {
    struct __darwin_arm_thread_state64 *state = &context->uc_mcontext->__ss;
    uintptr_t frame_address = (state->__sp - DARWIN_RED_ZONE - sizeof(darwin_async_frame)) & ~(uintptr_t)15;
    darwin_async_frame *frame = (darwin_async_frame *)frame_address;
    frame->thread_state = *state;
    frame->neon_state = context->uc_mcontext->__ns;
    atomic_store(&thread->interrupted, &frame->thread_state);
    state->__x[0] = frame_address;
    state->__lr = state->__pc;
    state->__sp = frame_address;
    state->__pc = (uint64_t)(uintptr_t)darwin_async_entry;
}

// MARK: - Waits in host system calls

// Guest code waits in host system calls when it calls host libraries, which the runtime signal cannot interrupt as it
// does guest code: those libraries are shared by every process and by the app, and outlive the process, so the thread
// may be stopped, ended or made to run handlers in them only where they hold nothing. A real kernel ends a process
// with its whole address space and needs no such care. Which waits qualify follows from the kernel interface:
//
// - Event waits, which wait for something to happen and hold nothing that is handed to them meanwhile: condition
//   variables, Mach semaphores, sleeps, descriptors (read, recv, accept, connect, select, poll, kevent), wait4,
//   sigsuspend, and mach_msg that only receives, on a port set, as run loops do. These qualify whatever host code
//   called them.
// - Lock and reply waits: ulock, psynch mutexes and rwlocks, mach_msg that sends or receives on a single port. Host
//   code holds locks, dispatch_once and queue ownership across these, and leaves records of the waiter on its stack,
//   so they qualify only when guest code waits there itself, through the kernel interface libraries alone.
// - Other system calls do not qualify: host code may make them holding anything.
//
// A system call qualifies while it waits: right after its instruction with the result of an interruption, or at its
// instruction if the kernel restarts it there (see kernel_restarts). One that completed has handed its result to host
// code. A thread that ends after its psynch_cvwait was interrupted skips the accounting libpthread does for the
// condition variable on the way back, which then counts a waiter that is gone: later signals of it may wake nobody,
// and broadcasts make a system call they need not.

enum : uint32_t {
    INSTRUCTION_SVC_SYSCALL = 0xD4001001,
    HOST_FRAME_LIMIT = 256,
    CARRY_FLAG = 1u << 29,
    NZCV_MASK = 0xFu << 28,
};

enum : int64_t {
    TRAP_MACH_MSG = -31,
    TRAP_MACH_MSG_OVERWRITE = -32,
    TRAP_SEMAPHORE_WAIT = -36,
    TRAP_SEMAPHORE_WAIT_SIGNAL = -37,
    TRAP_SEMAPHORE_TIMEDWAIT = -38,
    TRAP_SEMAPHORE_TIMEDWAIT_SIGNAL = -39,
    TRAP_MACH_MSG2 = -47,
    // mach_msg2 options.
    MSG2_SEND = 1,
    MSG2_RECEIVE = 2,
};

typedef enum {
    WAIT_NONE,
    WAIT_EVENT,
    WAIT_LOCK,
} wait_kind;

extern const uint32_t darwin_host_call_return[];
extern const uint32_t darwin_guest_call_return[];

typedef struct {
    uintptr_t start;
    size_t size;
} code_range;

// The code of the runtime itself, which may hold runtime locks wherever it runs, and of the kernel interface libraries.
static code_range runtime_text;
static code_range kernel_interface_text[3];

static bool range_contains(code_range range, uintptr_t address) {
    return address - range.start < range.size;
}

static bool kernel_interface_code(uintptr_t address) {
    for (size_t index = 0; index < sizeof(kernel_interface_text) / sizeof(kernel_interface_text[0]); ++index) {
        if (range_contains(kernel_interface_text[index], address)) {
            return true;
        }
    }
    return false;
}

static code_range image_text(const void *symbol) {
    Dl_info info;
    unsigned long size = 0;
    if (dladdr(symbol, &info) == 0) {
        return (code_range){0};
    }
    uintptr_t start = (uintptr_t)getsegmentdata(info.dli_fbase, "__TEXT", &size);
    return (code_range){start, size};
}

static wait_kind bsd_wait_kind(int64_t number) {
    switch (number) {
    case SYS_write:
    case SYS_write_nocancel:
    case SYS_writev:
    case SYS_writev_nocancel:
    case SYS_pwrite:
    case SYS_pwrite_nocancel:
    case SYS_pwritev:
    case SYS_pwritev_nocancel:
    case SYS_sendto:
    case SYS_sendto_nocancel:
    case SYS_sendmsg:
    case SYS_sendmsg_nocancel:
    case SYS_read:
    case SYS_read_nocancel:
    case SYS_readv:
    case SYS_readv_nocancel:
    case SYS_pread:
    case SYS_pread_nocancel:
    case SYS_preadv:
    case SYS_preadv_nocancel:
    case SYS_recvfrom:
    case SYS_recvfrom_nocancel:
    case SYS_recvmsg:
    case SYS_recvmsg_nocancel:
    case SYS_accept:
    case SYS_accept_nocancel:
    case SYS_connect:
    case SYS_connect_nocancel:
    case SYS_select:
    case SYS_select_nocancel:
    case SYS_pselect:
    case SYS_pselect_nocancel:
    case SYS_poll:
    case SYS_poll_nocancel:
    case SYS_kevent:
    case SYS_kevent64:
    case SYS_kevent_qos:
    case SYS_kevent_id:
    case SYS_wait4:
    case SYS_wait4_nocancel:
    case SYS_waitid:
    case SYS_waitid_nocancel:
    case SYS_sigsuspend:
    case SYS_sigsuspend_nocancel:
    case SYS___sigwait:
    case SYS___sigwait_nocancel:
    case SYS___semwait_signal:
    case SYS___semwait_signal_nocancel:
    case SYS_psynch_cvwait:
        return WAIT_EVENT;
    case SYS_ulock_wait:
    case SYS_ulock_wait2:
    case SYS_psynch_mutexwait:
    case SYS_psynch_rw_rdlock:
    case SYS_psynch_rw_wrlock:
        return WAIT_LOCK;
    default:
        return WAIT_NONE;
    }
}

// Whether the kernel restarts the call after a signal whose handler asks for it, as the runtime signal's does: reads
// and writes, of descriptors and sockets, accept and waits for children. At its instruction, such a call is the same
// wait whether the thread is yet to enter it or to enter it again. The kernel ends the others with an interruption
// instead, and a thread at their instruction has not entered the wait, which may do more than wait as it enters:
// psynch_cvwait releases the mutex of the condition variable there, which its other waiters wait for, and kevent
// applies its changes.
static bool kernel_restarts(int64_t number) {
    switch (number) {
    case SYS_read:
    case SYS_read_nocancel:
    case SYS_readv:
    case SYS_readv_nocancel:
    case SYS_pread:
    case SYS_pread_nocancel:
    case SYS_preadv:
    case SYS_preadv_nocancel:
    case SYS_write:
    case SYS_write_nocancel:
    case SYS_writev:
    case SYS_writev_nocancel:
    case SYS_pwrite:
    case SYS_pwrite_nocancel:
    case SYS_pwritev:
    case SYS_pwritev_nocancel:
    case SYS_recvfrom:
    case SYS_recvfrom_nocancel:
    case SYS_recvmsg:
    case SYS_recvmsg_nocancel:
    case SYS_sendto:
    case SYS_sendto_nocancel:
    case SYS_sendmsg:
    case SYS_sendmsg_nocancel:
    case SYS_accept:
    case SYS_accept_nocancel:
    case SYS_wait4:
    case SYS_wait4_nocancel:
    case SYS_waitid:
    case SYS_waitid_nocancel:
        return true;
    default:
        return false;
    }
}

// The trap rather than mach_port_type, which may fall back to a MIG request: the runtime signal handler asks this of
// a thread that may have been waiting for a reply on its MIG reply port, whose reply a request of the handler's would
// take.
static bool port_set(mach_port_name_t name) {
    mach_port_type_t type = 0;
    return _kernelrpc_mach_port_type_trap(mach_task_self(), name, &type) == KERN_SUCCESS &&
           (type & MACH_PORT_TYPE_PORT_SET) != 0;
}

static wait_kind system_call_wait_kind(const struct __darwin_arm_thread_state64 *state, bool completed) {
    int64_t number = (int64_t)state->__x[16];
    uint64_t result = state->__x[0];
    if (number > 0) {
        wait_kind kind = bsd_wait_kind(number);
        if (kind == WAIT_NONE || !completed) {
            return kind;
        }
        // ulock reports errors as other calls do, or as negative results with ULF_NO_ERRNO.
        bool carry = (state->__cpsr & CARRY_FLAG) != 0;
        if (number == SYS_ulock_wait || number == SYS_ulock_wait2) {
            return (carry ? result == EINTR : (int64_t)result == -EINTR) ? kind : WAIT_NONE;
        }
        // psynch reports flags above the error number.
        return carry && (result & 0xff) == EINTR ? kind : WAIT_NONE;
    }
    switch (number) {
    case TRAP_SEMAPHORE_WAIT:
    case TRAP_SEMAPHORE_WAIT_SIGNAL:
    case TRAP_SEMAPHORE_TIMEDWAIT:
    case TRAP_SEMAPHORE_TIMEDWAIT_SIGNAL:
        return !completed || result == KERN_ABORTED ? WAIT_EVENT : WAIT_NONE;
    case TRAP_MACH_MSG:
    case TRAP_MACH_MSG_OVERWRITE:
    case TRAP_MACH_MSG2: {
        if (completed && result != MACH_RCV_INTERRUPTED && result != MACH_SEND_INTERRUPTED) {
            return WAIT_NONE;
        }
        uint64_t options = state->__x[1];
        mach_port_name_t receive = number == TRAP_MACH_MSG2 ? (mach_port_name_t)(state->__x[5] >> 32)
                                                            : (mach_port_name_t)state->__x[4];
        bool receive_only = (options & MSG2_SEND) == 0 && (options & MSG2_RECEIVE) != 0;
        return receive_only && port_set(receive) ? WAIT_EVENT : WAIT_LOCK;
    }
    default:
        return WAIT_NONE;
    }
}

static bool frame_readable(const darwin_thread *thread, uintptr_t frame) {
    uintptr_t low;
    uintptr_t top;
    bool shadow = thread == darwin_thread_current() ? darwin_interp_shadow_frame(frame)
                                                    : darwin_interp_thread_shadow_frame(thread, frame);
    return (frame & 7) == 0 && ((stack_bounds(thread, frame, &low, &top) && frame + 16 <= top) || shadow);
}

typedef enum {
    // Not in a system call that host code made for guest code.
    HOST_WAIT_NONE,
    // In one that does not qualify.
    HOST_WAIT_OTHER,
    HOST_WAIT_QUALIFIES,
} host_wait;

// Where the thread is in a system call made for guest code: the frames from it lead to guest code (or to runtime code
// that called guest code, or to darwin_host_call) through host code. It qualifies as a wait if host code alone is in
// between, which for a lock or reply wait is the kernel interface libraries; runtime code in between may hold runtime
// locks, except the code that darwin_host_call runs.
//
// `blocked` is for the state of a suspended thread, which may still wait in the kernel after its instruction.
static host_wait host_wait_of(darwin_thread *thread, const struct __darwin_arm_thread_state64 *state, bool blocked) {
    uintptr_t pc = darwin_strip_code((uintptr_t)state->__pc);
    if (range_contains(runtime_text, pc) || darwin_exec_code(pc)) {
        return HOST_WAIT_NONE;
    }
    bool at = *(const uint32_t *)pc == INSTRUCTION_SVC_SYSCALL;
    if (at ? !kernel_restarts((int64_t)state->__x[16])
           : (pc & (DARWIN_PAGE_SIZE - 1)) == 0 || *(const uint32_t *)(pc - 4) != INSTRUCTION_SVC_SYSCALL) {
        return HOST_WAIT_NONE;
    }
    wait_kind kind = system_call_wait_kind(state, !at && !blocked);
    // System call stubs are leaf functions, so the link register leads to their caller.
    uintptr_t address = darwin_strip_code((uintptr_t)state->__lr);
    uintptr_t frame = (uintptr_t)state->__fp;
    bool runtime = false;
    bool mixed = false;
    bool kernel_interface = true;
    for (uint32_t depth = 0; depth < HOST_FRAME_LIMIT; ++depth) {
        if (address == (uintptr_t)darwin_host_call_return) {
            return !mixed && (kind == WAIT_EVENT || (kind == WAIT_LOCK && kernel_interface)) ? HOST_WAIT_QUALIFIES
                                                                                          : HOST_WAIT_OTHER;
        }
        if (darwin_exec_contains(address) || darwin_interp_return_address(address) ||
            address == (uintptr_t)darwin_guest_call_return) {
            return !runtime && (kind == WAIT_EVENT || (kind == WAIT_LOCK && kernel_interface)) ? HOST_WAIT_QUALIFIES
                                                                                            : HOST_WAIT_OTHER;
        }
        if (range_contains(runtime_text, address)) {
            runtime = true;
        } else if (runtime) {
            mixed = true;
        } else if (!kernel_interface_code(address)) {
            kernel_interface = false;
        }
        if (!frame_readable(thread, frame)) {
            return HOST_WAIT_NONE;
        }
        const uintptr_t *record = (const uintptr_t *)frame;
        address = darwin_strip_code(record[1]);
        frame = record[0];
    }
    return HOST_WAIT_NONE;
}

// MARK: - Attention

// A thread that is to stop, end or take a signal learns it from the runtime signal, which acts where the thread holds
// nothing (see runtime_handler). Sent blindly, the signal would interrupt waits in host system calls that should go
// on: a stopped thread's, which a real kernel leaves alone, and waits that do not qualify, which host code retries
// after every interruption while the runtime asks again and again. The runtime looks at the thread first, suspended:
//
// - Waiting where it qualifies, a thread of a process that job control stops stays suspended and stops running, so
//   that its wait goes on as in a real kernel, unless another member of its domain may need the domain: the wait may
//   write to memory that switching the domain replaces. Otherwise the signal acts there.
// - Waiting in another system call, the thread returns from it through a hook (darwin_wait_hooks) instead, which has
//   the runtime look at it again and then resumes the code that made the call as the call left it; nothing interrupts
//   the wait, which ends before the thread runs guest code.
// - Elsewhere the thread gets the signal, which acts in guest code; in host or runtime code it does not, and the
//   ticker repeats it, backing off: such a thread soon returns to guest code or waits.
//
// Calls that enter guest code from host code (darwin_context_run) and host calls that return to it (the shims of
// synchronous dispatch) look for requests themselves.
//
// Hooking sets the pc of a thread of the own task with thread_set_state. XNU allows that to ordinary apps, whose task
// has IPC_SPACE_POLICY_DEFAULT (xnu-12377.121.6 osfmk/kern/thread_act.c:110-205, thread_set_state_allowed). Tasks
// whose policy is IPC_POLICY_ENHANCED_V1 or above (osfmk/ipc/ipc_policy.c:131-137), which the hardened-process and
// platform-restrictions entitlements give from xnu-10002 and xnu-11215 on, take a kGUARD_EXC_THREAD_SET_STATE guard
// exception for any change of pc or lr instead, so the host app must not carry those entitlements. The pc is unsigned,
// which only an arm64 process takes: an arm64e kernel authenticates it and poisons it when that fails, and the thread
// faults once resumed. Read from the XNU source; not tried on a device.

extern const uint8_t darwin_wait_hooks[];
[[noreturn]] void darwin_wait_resume(darwin_async_frame *frame);

enum : size_t {
    HOOK_SLOTS = 512,
    // The layout of darwin_wait_hooks: an entry per slot, where the thread returns `HOOK_RETURN` bytes in, or one
    // instruction earlier when the kernel restarts the call; and where the entry calls the common code from.
    HOOK_ENTRY_SIZE = 64,
    HOOK_RETURN = 4,
    HOOK_CALLED_ON_RETURN = 20,
    HOOK_CALLED_ON_RESTART = 36,
};

// A slot names its thread while the thread is hooked. Only the thread itself, back from its call, clears it, and
// touches nothing else of the thread's: its record is the process's.
typedef struct {
    _Atomic(darwin_thread *) thread;
    uintptr_t pc;
    darwin_container *container;
} hook_slot;

static hook_slot hook_slots[HOOK_SLOTS];

static uint32_t hook_claim(darwin_thread *thread) {
    for (uint32_t index = 0; index < HOOK_SLOTS; ++index) {
        darwin_thread *expected = nullptr;
        if (atomic_compare_exchange_strong_explicit(&hook_slots[index].thread, &expected, thread, memory_order_acquire,
                                                    memory_order_relaxed)) {
            return index + 1;
        }
    }
    return 0;
}

// Called with the domain lock held.
static bool thread_hooked(const darwin_thread *thread) {
    return thread->hook != 0 &&
           atomic_load_explicit(&hook_slots[thread->hook - 1].thread, memory_order_acquire) == thread;
}

static bool after_system_call(uintptr_t pc) {
    return (pc & (DARWIN_PAGE_SIZE - 1)) != 0 && *(const uint32_t *)(pc - 4) == INSTRUCTION_SVC_SYSCALL;
}

// Returns whether the thread got the runtime signal, which may not act where the thread is. Called with the domain
// lock held.
static bool attend_locked(darwin_thread *thread) {
    if (thread->pthread == nullptr || thread->suspended || thread_hooked(thread)) {
        return false;
    }
    if (pthread_equal(thread->pthread, pthread_self())) {
        pthread_kill(thread->pthread, DARWIN_SIGNAL_RUNTIME);
        return true;
    }
    // Looking at the thread takes MIG requests, which the ticker makes instead.
    darwin_thread *current = darwin_thread_current();
    if (current != nullptr && current->handling) {
        return true;
    }
    // Nothing here may allocate or lock: the suspended thread may hold the lock.
    mach_port_t port = pthread_mach_thread_np(thread->pthread);
    if (thread_suspend(port) == KERN_SUCCESS) {
        struct __darwin_arm_thread_state64 state;
        mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
        if (thread_get_state(port, ARM_THREAD_STATE64, (thread_state_t)&state, &count) == KERN_SUCCESS) {
            uintptr_t pc = darwin_strip_code((uintptr_t)state.__pc);
            host_wait wait = !darwin_exec_contains(pc) && after_system_call(pc) ? host_wait_of(thread, &state, true)
                                                                                : HOST_WAIT_NONE;
            darwin_process *process = thread->process;
            // A workqueue thread that cannot take the runtime signal cannot be resumed through it either.
            if (wait == HOST_WAIT_OTHER && (setkill != nullptr || !thread->borrowed)) {
                uint32_t hook = hook_claim(thread);
                if (hook != 0) {
                    hook_slot *slot = &hook_slots[hook - 1];
                    slot->pc = (uintptr_t)state.__pc;
                    slot->container = process->container;
                    state.__pc = (uint64_t)(uintptr_t)(darwin_wait_hooks + (hook - 1) * HOOK_ENTRY_SIZE + HOOK_RETURN);
                    if (thread_set_state(port, ARM_THREAD_STATE64, (thread_state_t)&state, count) == KERN_SUCCESS) {
                        thread->hook = hook;
                        thread_resume(port);
                        return false;
                    }
                    atomic_store_explicit(&slot->thread, nullptr, memory_order_release);
                }
            } else if (wait == HOST_WAIT_QUALIFIES) {
                if (process->stopped && !darwin_thread_doomed_locked(thread) && process->domain->members == 1) {
                    thread->suspended = true;
                    if (thread->running) {
                        thread->running = false;
                        process->running--;
                    }
                    pthread_cond_broadcast(&process->domain->cond);
                    return false;
                }
            }
        }
        thread_resume(port);
    }
    pthread_kill(thread->pthread, DARWIN_SIGNAL_RUNTIME);
    return true;
}

void darwin_thread_continue_locked(darwin_thread *thread) {
    if (thread->suspended) {
        thread->suspended = false;
        thread->running = true;
        thread->process->running++;
        thread_resume(pthread_mach_thread_np(thread->pthread));
    }
}

// A thread back from a hooked call resumes through the runtime signal, whose return restores every register from the
// frame; the request rides in a thread-specific value, which the handler reads before anything else.
typedef struct {
    darwin_async_frame *frame;
    sigset_t mask;
} resume_request;

static pthread_key_t resume_key;

[[noreturn]] static void wait_resume(darwin_async_frame *frame) {
    resume_request request = {.frame = frame};
    sigset_t runtime;
    sigemptyset(&runtime);
    sigaddset(&runtime, DARWIN_SIGNAL_RUNTIME);
    pthread_sigmask(SIG_UNBLOCK, &runtime, &request.mask);
    pthread_setspecific(resume_key, &request);
    pthread_kill(pthread_self(), DARWIN_SIGNAL_RUNTIME);
    // Hooks leave alone threads that cannot take the signal (see attend_locked), so this is not reached; were it,
    // the thread would resume with all but one scratch register.
    pthread_setspecific(resume_key, nullptr);
    pthread_sigmask(SIG_SETMASK, &request.mask, nullptr);
    darwin_wait_resume(frame);
}

static void wait_restore(ucontext_t *context, const resume_request *request) {
    struct __darwin_arm_thread_state64 *state = &context->uc_mcontext->__ss;
    uint32_t cpsr = state->__cpsr;
    uint32_t pad = state->__pad;
    *state = request->frame->thread_state;
    state->__cpsr = (cpsr & ~NZCV_MASK) | (request->frame->thread_state.__cpsr & NZCV_MASK);
    state->__pad = pad;
    context->uc_mcontext->__ns = request->frame->neon_state;
    context->uc_sigmask = request->mask;
}

// Called by darwin_wait_hooks on the thread back from its system call, from the hook entry at `called` and with the
// registers the call left in `frame`. The thread may hold host locks here, so this takes none.
[[noreturn]] void darwin_wait_returned(uintptr_t called, darwin_async_frame *frame);
void darwin_wait_returned(uintptr_t called, darwin_async_frame *frame) {
    int saved_errno = errno;
    size_t offset = called - (uintptr_t)darwin_wait_hooks;
    hook_slot *slot = &hook_slots[offset / HOOK_ENTRY_SIZE];
    // The kernel restarts a call at its instruction, which the hook entry is one before.
    frame->thread_state.__pc = offset % HOOK_ENTRY_SIZE == HOOK_CALLED_ON_RESTART ? slot->pc - 4 : slot->pc;
    darwin_container *container = slot->container;
    atomic_store_explicit(&slot->thread, nullptr, memory_order_release);
    darwin_ticker_wake(container);
    errno = saved_errno;
    wait_resume(frame);
}

void darwin_async_deliver(darwin_async_frame *frame) {
    darwin_thread *thread = darwin_thread_current();
    thread->async_frame = frame;
    darwin_signals_deliver();
    thread->async_frame = nullptr;
    thread->restore_frame = frame;
    pthread_kill(pthread_self(), DARWIN_SIGNAL_RUNTIME);
    abort();
}

static void runtime_handle(darwin_thread *thread, ucontext_t *context);

static void runtime_handler(int signal, siginfo_t *info, void *raw_context) {
    (void)signal;
    (void)info;
    ucontext_t *context = raw_context;
    resume_request *resume = pthread_getspecific(resume_key);
    if (resume != nullptr) {
        pthread_setspecific(resume_key, nullptr);
        wait_restore(context, resume);
        return;
    }
    darwin_thread *thread = darwin_thread_current();
    if (thread == nullptr) {
        return;
    }
    thread->handling = true;
    runtime_handle(thread, context);
    thread->handling = false;
}

static void runtime_handle(darwin_thread *thread, ucontext_t *context) {
    if (thread->restore_frame != nullptr) {
        darwin_async_frame *frame = thread->restore_frame;
        thread->restore_frame = nullptr;
        atomic_store(&thread->interrupted, &frame->thread_state);
        context->uc_mcontext->__ss = frame->thread_state;
        context->uc_mcontext->__ns = frame->neon_state;
        atomic_store(&thread->interrupted, &context->uc_mcontext->__ss);
        if (darwin_interpreting && darwin_exec_code((uintptr_t)frame->thread_state.__pc)) {
            darwin_interp_redirect(context);
        }
        return;
    }
    atomic_store(&thread->interrupted, &context->uc_mcontext->__ss);
    if (darwin_interp_interrupt(thread)) {
        return;
    }
    // Only guest code, and waits of guest code in host system calls that qualify (see host_wait_of), are known not to
    // hold runtime or host locks.
    struct __darwin_arm_thread_state64 *state = &context->uc_mcontext->__ss;
    uintptr_t pc = darwin_strip_code((uintptr_t)state->__pc);
    if (!darwin_exec_contains(pc) && host_wait_of(thread, state, false) != HOST_WAIT_QUALIFIES) {
        return;
    }
    darwin_domain *domain = thread->process->domain;
    pthread_mutex_lock(&domain->lock);
    bool doomed = darwin_thread_doomed_locked(thread);
    bool held = darwin_thread_held_locked(thread);
    pthread_mutex_unlock(&domain->lock);
    if (doomed) {
        redirect_to_host(context, thread, darwin_thread_exit);
        return;
    }
    if (held) {
        darwin_run_release(thread);
        if (!darwin_run_acquire(thread)) {
            redirect_to_host(context, thread, darwin_thread_exit);
            return;
        }
    }
    if (darwin_signals_deliverable(thread) != 0) {
        redirect_to_delivery(context, thread);
        atomic_store(&thread->interrupted, &context->uc_mcontext->__ss);
    }
}

static void runtime_handler_entry(int signal, siginfo_t *info, void *context) {
    int saved = errno;
    runtime_handler(signal, info, context);
    errno = saved;
}

void darwin_threads_global_init(void) {
    pthread_key_create(&thread_key, nullptr);
    darwin_thread_key_slot = thread_key;
    pthread_key_create(&borrow_key, borrow_state_free);
    pthread_key_create(&resume_key, nullptr);
    setkill = (workqueue_setkill)dlsym(RTLD_DEFAULT, "__pthread_workqueue_setkill");
    runtime_text = image_text((const void *)darwin_host_call);
    kernel_interface_text[0] = image_text((const void *)mach_msg);
    kernel_interface_text[1] = image_text((const void *)pthread_mutex_lock);
    kernel_interface_text[2] = image_text((const void *)os_unfair_lock_lock);
    struct sigaction action = {.sa_sigaction = runtime_handler_entry, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART};
    sigemptyset(&action.sa_mask);
    sigaction(DARWIN_SIGNAL_RUNTIME, &action, nullptr);
}

// MARK: - Futex

typedef struct {
    darwin_thread *thread;
    bool timed;
    struct timespec deadline;
    darwin_futex_result result;
} futex_request;

static bool futex_wait_released(void *argument) {
    futex_request *request = argument;
    darwin_thread *thread = request->thread;
    darwin_process *process = thread->process;
    pthread_mutex_lock(&process->sync_lock);
    for (;;) {
        if (thread->sync_woken) {
            request->result = DARWIN_FUTEX_WOKEN;
            break;
        }
        if (darwin_signal_interrupts(thread)) {
            request->result = DARWIN_FUTEX_INTERRUPTED;
            break;
        }
        if (request->timed) {
            if (pthread_cond_timedwait(&thread->sync_cond, &process->sync_lock, &request->deadline) == ETIMEDOUT &&
                !thread->sync_woken) {
                request->result = DARWIN_FUTEX_TIMEOUT;
                break;
            }
        } else {
            pthread_cond_wait(&thread->sync_cond, &process->sync_lock);
        }
    }
    pthread_mutex_unlock(&process->sync_lock);
    return true;
}

typedef struct darwin_sync_waiter {
    darwin_thread *thread;
    struct darwin_sync_waiter *next;
} darwin_sync_waiter;

darwin_futex_result darwin_futex_wait(_Atomic uint32_t *address, uint32_t expected, const struct timespec *deadline) {
    darwin_thread *thread = darwin_thread_current();
    darwin_process *process = thread->process;
    pthread_mutex_lock(&process->sync_lock);
    if (atomic_load_explicit(address, memory_order_acquire) != expected) {
        pthread_mutex_unlock(&process->sync_lock);
        return DARWIN_FUTEX_CHANGED;
    }
    thread->sync_address = address;
    thread->sync_woken = false;
    pthread_mutex_unlock(&process->sync_lock);
    futex_request request = {.thread = thread, .timed = deadline != nullptr};
    if (deadline != nullptr) {
        request.deadline = *deadline;
    }
    darwin_block(futex_wait_released, &request, sizeof(request));
    pthread_mutex_lock(&process->sync_lock);
    thread->sync_address = nullptr;
    darwin_futex_result result = thread->sync_woken ? DARWIN_FUTEX_WOKEN : request.result;
    pthread_mutex_unlock(&process->sync_lock);
    return result;
}

typedef struct {
    darwin_thread *thread;
    _Atomic bool *done;
    bool interrupted;
} flag_request;

static bool flag_wait_released(void *argument) {
    flag_request *request = argument;
    darwin_thread *thread = request->thread;
    darwin_process *process = thread->process;
    pthread_mutex_lock(&process->sync_lock);
    while (!atomic_load_explicit(request->done, memory_order_acquire)) {
        if (darwin_signal_interrupts(thread)) {
            request->interrupted = true;
            break;
        }
        pthread_cond_wait(&thread->sync_cond, &process->sync_lock);
    }
    pthread_mutex_unlock(&process->sync_lock);
    return true;
}

void darwin_wait_flag(_Atomic bool *done) {
    flag_request request = {.thread = darwin_thread_current(), .done = done};
    for (;;) {
        request.interrupted = false;
        darwin_block(flag_wait_released, &request, sizeof(request));
        if (!request.interrupted) {
            return;
        }
        darwin_signals_deliver();
    }
}

void darwin_futex_wake(_Atomic uint32_t *address, uint32_t count) {
    darwin_thread *self = darwin_thread_current();
    darwin_process *process = self->process;
    darwin_domain *domain = process->domain;
    // The thread list is guarded by the domain lock, which must be taken before the sync lock.
    pthread_mutex_lock(&domain->lock);
    pthread_mutex_lock(&process->sync_lock);
    for (darwin_thread *thread = process->threads; thread != nullptr && count > 0; thread = thread->next) {
        if (thread->sync_address == address && !thread->sync_woken) {
            thread->sync_woken = true;
            pthread_cond_signal(&thread->sync_cond);
            count--;
        }
    }
    pthread_mutex_unlock(&process->sync_lock);
    pthread_mutex_unlock(&domain->lock);
}

// Waits on the futex and runs signal handlers that interrupted the wait. Returns true when the deadline passed.
static bool futex_wait_delivering(_Atomic uint32_t *address, uint32_t expected, const struct timespec *deadline) {
    darwin_futex_result result = darwin_futex_wait(address, expected, deadline);
    if (result == DARWIN_FUTEX_INTERRUPTED) {
        darwin_signals_deliver();
    }
    return result == DARWIN_FUTEX_TIMEOUT;
}

// MARK: - Mutexes

enum : long {
    MUTEX_SIG = 0x4D555458,
    MUTEX_SIG_INIT = 0x32AAABA7,
    MUTEX_SIG_ERRORCHECK_INIT = 0x32AAABA1,
    MUTEX_SIG_RECURSIVE_INIT = 0x32AAABA2,
    MUTEX_SIG_FIRSTFIT_INIT = 0x32AAABA3,
    COND_SIG = 0x434F4E44,
    RWLOCK_SIG = 0x52574C4B,
};

// Overlays pthread_mutex_t; zero opaque bytes are an unlocked mutex.
typedef struct {
    long sig;
    _Atomic uint32_t state;
    int type;
    darwin_thread *owner;
    uint32_t count;
} guest_mutex;

static_assert(sizeof(guest_mutex) <= sizeof(pthread_mutex_t));

static int mutex_type(const guest_mutex *mutex) {
    switch (mutex->sig) {
    case MUTEX_SIG:
        return mutex->type;
    case MUTEX_SIG_ERRORCHECK_INIT:
        return PTHREAD_MUTEX_ERRORCHECK;
    case MUTEX_SIG_RECURSIVE_INIT:
        return PTHREAD_MUTEX_RECURSIVE;
    default:
        return PTHREAD_MUTEX_NORMAL;
    }
}

static void word_lock(_Atomic uint32_t *state) {
    uint32_t expected = 0;
    if (atomic_compare_exchange_strong_explicit(state, &expected, 1, memory_order_acquire, memory_order_relaxed)) {
        return;
    }
    while (atomic_exchange_explicit(state, 2, memory_order_acquire) != 0) {
        futex_wait_delivering(state, 2, nullptr);
    }
}

static void word_unlock(_Atomic uint32_t *state) {
    if (atomic_exchange_explicit(state, 0, memory_order_release) == 2) {
        darwin_futex_wake(state, 1);
    }
}

int shim_pthread_mutex_init(pthread_mutex_t *raw, const pthread_mutexattr_t *attributes) {
    guest_mutex *mutex = (guest_mutex *)raw;
    memset(raw, 0, sizeof(*raw));
    int type = PTHREAD_MUTEX_NORMAL;
    if (attributes != nullptr) {
        pthread_mutexattr_gettype(attributes, &type);
    }
    mutex->type = type;
    mutex->sig = MUTEX_SIG;
    return 0;
}
DARWIN_SHIM(pthread_mutex_init)

int shim_pthread_mutex_destroy(pthread_mutex_t *raw) {
    (void)raw;
    return 0;
}
DARWIN_SHIM(pthread_mutex_destroy)

int shim_pthread_mutex_lock(pthread_mutex_t *raw) {
    guest_mutex *mutex = (guest_mutex *)raw;
    darwin_thread *self = darwin_thread_current();
    int type = mutex_type(mutex);
    if (type != PTHREAD_MUTEX_NORMAL && mutex->owner == self) {
        if (type == PTHREAD_MUTEX_ERRORCHECK) {
            return EDEADLK;
        }
        mutex->count++;
        return 0;
    }
    word_lock(&mutex->state);
    mutex->owner = self;
    mutex->count = 1;
    return 0;
}
DARWIN_SHIM(pthread_mutex_lock)

int shim_pthread_mutex_trylock(pthread_mutex_t *raw) {
    guest_mutex *mutex = (guest_mutex *)raw;
    darwin_thread *self = darwin_thread_current();
    if (mutex_type(mutex) == PTHREAD_MUTEX_RECURSIVE && mutex->owner == self) {
        mutex->count++;
        return 0;
    }
    uint32_t expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&mutex->state, &expected, 1, memory_order_acquire,
                                                 memory_order_relaxed)) {
        return EBUSY;
    }
    mutex->owner = self;
    mutex->count = 1;
    return 0;
}
DARWIN_SHIM(pthread_mutex_trylock)

int shim_pthread_mutex_unlock(pthread_mutex_t *raw) {
    guest_mutex *mutex = (guest_mutex *)raw;
    int type = mutex_type(mutex);
    if (type != PTHREAD_MUTEX_NORMAL) {
        if (mutex->owner != darwin_thread_current()) {
            return EPERM;
        }
        if (--mutex->count > 0) {
            return 0;
        }
    }
    mutex->owner = nullptr;
    word_unlock(&mutex->state);
    return 0;
}
DARWIN_SHIM(pthread_mutex_unlock)

// MARK: - Condition variables

typedef struct {
    long sig;
    _Atomic uint32_t sequence;
} guest_cond;

static_assert(sizeof(guest_cond) <= sizeof(pthread_cond_t));

int shim_pthread_cond_init(pthread_cond_t *raw, const pthread_condattr_t *attributes) {
    (void)attributes;
    memset(raw, 0, sizeof(*raw));
    ((guest_cond *)raw)->sig = COND_SIG;
    return 0;
}
DARWIN_SHIM(pthread_cond_init)

int shim_pthread_cond_destroy(pthread_cond_t *raw) {
    (void)raw;
    return 0;
}
DARWIN_SHIM(pthread_cond_destroy)

static int cond_wait(pthread_cond_t *raw, pthread_mutex_t *mutex, const struct timespec *deadline) {
    guest_cond *cond = (guest_cond *)raw;
    uint32_t sequence = atomic_load_explicit(&cond->sequence, memory_order_acquire);
    guest_mutex *guest = (guest_mutex *)mutex;
    uint32_t count = guest->count;
    guest->count = 1;
    shim_pthread_mutex_unlock(mutex);
    bool timeout = futex_wait_delivering(&cond->sequence, sequence, deadline);
    shim_pthread_mutex_lock(mutex);
    guest->count = count;
    return timeout ? ETIMEDOUT : 0;
}

int shim_pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex) {
    return cond_wait(cond, mutex, nullptr);
}
DARWIN_SHIM(pthread_cond_wait)

int shim_pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex, const struct timespec *deadline) {
    return cond_wait(cond, mutex, deadline);
}
DARWIN_SHIM(pthread_cond_timedwait)

int shim_pthread_cond_timedwait_relative_np(pthread_cond_t *cond, pthread_mutex_t *mutex,
                                            const struct timespec *relative) {
    struct timespec deadline = realtime_after((uint64_t)relative->tv_sec * 1000000000 + (uint64_t)relative->tv_nsec);
    return cond_wait(cond, mutex, &deadline);
}
DARWIN_SHIM(pthread_cond_timedwait_relative_np)

int shim_pthread_cond_signal(pthread_cond_t *raw) {
    guest_cond *cond = (guest_cond *)raw;
    atomic_fetch_add_explicit(&cond->sequence, 1, memory_order_release);
    darwin_futex_wake(&cond->sequence, 1);
    return 0;
}
DARWIN_SHIM(pthread_cond_signal)

int shim_pthread_cond_broadcast(pthread_cond_t *raw) {
    guest_cond *cond = (guest_cond *)raw;
    atomic_fetch_add_explicit(&cond->sequence, 1, memory_order_release);
    darwin_futex_wake(&cond->sequence, UINT32_MAX);
    return 0;
}
DARWIN_SHIM(pthread_cond_broadcast)

// MARK: - Read-write locks

enum : uint32_t {
    RWLOCK_WRITER = 1U << 31,
    RWLOCK_WAITERS = 1U << 30,
    RWLOCK_READERS = RWLOCK_WAITERS - 1,
};

typedef struct {
    long sig;
    _Atomic uint32_t state;
} guest_rwlock;

static_assert(sizeof(guest_rwlock) <= sizeof(pthread_rwlock_t));

int shim_pthread_rwlock_init(pthread_rwlock_t *raw, const pthread_rwlockattr_t *attributes) {
    (void)attributes;
    memset(raw, 0, sizeof(*raw));
    ((guest_rwlock *)raw)->sig = RWLOCK_SIG;
    return 0;
}
DARWIN_SHIM(pthread_rwlock_init)

int shim_pthread_rwlock_destroy(pthread_rwlock_t *raw) {
    (void)raw;
    return 0;
}
DARWIN_SHIM(pthread_rwlock_destroy)

static bool rwlock_try(guest_rwlock *lock, bool writer) {
    uint32_t state = atomic_load_explicit(&lock->state, memory_order_relaxed);
    for (;;) {
        bool available = writer ? (state & ~RWLOCK_WAITERS) == 0 : (state & RWLOCK_WRITER) == 0;
        if (!available) {
            return false;
        }
        uint32_t next = writer ? state | RWLOCK_WRITER : state + 1;
        if (atomic_compare_exchange_weak_explicit(&lock->state, &state, next, memory_order_acquire,
                                                  memory_order_relaxed)) {
            return true;
        }
    }
}

static void rwlock_lock(guest_rwlock *lock, bool writer) {
    while (!rwlock_try(lock, writer)) {
        uint32_t state = atomic_fetch_or_explicit(&lock->state, RWLOCK_WAITERS, memory_order_relaxed) | RWLOCK_WAITERS;
        bool available = writer ? (state & ~RWLOCK_WAITERS) == 0 : (state & RWLOCK_WRITER) == 0;
        if (!available) {
            futex_wait_delivering(&lock->state, state, nullptr);
        }
    }
}

int shim_pthread_rwlock_rdlock(pthread_rwlock_t *raw) {
    rwlock_lock((guest_rwlock *)raw, false);
    return 0;
}
DARWIN_SHIM(pthread_rwlock_rdlock)

int shim_pthread_rwlock_wrlock(pthread_rwlock_t *raw) {
    rwlock_lock((guest_rwlock *)raw, true);
    return 0;
}
DARWIN_SHIM(pthread_rwlock_wrlock)

int shim_pthread_rwlock_tryrdlock(pthread_rwlock_t *raw) {
    return rwlock_try((guest_rwlock *)raw, false) ? 0 : EBUSY;
}
DARWIN_SHIM(pthread_rwlock_tryrdlock)

int shim_pthread_rwlock_trywrlock(pthread_rwlock_t *raw) {
    return rwlock_try((guest_rwlock *)raw, true) ? 0 : EBUSY;
}
DARWIN_SHIM(pthread_rwlock_trywrlock)

int shim_pthread_rwlock_unlock(pthread_rwlock_t *raw) {
    guest_rwlock *lock = (guest_rwlock *)raw;
    uint32_t state = atomic_load_explicit(&lock->state, memory_order_relaxed);
    uint32_t previous;
    if ((state & RWLOCK_WRITER) != 0) {
        previous = atomic_exchange_explicit(&lock->state, 0, memory_order_release);
    } else {
        state = atomic_fetch_sub_explicit(&lock->state, 1, memory_order_release) - 1;
        if ((state & RWLOCK_READERS) != 0 || (state & RWLOCK_WAITERS) == 0) {
            return 0;
        }
        previous = state;
        if (!atomic_compare_exchange_strong_explicit(&lock->state, &state, 0, memory_order_release,
                                                     memory_order_relaxed)) {
            return 0;
        }
    }
    if ((previous & RWLOCK_WAITERS) != 0) {
        darwin_futex_wake(&lock->state, UINT32_MAX);
    }
    return 0;
}
DARWIN_SHIM(pthread_rwlock_unlock)

// MARK: - Once and unfair locks

typedef struct {
    long sig;
    _Atomic uint32_t state;
} guest_once;

static_assert(sizeof(guest_once) <= sizeof(pthread_once_t));

int shim_pthread_once(pthread_once_t *raw, void (*function)(void)) {
    guest_once *once = (guest_once *)raw;
    for (;;) {
        uint32_t state = atomic_load_explicit(&once->state, memory_order_acquire);
        if (state == 2) {
            return 0;
        }
        if (state == 0) {
            uint32_t expected = 0;
            if (atomic_compare_exchange_strong_explicit(&once->state, &expected, 1, memory_order_acquire,
                                                        memory_order_relaxed)) {
                function();
                atomic_store_explicit(&once->state, 2, memory_order_release);
                darwin_futex_wake(&once->state, UINT32_MAX);
                return 0;
            }
            continue;
        }
        futex_wait_delivering(&once->state, 1, nullptr);
    }
}
DARWIN_SHIM(pthread_once)

void shim_os_unfair_lock_lock(os_unfair_lock_t lock) {
    word_lock((_Atomic uint32_t *)lock);
}
DARWIN_SHIM(os_unfair_lock_lock)

void shim_os_unfair_lock_lock_with_options(os_unfair_lock_t lock, uint32_t options) {
    (void)options;
    word_lock((_Atomic uint32_t *)lock);
}
DARWIN_SHIM(os_unfair_lock_lock_with_options)

bool shim_os_unfair_lock_trylock(os_unfair_lock_t lock) {
    uint32_t expected = 0;
    return atomic_compare_exchange_strong_explicit((_Atomic uint32_t *)lock, &expected, 1, memory_order_acquire,
                                                   memory_order_relaxed);
}
DARWIN_SHIM(os_unfair_lock_trylock)

void shim_os_unfair_lock_unlock(os_unfair_lock_t lock) {
    word_unlock((_Atomic uint32_t *)lock);
}
DARWIN_SHIM(os_unfair_lock_unlock)

void shim_os_unfair_lock_assert_owner(os_unfair_lock_t lock) {
    (void)lock;
}
DARWIN_SHIM(os_unfair_lock_assert_owner)

void shim_os_unfair_lock_assert_not_owner(os_unfair_lock_t lock) {
    (void)lock;
}
DARWIN_SHIM(os_unfair_lock_assert_not_owner)

// MARK: - Mach semaphores

struct darwin_semaphore {
    mach_port_name_t name;
    _Atomic uint32_t value;
    darwin_semaphore *next;
};

static darwin_semaphore *semaphore_find(darwin_process *process, semaphore_t name) {
    pthread_mutex_lock(&process->sync_lock);
    darwin_semaphore *semaphore = process->semaphores;
    while (semaphore != nullptr && semaphore->name != name) {
        semaphore = semaphore->next;
    }
    pthread_mutex_unlock(&process->sync_lock);
    return semaphore;
}

kern_return_t shim_semaphore_create(task_t task, semaphore_t *name, int policy, int value) {
    (void)task;
    (void)policy;
    if (value < 0) {
        return KERN_INVALID_ARGUMENT;
    }
    darwin_process *process = darwin_process_current();
    darwin_semaphore *semaphore = calloc(1, sizeof(*semaphore));
    atomic_init(&semaphore->value, (uint32_t)value);
    pthread_mutex_lock(&process->sync_lock);
    semaphore->name = ++process->semaphore_names;
    semaphore->next = process->semaphores;
    process->semaphores = semaphore;
    pthread_mutex_unlock(&process->sync_lock);
    *name = semaphore->name;
    return KERN_SUCCESS;
}
DARWIN_SHIM(semaphore_create)

kern_return_t shim_semaphore_destroy(task_t task, semaphore_t name) {
    (void)task;
    darwin_process *process = darwin_process_current();
    pthread_mutex_lock(&process->sync_lock);
    darwin_semaphore *semaphore = nullptr;
    for (darwin_semaphore **link = &process->semaphores; *link != nullptr; link = &(*link)->next) {
        if ((*link)->name == name) {
            semaphore = *link;
            *link = semaphore->next;
            break;
        }
    }
    pthread_mutex_unlock(&process->sync_lock);
    free(semaphore);
    return semaphore != nullptr ? KERN_SUCCESS : KERN_INVALID_NAME;
}
DARWIN_SHIM(semaphore_destroy)

kern_return_t shim_semaphore_signal(semaphore_t name) {
    darwin_semaphore *semaphore = semaphore_find(darwin_process_current(), name);
    if (semaphore == nullptr) {
        return KERN_INVALID_NAME;
    }
    atomic_fetch_add_explicit(&semaphore->value, 1, memory_order_release);
    darwin_futex_wake(&semaphore->value, 1);
    return KERN_SUCCESS;
}
DARWIN_SHIM(semaphore_signal)

kern_return_t shim_semaphore_wait(semaphore_t name) {
    darwin_semaphore *semaphore = semaphore_find(darwin_process_current(), name);
    if (semaphore == nullptr) {
        return KERN_INVALID_NAME;
    }
    darwin_thread *thread = darwin_thread_current();
    for (;;) {
        uint32_t value = atomic_load_explicit(&semaphore->value, memory_order_acquire);
        if (value == 0) {
            // A signal handler ends the wait, as it aborts the kernel's.
            uint64_t handlers_run = thread->handlers_run;
            futex_wait_delivering(&semaphore->value, 0, nullptr);
            if (thread->handlers_run != handlers_run) {
                return KERN_ABORTED;
            }
        } else if (atomic_compare_exchange_weak_explicit(&semaphore->value, &value, value - 1, memory_order_acquire,
                                                         memory_order_relaxed)) {
            return KERN_SUCCESS;
        }
    }
}
DARWIN_SHIM(semaphore_wait)

void darwin_semaphores_free(darwin_process *process) {
    while (process->semaphores != nullptr) {
        darwin_semaphore *semaphore = process->semaphores;
        process->semaphores = semaphore->next;
        free(semaphore);
    }
}

// MARK: - ulock

enum : uint32_t {
    UL_COMPARE_AND_WAIT = 1,
    UL_COMPARE_AND_WAIT_SHARED = 3,
    UL_OPCODE_MASK = 0xFF,
    ULF_WAKE_ALL = 0x100,
    ULF_NO_ERRNO = 0x01000000,
};

static int ulock_result(uint32_t operation, int error) {
    if (error == 0) {
        return 0;
    }
    if ((operation & ULF_NO_ERRNO) != 0) {
        return -error;
    }
    errno = error;
    return -1;
}

static bool ulock_supported(uint32_t operation, void *address) {
    uint32_t opcode = operation & UL_OPCODE_MASK;
    return address != nullptr && (opcode == UL_COMPARE_AND_WAIT || opcode == UL_COMPARE_AND_WAIT_SHARED);
}

static int ulock_wait(uint32_t operation, void *address, uint64_t value, uint64_t timeout_ns) {
    if (!ulock_supported(operation, address)) {
        return ulock_result(operation, EINVAL);
    }
    struct timespec deadline;
    if (timeout_ns != 0) {
        deadline = realtime_after(timeout_ns);
    }
    switch (darwin_futex_wait(address, (uint32_t)value, timeout_ns == 0 ? nullptr : &deadline)) {
    case DARWIN_FUTEX_TIMEOUT:
        return ulock_result(operation, ETIMEDOUT);
    case DARWIN_FUTEX_INTERRUPTED:
        darwin_signals_deliver();
        return ulock_result(operation, EINTR);
    default:
        return 0;
    }
}

int shim___ulock_wait(uint32_t operation, void *address, uint64_t value, uint32_t timeout_us) {
    return ulock_wait(operation, address, value, (uint64_t)timeout_us * 1000);
}
DARWIN_SHIM(__ulock_wait)

int shim___ulock_wait2(uint32_t operation, void *address, uint64_t value, uint64_t timeout_ns, uint64_t value2) {
    (void)value2;
    return ulock_wait(operation, address, value, timeout_ns);
}
DARWIN_SHIM(__ulock_wait2)

int shim___ulock_wake(uint32_t operation, void *address, uint64_t value) {
    (void)value;
    if (!ulock_supported(operation, address)) {
        return ulock_result(operation, EINVAL);
    }
    darwin_futex_wake(address, (operation & ULF_WAKE_ALL) != 0 ? UINT32_MAX : 1);
    return 0;
}
DARWIN_SHIM(__ulock_wake)

// MARK: - Thread-specific data

int shim_pthread_key_create(pthread_key_t *key, void (*destructor)(void *)) {
    darwin_libc *libc = darwin_libc_current();
    word_lock(&libc->key_lock);
    int result = EAGAIN;
    for (pthread_key_t index = 0; index < DARWIN_KEYS_MAX; ++index) {
        if (!libc->key_used[index]) {
            libc->key_used[index] = true;
            libc->key_destructors[index] = destructor;
            *key = index;
            result = 0;
            break;
        }
    }
    word_unlock(&libc->key_lock);
    return result;
}
DARWIN_SHIM(pthread_key_create)

int shim_pthread_key_delete(pthread_key_t key) {
    darwin_libc *libc = darwin_libc_current();
    if (key >= DARWIN_KEYS_MAX) {
        return EINVAL;
    }
    word_lock(&libc->key_lock);
    libc->key_used[key] = false;
    libc->key_destructors[key] = nullptr;
    word_unlock(&libc->key_lock);
    return 0;
}
DARWIN_SHIM(pthread_key_delete)

void *shim_pthread_getspecific(pthread_key_t key) {
    darwin_thread *thread = darwin_thread_current();
    return key < thread->specific_capacity ? thread->specifics[key] : nullptr;
}
DARWIN_SHIM(pthread_getspecific)

int shim_pthread_setspecific(pthread_key_t key, const void *value) {
    darwin_thread *thread = darwin_thread_current();
    if (key >= DARWIN_KEYS_MAX) {
        return EINVAL;
    }
    if (key >= thread->specific_capacity) {
        uint32_t capacity = (uint32_t)key + 16 > DARWIN_KEYS_MAX ? DARWIN_KEYS_MAX : (uint32_t)key + 16;
        thread->specifics = realloc(thread->specifics, capacity * sizeof(void *));
        memset(thread->specifics + thread->specific_capacity, 0,
               (capacity - thread->specific_capacity) * sizeof(void *));
        thread->specific_capacity = capacity;
    }
    thread->specifics[key] = (void *)value;
    return 0;
}
DARWIN_SHIM(pthread_setspecific)

void darwin_libc_thread_cleanup(void) {
    darwin_thread *thread = darwin_thread_current();
    darwin_libc *libc = darwin_libc_current();
    for (size_t index = thread->tlv_exit_count; index > 0; --index) {
        darwin_tlv_exit entry = thread->tlv_exits[index - 1];
        thread->tlv_exit_count = index - 1;
        darwin_guest_call_function(entry.function, entry.argument);
    }
    for (int round = 0; round < 4; ++round) {
        bool again = false;
        for (uint32_t key = 0; key < thread->specific_capacity; ++key) {
            void *value = thread->specifics[key];
            void (*destructor)(void *) = libc->key_destructors[key];
            if (value != nullptr && destructor != nullptr) {
                thread->specifics[key] = nullptr;
                darwin_guest_call_function(destructor, value);
                again = true;
            }
        }
        if (!again) {
            break;
        }
    }
}

int shim__tlv_atexit(void (*function)(void *), void *argument) {
    darwin_thread *thread = darwin_thread_current();
    thread->tlv_exits = realloc(thread->tlv_exits, (thread->tlv_exit_count + 1) * sizeof(darwin_tlv_exit));
    thread->tlv_exits[thread->tlv_exit_count++] = (darwin_tlv_exit){.function = function, .argument = argument};
    return 0;
}
DARWIN_SHIM(_tlv_atexit)

// MARK: - Threads

typedef struct {
    darwin_thread *thread;
    void *(*function)(void *);
    void *argument;
} thread_start_request;

[[noreturn]] void shim_pthread_exit(void *value);

static void guest_thread_start(void *(*function)(void *), void *argument) {
    shim_pthread_exit(DARWIN_GUEST_CALL(void *(*)(void *, void *))(darwin_guest_function((const void *)function), argument));
}

static void guest_thread_entry(darwin_thread *thread, void *argument) {
    thread_start_request request = *(thread_start_request *)argument;
    free(argument);
    darwin_enter_guest((uintptr_t)guest_thread_start, (uint64_t)(uintptr_t)request.function,
                       (uint64_t)(uintptr_t)request.argument, 0, 0, thread->stack_top);
}

int shim_pthread_create(pthread_t *out, const pthread_attr_t *attributes, void *(*function)(void *), void *argument) {
    darwin_thread *self = darwin_thread_current();
    darwin_process *process = self->process;
    darwin_domain *domain = process->domain;
    size_t stack_size = DARWIN_THREAD_STACK_SIZE;
    int detach = PTHREAD_CREATE_JOINABLE;
    void *stack_address = nullptr;
    if (attributes != nullptr) {
        pthread_attr_getstacksize(attributes, &stack_size);
        pthread_attr_getdetachstate(attributes, &detach);
        pthread_attr_getstackaddr(attributes, &stack_address);
    }
    pthread_mutex_lock(&domain->lock);
    darwin_thread *thread = darwin_thread_create_locked(process);
    pthread_mutex_unlock(&domain->lock);
    thread->mask = self->mask;
    thread->joinable = detach == PTHREAD_CREATE_JOINABLE;
    if (stack_address != nullptr) {
        thread->stack_top = (uintptr_t)stack_address;
        thread->stack_size = stack_size;
    } else {
        size_t size = DARWIN_PAGE_ROUND(stack_size) + DARWIN_PAGE_SIZE;
        uint8_t *pages = darwin_pages_alloc(domain, size);
        if (pages == nullptr) {
            pthread_mutex_lock(&domain->lock);
            darwin_thread_unlink_locked(thread);
            pthread_mutex_unlock(&domain->lock);
            darwin_thread_free(thread);
            return EAGAIN;
        }
        mprotect(pages, DARWIN_PAGE_SIZE, PROT_NONE);
        thread->stack_pages = pages;
        thread->stack_pages_size = size;
        thread->stack_top = (uintptr_t)pages + size;
        thread->stack_size = size - DARWIN_PAGE_SIZE;
    }
    thread_start_request *request = malloc(sizeof(*request));
    *request = (thread_start_request){.thread = thread, .function = function, .argument = argument};
    if (!darwin_thread_launch(thread, guest_thread_entry, request)) {
        pthread_mutex_lock(&domain->lock);
        darwin_thread_unlink_locked(thread);
        pthread_mutex_unlock(&domain->lock);
        if (thread->stack_pages != nullptr) {
            mprotect(thread->stack_pages, DARWIN_PAGE_SIZE, PROT_READ | PROT_WRITE);
            darwin_pages_free(domain, thread->stack_pages, thread->stack_pages_size);
        }
        free(request);
        darwin_thread_free(thread);
        return EAGAIN;
    }
    *out = thread->pthread;
    return 0;
}
DARWIN_SHIM(pthread_create)

void shim_pthread_exit(void *value) {
    // The cleanup handlers that guest code pushed run first, as pthread_exit runs them.
    pthread_t self = pthread_self();
    while (self->__cleanup_stack != nullptr) {
        struct __darwin_pthread_handler_rec *record = self->__cleanup_stack;
        self->__cleanup_stack = record->__next;
        darwin_guest_call_function(record->__routine, record->__arg);
    }
    darwin_libc_thread_cleanup();
    darwin_thread *thread = darwin_thread_current();
    thread->exit_value = value;
    darwin_thread_exit();
}
DARWIN_SHIM(pthread_exit)

// Called with the domain lock held.
static darwin_thread *thread_find_locked(darwin_process *process, pthread_t pthread) {
    for (darwin_thread *thread = process->threads; thread != nullptr; thread = thread->next) {
        if (thread->pthread == pthread) {
            return thread;
        }
    }
    return nullptr;
}

typedef struct {
    darwin_container *container;
    darwin_thread *target;
    darwin_thread *self;
    bool interrupted;
} join_request;

static bool join_wait(void *argument) {
    join_request *request = argument;
    darwin_domain *domain = request->self->process->domain;
    pthread_mutex_lock(&request->container->lock);
    for (;;) {
        pthread_mutex_lock(&domain->lock);
        bool doomed = darwin_thread_doomed_locked(request->self);
        pthread_mutex_unlock(&domain->lock);
        if (request->target->exited || doomed) {
            break;
        }
        // Signals posted under the container lock wake its waiters; handlers run, then the join goes on.
        if (darwin_signal_interrupts(request->self)) {
            request->interrupted = true;
            break;
        }
        pthread_cond_wait(&request->container->cond, &request->container->lock);
    }
    pthread_mutex_unlock(&request->container->lock);
    return true;
}

int shim_pthread_join(pthread_t pthread, void **value) {
    darwin_thread *self = darwin_thread_current();
    darwin_process *process = self->process;
    darwin_domain *domain = process->domain;
    pthread_mutex_lock(&domain->lock);
    darwin_thread *target = thread_find_locked(process, pthread);
    pthread_mutex_unlock(&domain->lock);
    if (target == nullptr) {
        return ESRCH;
    }
    if (target == self) {
        return EDEADLK;
    }
    if (!target->joinable) {
        return EINVAL;
    }
    join_request request = {.container = process->container, .target = target, .self = self};
    for (;;) {
        request.interrupted = false;
        darwin_block(join_wait, &request, sizeof(request));
        if (!request.interrupted) {
            break;
        }
        darwin_signals_deliver();
    }
    pthread_join(pthread, nullptr);
    if (value != nullptr) {
        *value = target->exit_value;
    }
    pthread_mutex_lock(&domain->lock);
    thread_unlink_locked(process, target);
    pthread_mutex_unlock(&domain->lock);
    darwin_thread_free(target);
    return 0;
}
DARWIN_SHIM(pthread_join)

int shim_pthread_detach(pthread_t pthread) {
    darwin_process *process = darwin_process_current();
    darwin_domain *domain = process->domain;
    darwin_container *container = process->container;
    pthread_mutex_lock(&container->lock);
    pthread_mutex_lock(&domain->lock);
    darwin_thread *target = thread_find_locked(process, pthread);
    bool reap = false;
    if (target != nullptr && target->joinable) {
        target->joinable = false;
        reap = target->exited;
        if (reap) {
            thread_unlink_locked(process, target);
        }
    }
    pthread_mutex_unlock(&domain->lock);
    pthread_mutex_unlock(&container->lock);
    if (target == nullptr) {
        return ESRCH;
    }
    if (reap) {
        pthread_join(pthread, nullptr);
        darwin_thread_free(target);
    } else {
        pthread_detach(pthread);
    }
    return 0;
}
DARWIN_SHIM(pthread_detach)

int shim_pthread_main_np(void) {
    darwin_thread *thread = darwin_thread_current();
    return thread != nullptr && thread == thread->process->main_thread ? 1 : 0;
}
DARWIN_SHIM(pthread_main_np)

pthread_t shim_pthread_main_thread_np(void) {
    return darwin_process_current()->main_thread->pthread;
}
DARWIN_SHIM(pthread_main_thread_np)

int shim_pthread_is_threaded_np(void) {
    darwin_process *process = darwin_process_current();
    pthread_mutex_lock(&process->domain->lock);
    bool threaded = process->thread_count > 1;
    pthread_mutex_unlock(&process->domain->lock);
    return threaded ? 1 : 0;
}
DARWIN_SHIM(pthread_is_threaded_np)

static bool thread_live(pthread_t pthread) {
    darwin_process *process = darwin_process_current();
    pthread_mutex_lock(&process->container->lock);
    pthread_mutex_lock(&process->domain->lock);
    darwin_thread *thread = thread_find_locked(process, pthread);
    bool live = thread != nullptr && !thread->exited;
    pthread_mutex_unlock(&process->domain->lock);
    pthread_mutex_unlock(&process->container->lock);
    return live;
}

int shim_pthread_getschedparam(pthread_t pthread, int *policy, struct sched_param *parameter) {
    return thread_live(pthread) ? pthread_getschedparam(pthread, policy, parameter) : ESRCH;
}
DARWIN_SHIM(pthread_getschedparam)

int shim_pthread_setschedparam(pthread_t pthread, int policy, const struct sched_param *parameter) {
    return thread_live(pthread) ? pthread_setschedparam(pthread, policy, parameter) : ESRCH;
}
DARWIN_SHIM(pthread_setschedparam)

int shim_pthread_kill(pthread_t pthread, int signal) {
    darwin_process *process = darwin_process_current();
    darwin_container *container = process->container;
    if (signal < 0 || signal >= NSIG) {
        return EINVAL;
    }
    pthread_mutex_lock(&container->lock);
    pthread_mutex_lock(&process->domain->lock);
    darwin_thread *target = thread_find_locked(process, pthread);
    bool live = target != nullptr && !target->exited;
    pthread_mutex_unlock(&process->domain->lock);
    if (live && signal != 0) {
        darwin_signal_post_locked(process, target, signal);
    }
    pthread_mutex_unlock(&container->lock);
    if (!live) {
        return ESRCH;
    }
    darwin_signals_deliver();
    return 0;
}
DARWIN_SHIM(pthread_kill)

static darwin_thread *thread_for(pthread_t pthread) {
    darwin_thread *self = darwin_thread_current();
    if (pthread == self->pthread) {
        return self;
    }
    darwin_domain *domain = self->process->domain;
    pthread_mutex_lock(&domain->lock);
    darwin_thread *thread = thread_find_locked(self->process, pthread);
    pthread_mutex_unlock(&domain->lock);
    return thread;
}

void *shim_pthread_get_stackaddr_np(pthread_t pthread) {
    darwin_thread *thread = thread_for(pthread);
    return thread == nullptr ? nullptr : (void *)thread->stack_top;
}
DARWIN_SHIM(pthread_get_stackaddr_np)

size_t shim_pthread_get_stacksize_np(pthread_t pthread) {
    darwin_thread *thread = thread_for(pthread);
    return thread == nullptr ? 0 : thread->stack_size;
}
DARWIN_SHIM(pthread_get_stacksize_np)

int shim_getrlimit(int resource, struct rlimit *limit) {
    if (resource == RLIMIT_STACK) {
        darwin_thread *main = darwin_process_current()->main_thread;
        size_t size = main == nullptr ? DARWIN_MAIN_STACK_SIZE : main->stack_size;
        limit->rlim_cur = size;
        limit->rlim_max = size;
        return 0;
    }
    if (resource == RLIMIT_NOFILE) {
        limit->rlim_cur = DARWIN_MAX_FDS;
        limit->rlim_max = DARWIN_MAX_FDS;
        return 0;
    }
    return getrlimit(resource, limit);
}
DARWIN_SHIM(getrlimit)

int shim_pthread_atfork(void (*prepare)(void), void (*parent)(void), void (*child)(void)) {
    darwin_libc *libc = darwin_libc_current();
    if (libc->atfork_count == libc->atfork_capacity) {
        size_t capacity = libc->atfork_capacity == 0 ? 8 : libc->atfork_capacity * 2;
        darwin_atfork *grown = darwin_malloc(capacity * sizeof(darwin_atfork));
        if (grown == nullptr) {
            return ENOMEM;
        }
        if (libc->atfork_count > 0) {
            memcpy(grown, libc->atforks, libc->atfork_count * sizeof(darwin_atfork));
        }
        darwin_free(libc->atforks);
        libc->atforks = grown;
        libc->atfork_capacity = capacity;
    }
    libc->atforks[libc->atfork_count++] = (darwin_atfork){.prepare = prepare, .parent = parent, .child = child};
    return 0;
}
DARWIN_SHIM(pthread_atfork)

int shim_sched_yield(void) {
    return sched_yield();
}
DARWIN_SHIM(sched_yield)

// Collectors scan the registers and stack of suspended threads, which must be those of the guest code.
// A thread in the runtime signal handler reports the registers the handler interrupted instead of those on its
// signal stack. A thread that waits runs on its host stack, so the reported stack pointer is the one on the guest
// stack, below which darwin_call_switched left the callee-saved registers.
kern_return_t shim_thread_get_state(thread_act_t thread, thread_state_flavor_t flavor, thread_state_t state,
                                    mach_msg_type_number_t *count) {
    kern_return_t result = thread_get_state(thread, flavor, state, count);
    if (result != KERN_SUCCESS || flavor != ARM_THREAD_STATE64 || *count < ARM_THREAD_STATE64_COUNT) {
        return result;
    }
    pthread_t pthread = pthread_from_mach_thread_np(thread);
    if (pthread == nullptr) {
        return result;
    }
    arm_thread_state64_t *registers = (arm_thread_state64_t *)state;
    uintptr_t sp = arm_thread_state64_get_sp(*registers);
    darwin_thread *record = thread_registered(pthread);
    if (record != nullptr && darwin_interp_thread_state(record, registers, registers)) {
        return result;
    }
    if (record != nullptr && sp - (uintptr_t)record->signal_stack < DARWIN_SIGNAL_STACK_SIZE) {
        const struct __darwin_arm_thread_state64 *interrupted = atomic_load(&record->interrupted);
        if (interrupted != nullptr) {
            *registers = *interrupted;
            sp = arm_thread_state64_get_sp(*registers);
        }
    }
    uintptr_t top = (uintptr_t)pthread_get_stackaddr_np(pthread);
    if (sp < top - pthread_get_stacksize_np(pthread) || sp >= top) {
        return result;
    }
    for (uintptr_t slot = (sp + 15) & ~(uintptr_t)15; slot + 16 <= top; slot += 16) {
        const uint64_t *pair = (const uint64_t *)slot;
        if (pair[1] == DARWIN_SWITCH_MARK) {
            arm_thread_state64_set_sp(*registers, pair[0]);
            break;
        }
    }
    return result;
}
DARWIN_SHIM(thread_get_state)

// Handing off to a particular thread is not available: the caller yields, or sleeps for SWITCH_OPTION_WAIT.
kern_return_t shim_thread_switch(mach_port_t thread, int option, mach_msg_timeout_t milliseconds) {
    (void)thread;
    if (option == SWITCH_OPTION_WAIT) {
        struct timespec duration = {.tv_sec = milliseconds / 1000, .tv_nsec = (long)(milliseconds % 1000) * 1000000};
        shim_nanosleep(&duration, nullptr);
    } else {
        sched_yield();
    }
    return KERN_SUCCESS;
}
DARWIN_SHIM(thread_switch)

int shim_pthread_setcancelstate(int state, int *old) {
    if (state != PTHREAD_CANCEL_ENABLE && state != PTHREAD_CANCEL_DISABLE) {
        return EINVAL;
    }
    if (old != nullptr) {
        *old = PTHREAD_CANCEL_ENABLE;
    }
    return 0;
}
DARWIN_SHIM(pthread_setcancelstate)

int shim_pthread_setcanceltype(int type, int *old) {
    if (type != PTHREAD_CANCEL_DEFERRED && type != PTHREAD_CANCEL_ASYNCHRONOUS) {
        return EINVAL;
    }
    if (old != nullptr) {
        *old = PTHREAD_CANCEL_DEFERRED;
    }
    return 0;
}
DARWIN_SHIM(pthread_setcanceltype)

void shim_pthread_testcancel(void) {
}
DARWIN_SHIM(pthread_testcancel)
