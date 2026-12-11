#include "darwin_internal.h"

#include <Block.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <mach/mach_time.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern struct dispatch_queue_s _dispatch_main_q;

static const uintptr_t host_main_queue = (uintptr_t)&_dispatch_main_q;

typedef struct {
    uintptr_t identity;
    uintptr_t implementation;
} executor_ref;

// The Swift executor of the main actor of a process (darwin_dispatch.swift), an UnownedSerialExecutor in `reference`.
void *darwin_main_executor_create(void *runner, executor_ref *reference);
void darwin_main_executor_release(void *executor);

// Every queue of a process names it under this key, as a heap darwin_process_ref: work items of its queues run in it,
// whoever submitted them, and guest code that host threads run for them adopts it.
static char process_key;
// The main queue of a process names its main runner under this key.
static char main_key;

typedef enum {
    REQUEST_QUEUED,
    REQUEST_RUNNING,
    REQUEST_DONE,
    // The waiting thread exited; whoever ends the request frees it.
    REQUEST_ABANDONED,
} request_state;

typedef struct main_request {
    struct main_request *next;
    struct main_runner *runner;
    darwin_process_ref ref;
    void (*function)(void *);
    void *argument;
    request_state state;
    // The thread that waits for the request, which it wakes once done.
    darwin_thread *waiter;
    _Atomic bool done;
} main_request;

// Only the main thread of a process runs the work of its main queue, which no public interface binds to a thread: the
// thread that libdispatch gives a work item of the main queue hands it to the main thread through its run loop and
// waits until it ran, holding the queue meanwhile.
typedef struct main_runner {
    _Atomic int references;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    main_request *head;
    main_request **tail;
    main_request *running;
    bool closed;
    darwin_process_ref ref;
    pthread_t thread;
    CFRunLoopRef run_loop;
    CFRunLoopSourceRef source;
    // The main queue, which outlives the runner while it is open.
    dispatch_queue_t queue;
    void *executor;
    executor_ref executor_ref;
} main_runner;

typedef struct darwin_dispatch {
    dispatch_queue_t root;
    // The external reference count of `root` before it was pinned.
    int root_xref_cnt;
    pthread_mutex_t lock;
    dispatch_queue_t main;
    // The main queue is the process's own rather than its domain's, with this count before it was pinned.
    bool main_own;
    int main_xref_cnt;
    main_runner *runner;
} darwin_dispatch;

static darwin_process_ref *ref_copy(darwin_process *process) {
    darwin_process_ref *ref = malloc(sizeof(*ref));
    *ref = (darwin_process_ref){.container = process->container, .pid = process->pid, .serial = process->serial};
    return ref;
}

// The header of libdispatch objects (_OS_OBJECT_HEADER).
typedef struct {
    const void *isa;
    int ref_cnt;
    int xref_cnt;
} os_object_header;

enum : int {
    // _OS_OBJECT_GLOBAL_REFCNT: retain and release leave an object with this count alone.
    OS_OBJECT_GLOBAL_REFCNT = INT_MAX,
};

// The root queue of a process stands in for the global queues, and the main queue of a domain or process for the main
// queue, which ignore reference counting. Since dispatch_get_global_queue is declared const and dispatch_get_main_queue
// returns a global, ARC code may retain their results once and release them for every use, so the external reference
// count of the queues that stand in for them is pinned as theirs is while they are in use. Returns the count that
// releasing the queue restores.
static int queue_pin(dispatch_queue_t queue) {
    return __atomic_exchange_n(&((os_object_header *)(void *)queue)->xref_cnt, OS_OBJECT_GLOBAL_REFCNT,
                               __ATOMIC_ACQ_REL);
}

static void queue_release_pinned(dispatch_queue_t queue, int xref_cnt) {
    __atomic_store_n(&((os_object_header *)(void *)queue)->xref_cnt, xref_cnt, __ATOMIC_RELEASE);
    dispatch_release(queue);
}

static darwin_dispatch *dispatch_state(darwin_process *process) {
    darwin_dispatch *state = __atomic_load_n(&process->dispatch, __ATOMIC_ACQUIRE);
    if (state != nullptr) {
        return state;
    }
    state = calloc(1, sizeof(*state));
    pthread_mutex_init(&state->lock, nullptr);
    char label[64];
    snprintf(label, sizeof(label), "swipterm.darwin.%d.root", process->pid);
    state->root = dispatch_queue_create(label, DISPATCH_QUEUE_CONCURRENT);
    dispatch_queue_set_specific(state->root, &process_key, ref_copy(process), free);
    state->root_xref_cnt = queue_pin(state->root);
    darwin_dispatch *expected = nullptr;
    if (!__atomic_compare_exchange_n(&process->dispatch, &expected, state, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        queue_release_pinned(state->root, state->root_xref_cnt);
        pthread_mutex_destroy(&state->lock);
        free(state);
        return expected;
    }
    return state;
}

// MARK: - Main queue

static void runner_release(void *raw) {
    main_runner *runner = raw;
    if (atomic_fetch_sub(&runner->references, 1) != 1) {
        return;
    }
    if (runner->executor != nullptr) {
        darwin_main_executor_release(runner->executor);
    }
    CFRelease(runner->run_loop);
    pthread_cond_destroy(&runner->cond);
    pthread_mutex_destroy(&runner->lock);
    free(runner);
}

// Ends `request`, which the runner no longer holds. Called with the runner locked.
static void request_end_locked(main_request *request) {
    if (request->state == REQUEST_ABANDONED) {
        free(request);
        return;
    }
    request->state = REQUEST_DONE;
    pthread_cond_broadcast(&request->runner->cond);
    atomic_store_explicit(&request->done, true, memory_order_release);
    if (request->waiter != nullptr) {
        darwin_thread_wake(request->waiter);
    }
}

static void runner_perform(void *info) {
    main_runner *runner = info;
    pthread_mutex_lock(&runner->lock);
    while (!runner->closed && runner->head != nullptr) {
        main_request *request = runner->head;
        runner->head = request->next;
        if (runner->head == nullptr) {
            runner->tail = &runner->head;
        }
        request->state = REQUEST_RUNNING;
        runner->running = request;
        pthread_mutex_unlock(&runner->lock);
        darwin_context_run(request->ref, request->function, request->argument);
        pthread_mutex_lock(&runner->lock);
        runner->running = nullptr;
        request_end_locked(request);
    }
    pthread_mutex_unlock(&runner->lock);
}

// Ends the requests still waiting once the main thread no longer runs them.
static void runner_close(main_runner *runner) {
    pthread_mutex_lock(&runner->lock);
    runner->closed = true;
    runner->queue = nullptr;
    for (main_request *request = runner->head, *next; request != nullptr; request = next) {
        next = request->next;
        request_end_locked(request);
    }
    runner->head = nullptr;
    runner->tail = &runner->head;
    if (runner->running != nullptr) {
        request_end_locked(runner->running);
        runner->running = nullptr;
    }
    pthread_mutex_unlock(&runner->lock);
    CFRunLoopSourceInvalidate(runner->source);
    CFRelease(runner->source);
}

// A guest thread that exits while it waits leaves its request behind.
static void request_abandon(void *raw) {
    main_request *request = raw;
    main_runner *runner = request->runner;
    pthread_mutex_lock(&runner->lock);
    if (request->state == REQUEST_QUEUED) {
        for (main_request **link = &runner->head; *link != nullptr; link = &(*link)->next) {
            if (*link == request) {
                *link = request->next;
                if (*link == nullptr) {
                    runner->tail = link;
                }
                break;
            }
        }
        free(request);
    } else if (request->state == REQUEST_RUNNING) {
        request->state = REQUEST_ABANDONED;
    } else {
        free(request);
    }
    pthread_mutex_unlock(&runner->lock);
    runner_release(runner);
}

// Runs `function(argument)` on the main thread of the runner as the process `ref` names, and waits until it ran.
static void runner_run(main_runner *runner, darwin_process_ref ref, void (*function)(void *), void *argument) {
    main_request *request = malloc(sizeof(*request));
    *request = (main_request){
        .runner = runner, .ref = ref, .function = function, .argument = argument, .waiter = darwin_thread_current()};
    pthread_mutex_lock(&runner->lock);
    if (runner->closed) {
        pthread_mutex_unlock(&runner->lock);
        free(request);
        return;
    }
    *runner->tail = request;
    runner->tail = &request->next;

    atomic_fetch_add(&runner->references, 1);
    pthread_mutex_unlock(&runner->lock);
    CFRunLoopSourceSignal(runner->source);
    CFRunLoopWakeUp(runner->run_loop);
    if (darwin_thread_current() == nullptr) {
        pthread_mutex_lock(&runner->lock);
        while (request->state != REQUEST_DONE) {
            pthread_cond_wait(&runner->cond, &runner->lock);
        }
        pthread_mutex_unlock(&runner->lock);
    } else {
        darwin_call_hold(request, request_abandon);
        darwin_wait_flag(&request->done);
        darwin_call_unhold(request);
    }
    free(request);
    runner_release(runner);
}

static bool on_runner_thread(main_runner *runner) {
    return pthread_equal(runner->thread, pthread_self());
}

darwin_process_ref darwin_dispatch_queue_process(void) {
    const darwin_process_ref *ref = dispatch_get_specific(&process_key);
    return ref == nullptr ? (darwin_process_ref){0} : *ref;
}

// The process of the current thread, or else of the queue whose work item it runs.
static darwin_process_ref ref_current(void) {
    darwin_process_ref ref = darwin_context_current();
    return ref.container != nullptr ? ref : darwin_dispatch_queue_process();
}

// Runs a work item, `function(argument)`, as the process `ref` names (or as no process): on the main thread of its
// process when it runs on the main queue.
static void item_run(darwin_process_ref ref, void (*function)(void *), void *argument) {
    main_runner *runner = dispatch_get_specific(&main_key);
    if (runner != nullptr && !on_runner_thread(runner)) {
        runner_run(runner, ref.container != nullptr ? ref : runner->ref, function, argument);
    } else if (ref.container != nullptr) {
        darwin_context_run(ref, function, argument);
    } else {
        function(argument);
    }
}

bool darwin_dispatch_main_hop(void (*function)(void *), void *argument) {
    main_runner *runner = dispatch_get_specific(&main_key);
    if (runner == nullptr || on_runner_thread(runner)) {
        return false;
    }
    runner_run(runner, runner->ref, function, argument);
    return true;
}

// The main executors of processes, which Swift Concurrency sees as the main executors of their guests.
static uintptr_t *main_executors;
static size_t main_executor_count;
static os_unfair_lock main_executors_lock = OS_UNFAIR_LOCK_INIT;

static void main_executor_register(uintptr_t identity, bool add) {
    os_unfair_lock_lock(&main_executors_lock);
    if (add) {
        main_executors = realloc(main_executors, (main_executor_count + 1) * sizeof(*main_executors));
        main_executors[main_executor_count++] = identity;
    } else {
        for (size_t index = 0; index < main_executor_count; ++index) {
            if (main_executors[index] == identity) {
                main_executors[index] = main_executors[--main_executor_count];
                break;
            }
        }
    }
    os_unfair_lock_unlock(&main_executors_lock);
}

static bool is_process_main_executor(uintptr_t identity) {
    bool found = false;
    os_unfair_lock_lock(&main_executors_lock);
    for (size_t index = 0; index < main_executor_count && !found; ++index) {
        found = main_executors[index] == identity;
    }
    os_unfair_lock_unlock(&main_executors_lock);
    return found;
}

#define INACTIVE_SERIAL dispatch_queue_attr_make_initially_inactive(DISPATCH_QUEUE_SERIAL)

// Guest images bind _dispatch_main_q, which dispatch_get_main_queue names, to a queue of their domain, so that the host
// interfaces guests hand it to submit to the main queue of the process: the main thread of the process that runs the
// program of the domain claims it as its main queue. A fork that has not exec'd shares the domain, and the queue stays
// its parent's. Resident images, shared by every domain, bind the host main queue, which the entries here translate.
static pthread_mutex_t domain_queue_lock = PTHREAD_MUTEX_INITIALIZER;

void *darwin_dispatch_domain_main_queue(darwin_domain *domain) {
    if (domain == nullptr) {
        return (void *)host_main_queue;
    }
    pthread_mutex_lock(&domain_queue_lock);
    if (domain->main_queue == nullptr) {
        domain->main_queue = dispatch_queue_create("com.apple.main-thread", INACTIVE_SERIAL);
        domain->main_queue_xref_cnt = queue_pin(domain->main_queue);
    }
    void *queue = domain->main_queue;
    pthread_mutex_unlock(&domain_queue_lock);
    return queue;
}

// A new main queue for `process`, inactive and naming it: the queue of its domain unless another process claimed it.
static dispatch_queue_t main_queue_claim(darwin_process *process, darwin_dispatch *state) {
    pthread_mutex_lock(&domain_queue_lock);
    dispatch_queue_t queue = process->domain->main_queue;
    if (queue == nullptr || dispatch_queue_get_specific(queue, &process_key) != nullptr) {
        queue = dispatch_queue_create("com.apple.main-thread", INACTIVE_SERIAL);
        state->main_own = true;
        state->main_xref_cnt = queue_pin(queue);
    }
    dispatch_queue_set_specific(queue, &process_key, ref_copy(process), free);
    pthread_mutex_unlock(&domain_queue_lock);
    return queue;
}

void darwin_dispatch_domain_discard(darwin_domain *domain) {
    dispatch_queue_t queue = domain->main_queue;
    if (queue == nullptr) {
        return;
    }
    // An inactive object must not be released.
    if (dispatch_queue_get_specific(queue, &process_key) == nullptr) {
        dispatch_activate(queue);
    }
    queue_release_pinned(queue, domain->main_queue_xref_cnt);
}

void *darwin_dispatch_current_main_queue(void) {
    darwin_process *process = darwin_process_current();
    return process == nullptr ? nullptr : darwin_dispatch_main_queue(process);
}

void *darwin_dispatch_main_queue(darwin_process *process) {
    darwin_dispatch *state = dispatch_state(process);
    pthread_mutex_lock(&state->lock);
    darwin_thread *main_thread = process->main_thread;
    if (state->main == nullptr && main_thread != nullptr && main_thread->run_loop != nullptr) {
        main_runner *runner = calloc(1, sizeof(*runner));
        runner->references = 2;
        pthread_mutex_init(&runner->lock, nullptr);
        pthread_cond_init(&runner->cond, nullptr);
        runner->tail = &runner->head;
        runner->ref = (darwin_process_ref){.container = process->container, .pid = process->pid,
                                           .serial = process->serial};
        runner->thread = main_thread->pthread;
        runner->run_loop = (CFRunLoopRef)CFRetain(main_thread->run_loop);
        CFRunLoopSourceContext context = {.info = runner, .perform = runner_perform};
        runner->source = CFRunLoopSourceCreate(nullptr, 0, &context);
        CFRunLoopAddSource(runner->run_loop, runner->source, kCFRunLoopCommonModes);
        state->main = main_queue_claim(process, state);
        dispatch_set_target_queue(state->main, state->root);
        dispatch_queue_set_specific(state->main, &main_key, runner, runner_release);
        dispatch_activate(state->main);
        runner->queue = state->main;
        runner->executor = darwin_main_executor_create(runner, &runner->executor_ref);
        main_executor_register(runner->executor_ref.identity, true);
        state->runner = runner;
    }
    void *queue = state->main;
    pthread_mutex_unlock(&state->lock);
    return queue;
}

void *darwin_dispatch_main_run_loop(darwin_process *process) {
    darwin_thread *main_thread = process->main_thread;
    return main_thread == nullptr ? nullptr : main_thread->run_loop;
}

void darwin_dispatch_thread_start(darwin_thread *thread) {
    if (thread->run_loop == nullptr) {
        thread->run_loop = (void *)CFRetain(CFRunLoopGetCurrent());
    }
}

void darwin_dispatch_thread_free(darwin_thread *thread) {
    if (thread->run_loop != nullptr) {
        CFRelease(thread->run_loop);
    }
}

// The main run loop of a guest is the run loop of its main thread.
static CFRunLoopRef guest_run_loop_get_main(void) {
    darwin_process *process = darwin_process_current();
    CFRunLoopRef run_loop = process == nullptr ? nullptr : darwin_dispatch_main_run_loop(process);
    return run_loop != nullptr ? run_loop : CFRunLoopGetMain();
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFRunLoopGetMain", guest_run_loop_get_main)

bool darwin_dispatch_is_main_thread(void) {
    darwin_thread *thread = darwin_thread_current();
    return thread != nullptr && thread->process->main_thread == thread;
}

static void main_run_loop(void *argument) {
    (void)argument;
    for (;;) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0e10, false);
    }
}

void darwin_dispatch_main(void) {
    darwin_dispatch_main_queue(darwin_process_current());
    darwin_host_call(main_run_loop, nullptr);
    __builtin_unreachable();
}

// MARK: - Watchers

typedef enum {
    WATCH_PROC,
    WATCH_SIGNAL,
} watch_kind;

typedef struct watcher {
    watch_kind kind;
    // The process that created the source.
    darwin_process *owner;
    darwin_container *container;
    // The process watched (WATCH_PROC) or the signal (WATCH_SIGNAL).
    pid_t pid;
    int signal;
    unsigned long mask;
    dispatch_source_t source;
    struct watcher *next;
} watcher;

static watcher *watchers;
static pthread_mutex_t watchers_lock = PTHREAD_MUTEX_INITIALIZER;

static void watch_add(watcher *entry) {
    dispatch_retain(entry->source);
    pthread_mutex_lock(&watchers_lock);
    entry->next = watchers;
    watchers = entry;
    pthread_mutex_unlock(&watchers_lock);
}

void darwin_dispatch_signal_locked(darwin_process *process, int signal) {
    pthread_mutex_lock(&watchers_lock);
    for (watcher *entry = watchers; entry != nullptr; entry = entry->next) {
        if (entry->kind == WATCH_SIGNAL && entry->owner == process && entry->signal == signal) {
            dispatch_source_merge_data(entry->source, 1);
        }
    }
    pthread_mutex_unlock(&watchers_lock);
}

void darwin_dispatch_exit_locked(darwin_process *process) {
    pthread_mutex_lock(&watchers_lock);
    for (watcher *entry = watchers; entry != nullptr; entry = entry->next) {
        if (entry->kind == WATCH_PROC && entry->container == process->container && entry->pid == process->pid &&
            (entry->mask & DISPATCH_PROC_EXIT) != 0) {
            dispatch_source_merge_data(entry->source, DISPATCH_PROC_EXIT);
        }
    }
    pthread_mutex_unlock(&watchers_lock);
}

static void watch_process_exit(darwin_process *process) {
    pthread_mutex_lock(&watchers_lock);
    for (watcher **link = &watchers; *link != nullptr;) {
        watcher *entry = *link;
        if (entry->owner == process) {
            *link = entry->next;
            dispatch_release(entry->source);
            free(entry);
            continue;
        }
        link = &entry->next;
    }
    pthread_mutex_unlock(&watchers_lock);
}

static void notify_process_exit(uint64_t serial);

void darwin_dispatch_process_exit(darwin_process *process) {
    watch_process_exit(process);
    notify_process_exit(process->serial);
    darwin_dispatch *state = process->dispatch;
    if (state == nullptr) {
        return;
    }
    process->dispatch = nullptr;
    if (state->runner != nullptr) {
        main_executor_register(state->runner->executor_ref.identity, false);
        runner_close(state->runner);
        runner_release(state->runner);
        if (state->main_own) {
            queue_release_pinned(state->main, state->main_xref_cnt);
        }
    }
    // Blocks still queued find the process gone and do not run.
    queue_release_pinned(state->root, state->root_xref_cnt);
    pthread_mutex_destroy(&state->lock);
    free(state);
}

// MARK: - Queues of the current process

static dispatch_queue_t process_root(void) {
    darwin_process *process = darwin_process_current();
    return process == nullptr ? nullptr : dispatch_state(process)->root;
}

// The queue that `queue`, as guest code names it, is for the current process: the process's root queue for none or a
// global queue, and its main queue for the main queue.
static dispatch_queue_t queue_for(dispatch_queue_t queue) {
    darwin_process *process = darwin_process_current();
    if (process == nullptr) {
        return queue;
    }
    if (queue == nullptr) {
        return dispatch_state(process)->root;
    }
    if ((uintptr_t)queue == host_main_queue) {
        dispatch_queue_t main = darwin_dispatch_main_queue(process);
        return main != nullptr ? main : queue;
    }
    return queue;
}

void *darwin_dispatch_queue_for(void *queue) {
    return queue_for(queue);
}

bool darwin_dispatch_target_root(void *object, darwin_process_ref ref) {
    darwin_container *container = ref.container;
    pthread_mutex_lock(&container->lock);
    darwin_process *process = darwin_process_find_locked(container, ref.pid);
    bool found = process != nullptr && process->serial == ref.serial && process->domain != nullptr;
    if (found) {
        dispatch_set_target_queue(object, dispatch_state(process)->root);
    }
    pthread_mutex_unlock(&container->lock);
    return found;
}

void darwin_dispatch_run(darwin_process_ref ref, void (*function)(void *), void *argument) {
    item_run(ref, function, argument);
}

static bool queue_is_main(dispatch_queue_t queue) {
    darwin_process *process = darwin_process_current();
    if ((uintptr_t)queue == host_main_queue) {
        return true;
    }
    darwin_dispatch *state = process == nullptr ? nullptr : process->dispatch;
    return state != nullptr && state->main == queue;
}

// Barriers on the root queue of a process, which stands in for the global queues, are plain submissions, as on those.
bool darwin_dispatch_is_root(dispatch_queue_t queue) {
    darwin_process *process = darwin_process_current();
    darwin_dispatch *state = process == nullptr ? nullptr : process->dispatch;
    return state != nullptr && state->root == queue;
}

// MARK: - Work items

typedef struct {
    darwin_process_ref ref;
    void *context;
    dispatch_function_t function;
} function_item;

static void function_item_call(void *raw) {
    function_item *item = raw;
    darwin_guest_call_function(item->function, item->context);
}

static void function_item_run(void *raw) {
    function_item *item = raw;
    item_run(item->ref, function_item_call, item);
    free(item);
}

// Wraps a function work item so that it runs in the current process.
static void function_wrap(void **context, dispatch_function_t *function) {
    function_item *item = malloc(sizeof(*item));
    *item = (function_item){.ref = darwin_context_current(), .context = *context, .function = *function};
    *context = item;
    *function = function_item_run;
}

typedef struct {
    void (^block)(void);
    // The block is the copy of a work item that runs once, released after it ran.
    bool once;
} block_call;

static void block_call_run(void *raw) {
    block_call *call = raw;
    darwin_guest_call_block(call->block);
    if (call->once) {
        Block_release(call->block);
    }
}

// Guest blocks are released in their process, since that may run guest code (their dispose helpers): a work item
// releases its block once it ran, and a handler with the wrapper, which libdispatch releases on a thread of no process.
// Blocks that never run are left to their process.
void *darwin_dispatch_wrap(const void *raw) {
    void (^copy)(void) = Block_copy((void (^)(void))raw);
    void *block = copy;
    darwin_process_ref ref = darwin_context_current();
    return Block_copy(^{
      block_call call = {(void (^)(void))block, true};
      item_run(ref, block_call_run, &call);
    });
}

static void block_release(void *block) {
    Block_release(block);
}

// A dispatch object, which blocks retain when they capture it.
typedef __attribute__((NSObject)) dispatch_data_t retained_data;

// An object that releases `block` in the process `ref` names once it is gone; a block of a process that is gone stays.
static retained_data release_with(darwin_process_ref ref, void *block) {
    static const char byte;
    return dispatch_data_create(&byte, 1, nullptr, ^{
      darwin_context_run(ref, block_release, block);
    });
}

void *darwin_dispatch_wrap_handler(const void *raw) {
    void (^copy)(void) = Block_copy((void (^)(void))raw);
    void *block = copy;
    darwin_process_ref ref = darwin_context_current();
    retained_data holder = release_with(ref, block);
    void (^wrapper)(void) = Block_copy(^{
      (void)holder;
      block_call call = {(void (^)(void))block, false};
      item_run(ref, block_call_run, &call);
    });
    dispatch_release(holder);
    return wrapper;
}

void darwin_dispatch_perform(void (^block)(void)) {
    block_call call = {block, false};
    item_run(ref_current(), block_call_run, &call);
}

#define WRAPPED(block, call)                                                                                           \
    do {                                                                                                               \
        dispatch_block_t wrapped = darwin_dispatch_wrap(block);                                                        \
        call;                                                                                                          \
        Block_release(wrapped);                                                                                        \
    } while (0)

void shim_dispatch_async(dispatch_queue_t queue, dispatch_block_t block) {
    WRAPPED(block, dispatch_async(queue_for(queue), wrapped));
}
DARWIN_SHIM(dispatch_async)

void shim_dispatch_async_f(dispatch_queue_t queue, void *context, dispatch_function_t function) {
    function_wrap(&context, &function);
    dispatch_async_f(queue_for(queue), context, function);
}
DARWIN_SHIM(dispatch_async_f)

void shim_dispatch_barrier_async(dispatch_queue_t queue, dispatch_block_t block) {
    queue = queue_for(queue);
    WRAPPED(block, darwin_dispatch_is_root(queue) ? dispatch_async(queue, wrapped)
                                                  : dispatch_barrier_async(queue, wrapped));
}
DARWIN_SHIM(dispatch_barrier_async)

void shim_dispatch_barrier_async_f(dispatch_queue_t queue, void *context, dispatch_function_t function) {
    function_wrap(&context, &function);
    queue = queue_for(queue);
    darwin_dispatch_is_root(queue) ? dispatch_async_f(queue, context, function)
                                   : dispatch_barrier_async_f(queue, context, function);
}
DARWIN_SHIM(dispatch_barrier_async_f)

void shim_dispatch_after(dispatch_time_t when, dispatch_queue_t queue, dispatch_block_t block) {
    WRAPPED(block, dispatch_after(when, queue_for(queue), wrapped));
}
DARWIN_SHIM(dispatch_after)

void shim_dispatch_after_f(dispatch_time_t when, dispatch_queue_t queue, void *context, dispatch_function_t function) {
    function_wrap(&context, &function);
    dispatch_after_f(when, queue_for(queue), context, function);
}
DARWIN_SHIM(dispatch_after_f)

void shim_dispatch_group_async(dispatch_group_t group, dispatch_queue_t queue, dispatch_block_t block) {
    WRAPPED(block, dispatch_group_async(group, queue_for(queue), wrapped));
}
DARWIN_SHIM(dispatch_group_async)

void shim_dispatch_group_async_f(dispatch_group_t group, dispatch_queue_t queue, void *context,
                                 dispatch_function_t function) {
    function_wrap(&context, &function);
    dispatch_group_async_f(group, queue_for(queue), context, function);
}
DARWIN_SHIM(dispatch_group_async_f)

void shim_dispatch_group_notify(dispatch_group_t group, dispatch_queue_t queue, dispatch_block_t block) {
    WRAPPED(block, dispatch_group_notify(group, queue_for(queue), wrapped));
}
DARWIN_SHIM(dispatch_group_notify)

void shim_dispatch_group_notify_f(dispatch_group_t group, dispatch_queue_t queue, void *context,
                                  dispatch_function_t function) {
    function_wrap(&context, &function);
    dispatch_group_notify_f(group, queue_for(queue), context, function);
}
DARWIN_SHIM(dispatch_group_notify_f)

// Synchronous submissions run the work on the calling thread, which hands work of the main queue to the main thread.
// They wait for the queue in host lock waits, which the runtime signal leaves alone (see host_wait_of in
// darwin_thread.c): when the process ends, the thread that has the queue ends and hands it on, and the waiting thread
// skips the work (see darwin_context_run) and ends on its way back.
//
// libdispatch relies on the caller's reference to the queue meanwhile, which for a queue that stands in for the main
// or a global queue is the runtime's, released as the process ends while such a thread may still have the queue. They
// hold an internal reference, which pinning leaves alone, until they are back. libdispatch exports the functions for
// that only privately; on a system without them, nothing holds the queue, and a thread that waits to run on such a
// queue as its process ends may find the queue released.
typedef void *(*object_retain_internal)(void *object);
typedef void (*object_release_internal)(void *object);
static object_retain_internal retain_internal;
static object_release_internal release_internal;

static dispatch_queue_t sync_begin(dispatch_queue_t queue) {
    queue = queue_for(queue);
    if (retain_internal != nullptr && release_internal != nullptr) {
        retain_internal((void *)queue);
    }
    return queue;
}

static void sync_end(dispatch_queue_t queue) {
    if (retain_internal != nullptr && release_internal != nullptr) {
        release_internal((void *)queue);
    }
    darwin_thread_exit_if_doomed();
}

void shim_dispatch_sync(dispatch_queue_t queue, dispatch_block_t block) {
    queue = sync_begin(queue);
    WRAPPED(block, dispatch_sync(queue, wrapped));
    sync_end(queue);
}
DARWIN_SHIM(dispatch_sync)

void shim_dispatch_sync_f(dispatch_queue_t queue, void *context, dispatch_function_t function) {
    function_wrap(&context, &function);
    queue = sync_begin(queue);
    dispatch_sync_f(queue, context, function);
    sync_end(queue);
}
DARWIN_SHIM(dispatch_sync_f)

void shim_dispatch_barrier_sync(dispatch_queue_t queue, dispatch_block_t block) {
    queue = sync_begin(queue);
    WRAPPED(block, darwin_dispatch_is_root(queue) ? dispatch_sync(queue, wrapped)
                                                  : dispatch_barrier_sync(queue, wrapped));
    sync_end(queue);
}
DARWIN_SHIM(dispatch_barrier_sync)

void shim_dispatch_barrier_sync_f(dispatch_queue_t queue, void *context, dispatch_function_t function) {
    function_wrap(&context, &function);
    queue = sync_begin(queue);
    darwin_dispatch_is_root(queue) ? dispatch_sync_f(queue, context, function)
                                   : dispatch_barrier_sync_f(queue, context, function);
    sync_end(queue);
}
DARWIN_SHIM(dispatch_barrier_sync_f)

void shim_dispatch_async_and_wait(dispatch_queue_t queue, dispatch_block_t block) {
    queue = sync_begin(queue);
    WRAPPED(block, dispatch_async_and_wait(queue, wrapped));
    sync_end(queue);
}
DARWIN_SHIM(dispatch_async_and_wait)

void shim_dispatch_async_and_wait_f(dispatch_queue_t queue, void *context, dispatch_function_t function) {
    function_wrap(&context, &function);
    queue = sync_begin(queue);
    dispatch_async_and_wait_f(queue, context, function);
    sync_end(queue);
}
DARWIN_SHIM(dispatch_async_and_wait_f)

void shim_dispatch_barrier_async_and_wait(dispatch_queue_t queue, dispatch_block_t block) {
    queue = sync_begin(queue);
    WRAPPED(block, darwin_dispatch_is_root(queue) ? dispatch_async_and_wait(queue, wrapped)
                                                  : dispatch_barrier_async_and_wait(queue, wrapped));
    sync_end(queue);
}
DARWIN_SHIM(dispatch_barrier_async_and_wait)

void shim_dispatch_barrier_async_and_wait_f(dispatch_queue_t queue, void *context, dispatch_function_t function) {
    function_wrap(&context, &function);
    queue = sync_begin(queue);
    darwin_dispatch_is_root(queue) ? dispatch_async_and_wait_f(queue, context, function)
                                   : dispatch_barrier_async_and_wait_f(queue, context, function);
    sync_end(queue);
}
DARWIN_SHIM(dispatch_barrier_async_and_wait_f)

typedef struct {
    void (^block)(size_t);
    void *context;
    void (*function)(void *, size_t);
    size_t index;
} apply_item;

static void apply_item_call(void *raw) {
    apply_item *item = raw;
    if (item->block != nullptr) {
        DARWIN_GUEST_CALL(void (*)(const void *, const void *, size_t))(darwin_block_function(item->block), item->block,
                                                                       item->index);
    } else {
        DARWIN_GUEST_CALL(void (*)(void (*)(void *, size_t), void *, size_t))(item->function, item->context,
                                                                             item->index);
    }
}

void shim_dispatch_apply(size_t iterations, dispatch_queue_t queue, void (^block)(size_t)) {
    darwin_process_ref ref = darwin_context_current();
    dispatch_apply(iterations, queue == nullptr ? DISPATCH_APPLY_AUTO : queue_for(queue), ^(size_t index) {
      apply_item item = {.block = block, .index = index};
      darwin_context_run(ref, apply_item_call, &item);
    });
    darwin_thread_exit_if_doomed();
}
DARWIN_SHIM(dispatch_apply)

void shim_dispatch_apply_f(size_t iterations, dispatch_queue_t queue, void *context,
                           void (*function)(void *, size_t)) {
    darwin_process_ref ref = darwin_context_current();
    dispatch_apply(iterations, queue == nullptr ? DISPATCH_APPLY_AUTO : queue_for(queue), ^(size_t index) {
      apply_item item = {.context = context, .function = function, .index = index};
      darwin_context_run(ref, apply_item_call, &item);
    });
    darwin_thread_exit_if_doomed();
}
DARWIN_SHIM(dispatch_apply_f)

// MARK: - Queue creation

dispatch_queue_t shim_dispatch_get_global_queue(intptr_t identifier, uintptr_t flags) {
    dispatch_queue_t root = process_root();
    return root != nullptr ? root : (dispatch_queue_t)dispatch_get_global_queue(identifier, flags);
}
DARWIN_SHIM(dispatch_get_global_queue)

dispatch_queue_t shim_dispatch_queue_create_with_target(const char *label, dispatch_queue_attr_t attributes,
                                                        dispatch_queue_t target) {
    return dispatch_queue_create_with_target(label, attributes, queue_for(target));
}
DARWIN_SHIM(dispatch_queue_create_with_target)

// Queues of dispatch_queue_create with no attributes but concurrency stay retargetable while unused, so those are
// created as such and then retargeted. Others are created inactive to take the target, as their attributes make them
// fixed once active; queue attributes are interned, so an inactive one makes itself.
dispatch_queue_t shim_dispatch_queue_create(const char *label, dispatch_queue_attr_t attributes) {
    dispatch_queue_t root = process_root();
    if (root == nullptr) {
        return dispatch_queue_create(label, attributes);
    }
    if (attributes == nullptr || attributes == DISPATCH_QUEUE_CONCURRENT) {
        dispatch_queue_t queue = dispatch_queue_create(label, attributes);
        dispatch_set_target_queue(queue, root);
        return queue;
    }
    dispatch_queue_attr_t inactive = dispatch_queue_attr_make_initially_inactive(attributes);
    dispatch_queue_t queue = dispatch_queue_create(label, inactive);
    dispatch_set_target_queue(queue, root);
    if (inactive != attributes) {
        dispatch_activate(queue);
    }
    return queue;
}
DARWIN_SHIM(dispatch_queue_create)

// Workloops take no target, so they name their process themselves.
dispatch_workloop_t shim_dispatch_workloop_create_inactive(const char *label) {
    dispatch_workloop_t workloop = dispatch_workloop_create_inactive(label);
    darwin_process *process = darwin_process_current();
    if (process != nullptr) {
        dispatch_queue_set_specific(workloop, &process_key, ref_copy(process), free);
    }
    return workloop;
}
DARWIN_SHIM(dispatch_workloop_create_inactive)

dispatch_workloop_t shim_dispatch_workloop_create(const char *label) {
    dispatch_workloop_t workloop = shim_dispatch_workloop_create_inactive(label);
    dispatch_activate(workloop);
    return workloop;
}
DARWIN_SHIM(dispatch_workloop_create)

void shim_dispatch_set_target_queue(dispatch_object_t object, dispatch_queue_t queue) {
    dispatch_set_target_queue(object, queue_for(queue));
}
DARWIN_SHIM(dispatch_set_target_queue)

// MARK: - Assertions

void shim_dispatch_assert_queue(dispatch_queue_t queue) {
    if (darwin_thread_current() != nullptr && queue_is_main(queue)) {
        if (!darwin_dispatch_is_main_thread()) {
            darwin_log("BUG IN CLIENT OF LIBDISPATCH: Assertion failed: Block was expected to execute on queue "
                       "[com.apple.main-thread]\n");
            abort();
        }
        return;
    }
    dispatch_assert_queue(queue);
}
DARWIN_SHIM(dispatch_assert_queue)

void shim_dispatch_assert_queue_not(dispatch_queue_t queue) {
    if (darwin_thread_current() != nullptr && queue_is_main(queue)) {
        if (darwin_dispatch_is_main_thread()) {
            darwin_log("BUG IN CLIENT OF LIBDISPATCH: Assertion failed: Block was not expected to execute on queue "
                       "[com.apple.main-thread]\n");
            abort();
        }
        return;
    }
    dispatch_assert_queue_not(queue);
}
DARWIN_SHIM(dispatch_assert_queue_not)

void shim_dispatch_assert_queue_barrier(dispatch_queue_t queue) {
    if (darwin_thread_current() != nullptr && queue_is_main(queue)) {
        shim_dispatch_assert_queue(queue);
        return;
    }
    dispatch_assert_queue_barrier(queue);
}
DARWIN_SHIM(dispatch_assert_queue_barrier)

[[noreturn]] void shim_dispatch_main(void) {
    darwin_dispatch_main();
}
DARWIN_SHIM(dispatch_main)

// MARK: - Waits

// Nanoseconds from now until the dispatch time `when`; UINT64_MAX for DISPATCH_TIME_FOREVER.
static uint64_t dispatch_remaining(dispatch_time_t when) {
    enum : uint64_t {
        WALLTIME_MASK = 1ull << 63,
        CONTINUOUS_MASK = 1ull << 62,
        WALLTIME_NOW = ~1ull,
    };
    if (when == DISPATCH_TIME_FOREVER) {
        return UINT64_MAX;
    }
    if (when == DISPATCH_TIME_NOW || when == WALLTIME_NOW) {
        return 0;
    }
    int64_t remaining;
    if ((when & WALLTIME_MASK) != 0) {
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        remaining = -(int64_t)when - ((int64_t)now.tv_sec * 1000000000 + now.tv_nsec);
    } else {
        static mach_timebase_info_data_t timebase;
        if (timebase.denom == 0) {
            mach_timebase_info(&timebase);
        }
        uint64_t now = (when & CONTINUOUS_MASK) != 0 ? mach_continuous_time() : mach_absolute_time();
        uint64_t ticks = when & ~CONTINUOUS_MASK;
        remaining = ticks <= now ? 0 : (int64_t)((ticks - now) * timebase.numer / timebase.denom);
    }
    return remaining <= 0 ? 0 : (uint64_t)remaining;
}

// libdispatch waits for groups and blocks in lock waits, which the runtime signal leaves alone (see host_wait_of in
// darwin_thread.c), so guest waits for them wait in the runtime for a notification instead: signals interrupt that
// wait and the end of the process ends it, with no polling. Notifications run on a serial queue of the runtime and
// wake the waiter through an entry, which holds the object meanwhile so that its address names no other. Entries are
// runtime memory, which a notification may reach after the process of its waiters ended.
//
// A block finishes once and for good, so the waits for a block share one entry until it fires.
//
// A group can empty and fill again any number of times, and a notification fires for the first emptying after it was
// registered, or at once if the group is empty then; libdispatch orders that against the group's state. So each wait
// for a group registers a notification of its own, and the wait begins with it. A notification cannot be taken back,
// so a wait that times out or ends leaves its entry for the later waits of the process on the group, which would pile
// up otherwise: such an entry stands for a registration made now once the notification queue has run everything
// queued before (notify_flush), as an emptying since its registration would have fired it by then. One emptying slips
// through: a thread that leaves the group, emptying it, may be preempted before libdispatch queues the notification,
// while another enters the group again and a new wait flushes the queue and takes the entry; the notification then
// fires for an emptying that happened before that wait began.
typedef struct notify_entry {
    struct notify_entry *next;
    // The list that holds the entry, if any, guarded by `notify_lock`.
    struct notify_entry **list;
    darwin_process_ref ref;
    const void *object;
    void (*release)(const void *object);
    // Set with `notify_lock` held.
    _Atomic uint32_t done;
    _Atomic uint32_t refs;
} notify_entry;

static os_unfair_lock notify_lock = OS_UNFAIR_LOCK_INIT;
static dispatch_queue_t notify_queue;
// Entries that the waits for a block share.
static notify_entry *block_entries;
// Entries of groups that no wait waits on, each with a reference of the list.
static notify_entry *group_leftovers;

static void notify_entry_release(void *raw) {
    notify_entry *entry = raw;
    if (atomic_fetch_sub_explicit(&entry->refs, 1, memory_order_acq_rel) == 1) {
        free(entry);
    }
}

static void notify_link_locked(notify_entry *entry, notify_entry **list) {
    entry->list = list;
    entry->next = *list;
    *list = entry;
}

static void notify_unlink_locked(notify_entry *entry) {
    if (entry->list == nullptr) {
        return;
    }
    for (notify_entry **link = entry->list; *link != nullptr; link = &(*link)->next) {
        if (*link == entry) {
            *link = entry->next;
            break;
        }
    }
    entry->list = nullptr;
}

static notify_entry *notify_find_locked(notify_entry *list, const void *object, uint64_t serial) {
    for (notify_entry *entry = list; entry != nullptr; entry = entry->next) {
        if (entry->object == object && entry->ref.serial == serial) {
            return entry;
        }
    }
    return nullptr;
}

static void notify_entry_wake(void *raw) {
    darwin_futex_wake(&((notify_entry *)raw)->done, UINT32_MAX);
}

static void notify_entry_fire(void *raw) {
    notify_entry *entry = raw;
    os_unfair_lock_lock(&notify_lock);
    bool leftover = entry->list == &group_leftovers;
    notify_unlink_locked(entry);
    atomic_store_explicit(&entry->done, 1, memory_order_release);
    os_unfair_lock_unlock(&notify_lock);
    darwin_context_run(entry->ref, notify_entry_wake, entry);
    if (entry->release != nullptr) {
        entry->release(entry->object);
    }
    if (leftover) {
        notify_entry_release(entry);
    }
    notify_entry_release(entry);
}

// A new entry for `object`, with a reference for the notification and one for the caller, which registers the
// notification. It holds `object` with `retain` until the notification fires.
static notify_entry *notify_entry_create(darwin_process_ref ref, const void *object, void (*retain)(const void *object),
                                         void (*release)(const void *object)) {
    notify_entry *entry = calloc(1, sizeof(*entry));
    if (entry == nullptr) {
        return nullptr;
    }
    entry->ref = ref;
    entry->object = object;
    entry->release = release;
    atomic_init(&entry->refs, 2);
    if (retain != nullptr) {
        retain(object);
    }
    return entry;
}

// Waits until `entry` fires or `timeout` passes, and gives up the caller's reference with `leave`, which also runs if
// the thread ends meanwhile.
static intptr_t notify_wait(notify_entry *entry, dispatch_time_t timeout, void (*leave)(void *entry)) {
    uint64_t remaining = dispatch_remaining(timeout);
    struct timespec deadline;
    if (remaining != UINT64_MAX) {
        clock_gettime(CLOCK_REALTIME, &deadline);
        uint64_t total = (uint64_t)deadline.tv_nsec + remaining % 1000000000;
        deadline.tv_sec += (time_t)(remaining / 1000000000 + total / 1000000000);
        deadline.tv_nsec = (long)(total % 1000000000);
    }
    darwin_call_hold(entry, leave);
    intptr_t result = 0;
    while (atomic_load_explicit(&entry->done, memory_order_acquire) == 0) {
        darwin_futex_result wait =
            darwin_futex_wait(&entry->done, 0, remaining == UINT64_MAX ? nullptr : &deadline);
        if (wait == DARWIN_FUTEX_INTERRUPTED) {
            darwin_signals_deliver();
        } else if (wait == DARWIN_FUTEX_TIMEOUT && atomic_load_explicit(&entry->done, memory_order_acquire) == 0) {
            result = KERN_OPERATION_TIMED_OUT;
            break;
        }
    }
    darwin_call_unhold(entry);
    leave(entry);
    return result;
}

// Runs what the notification queue holds, by `timeout`. Returns whether it did.
static bool notify_flush(darwin_process_ref ref, dispatch_time_t timeout) {
    notify_entry *marker = notify_entry_create(ref, nullptr, nullptr, nullptr);
    if (marker == nullptr) {
        return false;
    }
    dispatch_async_f(notify_queue, marker, notify_entry_fire);
    return notify_wait(marker, timeout, notify_entry_release) == 0;
}

static void notified_group_retain(const void *object) {
    dispatch_retain((dispatch_group_t)object);
}

static void notified_group_release(const void *object) {
    dispatch_release((dispatch_group_t)object);
}

static void notified_block_retain(const void *object) {
    (void)Block_copy(object);
}

static void notified_block_release(const void *object) {
    Block_release(object);
}

// Gives up a wait's entry for a group, which stays for later waits if it did not fire.
static void group_entry_leave(void *raw) {
    notify_entry *entry = raw;
    os_unfair_lock_lock(&notify_lock);
    if (atomic_load_explicit(&entry->done, memory_order_relaxed) == 0) {
        atomic_fetch_add_explicit(&entry->refs, 1, memory_order_relaxed);
        notify_link_locked(entry, &group_leftovers);
    }
    os_unfair_lock_unlock(&notify_lock);
    notify_entry_release(entry);
}

// Takes an entry that an earlier wait of the process left on `group`, with the list's reference, or nullptr.
static notify_entry *group_leftover_take(dispatch_group_t group, uint64_t serial) {
    os_unfair_lock_lock(&notify_lock);
    notify_entry *entry = notify_find_locked(group_leftovers, group, serial);
    if (entry != nullptr) {
        notify_unlink_locked(entry);
    }
    os_unfair_lock_unlock(&notify_lock);
    return entry;
}

static bool group_leftover_exists(dispatch_group_t group, uint64_t serial) {
    os_unfair_lock_lock(&notify_lock);
    bool exists = notify_find_locked(group_leftovers, group, serial) != nullptr;
    os_unfair_lock_unlock(&notify_lock);
    return exists;
}

// Forgets the entries that waits of the process left or share; their notifications free them.
static void notify_process_exit(uint64_t serial) {
    os_unfair_lock_lock(&notify_lock);
    notify_entry **lists[] = {&group_leftovers, &block_entries};
    for (size_t index = 0; index < sizeof(lists) / sizeof(lists[0]); ++index) {
        for (notify_entry **link = lists[index]; *link != nullptr;) {
            notify_entry *entry = *link;
            if (entry->ref.serial == serial) {
                *link = entry->next;
                entry->list = nullptr;
                // The list's reference of a leftover; a block's entry has none of its own.
                if (lists[index] == &group_leftovers) {
                    notify_entry_release(entry);
                }
            } else {
                link = &entry->next;
            }
        }
    }
    os_unfair_lock_unlock(&notify_lock);
}

intptr_t shim_dispatch_group_wait(dispatch_group_t group, dispatch_time_t timeout) {
    intptr_t now = dispatch_group_wait(group, DISPATCH_TIME_NOW);
    if (now == 0 || dispatch_remaining(timeout) == 0) {
        return now;
    }
    darwin_process_ref ref = darwin_context_current();
    notify_entry *entry = nullptr;
    if (group_leftover_exists(group, ref.serial)) {
        if (!notify_flush(ref, timeout)) {
            return dispatch_remaining(timeout) == 0 ? KERN_OPERATION_TIMED_OUT : dispatch_group_wait(group, timeout);
        }
        entry = group_leftover_take(group, ref.serial);
    }
    if (entry == nullptr) {
        entry = notify_entry_create(ref, group, notified_group_retain, notified_group_release);
        if (entry == nullptr) {
            return dispatch_group_wait(group, timeout);
        }
        dispatch_group_notify_f(group, notify_queue, entry, notify_entry_fire);
    }
    return notify_wait(entry, timeout, group_entry_leave);
}
DARWIN_SHIM(dispatch_group_wait)

intptr_t shim_dispatch_block_wait(dispatch_block_t block, dispatch_time_t timeout) {
    if (dispatch_remaining(timeout) == 0) {
        return dispatch_block_wait(block, timeout);
    }
    darwin_process_ref ref = darwin_context_current();
    os_unfair_lock_lock(&notify_lock);
    notify_entry *entry = notify_find_locked(block_entries, block, ref.serial);
    if (entry != nullptr) {
        atomic_fetch_add_explicit(&entry->refs, 1, memory_order_relaxed);
        os_unfair_lock_unlock(&notify_lock);
        return notify_wait(entry, timeout, notify_entry_release);
    }
    entry = notify_entry_create(ref, block, notified_block_retain, notified_block_release);
    if (entry == nullptr) {
        os_unfair_lock_unlock(&notify_lock);
        return dispatch_block_wait(block, timeout);
    }
    notify_link_locked(entry, &block_entries);
    os_unfair_lock_unlock(&notify_lock);
    dispatch_block_notify(block, notify_queue, ^{
      notify_entry_fire(entry);
    });
    return notify_wait(entry, timeout, notify_entry_release);
}
DARWIN_SHIM(dispatch_block_wait)

// MARK: - Sources

// Host sources and channels keep their descriptors past the call, so they get duplicates of their own, which the guest
// cannot close under them.

static char descriptor_key;

// Closes `fd` once `object` is gone: a source drops its kevent registration before that.
static void close_after_object(void *object, int fd) {
    static const char byte;
    dispatch_data_t holder = dispatch_data_create(&byte, 1, nullptr, ^{
      close(fd);
    });
    objc_setAssociatedObject((id)object, &descriptor_key, (id)(void *)holder, OBJC_ASSOCIATION_RETAIN);
    dispatch_release(holder);
}

dispatch_source_t shim_dispatch_source_create(dispatch_source_type_t type, uintptr_t handle, uintptr_t mask,
                                              dispatch_queue_t queue) {
    darwin_process *process = darwin_process_current();
    queue = queue_for(queue);
    if (process == nullptr) {
        return dispatch_source_create(type, handle, mask, queue);
    }
    if (type == DISPATCH_SOURCE_TYPE_PROC || type == DISPATCH_SOURCE_TYPE_SIGNAL) {
        // Guest pids and signals are the runtime's, so the runtime feeds these sources.
        bool proc = type == DISPATCH_SOURCE_TYPE_PROC;
        dispatch_source_t source =
            dispatch_source_create(proc ? DISPATCH_SOURCE_TYPE_DATA_OR : DISPATCH_SOURCE_TYPE_DATA_ADD, 0, 0, queue);
        watcher *entry = calloc(1, sizeof(*entry));
        *entry = (watcher){
            .kind = proc ? WATCH_PROC : WATCH_SIGNAL,
            .owner = process,
            .container = process->container,
            .pid = proc ? (pid_t)handle : 0,
            .signal = proc ? 0 : (int)handle,
            .mask = mask,
            .source = source,
        };
        // A process that already exited fires the source at once, as kevent reports the exit of a zombie.
        pthread_mutex_lock(&process->container->lock);
        watch_add(entry);
        darwin_process *target = proc ? darwin_process_find_locked(process->container, (pid_t)handle) : nullptr;
        if (target != nullptr && target->state == DARWIN_PROCESS_ZOMBIE && (mask & DISPATCH_PROC_EXIT) != 0) {
            dispatch_source_merge_data(source, DISPATCH_PROC_EXIT);
        }
        pthread_mutex_unlock(&process->container->lock);
        return source;
    }
    if (type == DISPATCH_SOURCE_TYPE_MACH_RECV || type == DISPATCH_SOURCE_TYPE_MACH_SEND) {
        // Guest port names are not host ports; messages never reach them, so the source never fires.
        return dispatch_source_create(DISPATCH_SOURCE_TYPE_DATA_OR, 0, 0, queue);
    }
    if (type == DISPATCH_SOURCE_TYPE_READ || type == DISPATCH_SOURCE_TYPE_WRITE ||
        type == DISPATCH_SOURCE_TYPE_VNODE) {
        darwin_file *file = darwin_fd_get(process, (int)handle);
        if (file == nullptr) {
            return nullptr;
        }
        int fd = file->fd < 0 ? -1 : fcntl(file->fd, F_DUPFD_CLOEXEC, 0);
        darwin_file_release(file);
        if (fd < 0) {
            return dispatch_source_create(DISPATCH_SOURCE_TYPE_DATA_OR, 0, 0, queue);
        }
        dispatch_source_t source = dispatch_source_create(type, (uintptr_t)fd, mask, queue);
        if (source == nullptr) {
            close(fd);
            return nullptr;
        }
        close_after_object(source, fd);
        return source;
    }
    return dispatch_source_create(type, handle, mask, queue);
}
DARWIN_SHIM(dispatch_source_create)

void shim_dispatch_source_set_event_handler(dispatch_source_t source, dispatch_block_t handler) {
    if (handler == nullptr) {
        dispatch_source_set_event_handler(source, nullptr);
        return;
    }
    dispatch_block_t wrapped = darwin_dispatch_wrap_handler(handler);
    dispatch_source_set_event_handler(source, wrapped);
    Block_release(wrapped);
}
DARWIN_SHIM(dispatch_source_set_event_handler)

void shim_dispatch_source_set_cancel_handler(dispatch_source_t source, dispatch_block_t handler) {
    if (handler == nullptr) {
        dispatch_source_set_cancel_handler(source, nullptr);
        return;
    }
    dispatch_block_t wrapped = darwin_dispatch_wrap_handler(handler);
    dispatch_source_set_cancel_handler(source, wrapped);
    Block_release(wrapped);
}
DARWIN_SHIM(dispatch_source_set_cancel_handler)

void shim_dispatch_source_set_registration_handler(dispatch_source_t source, dispatch_block_t handler) {
    if (handler == nullptr) {
        dispatch_source_set_registration_handler(source, nullptr);
        return;
    }
    dispatch_block_t wrapped = darwin_dispatch_wrap_handler(handler);
    dispatch_source_set_registration_handler(source, wrapped);
    Block_release(wrapped);
}
DARWIN_SHIM(dispatch_source_set_registration_handler)

// The _f handlers take the context of the source, which is read when they run.
void shim_dispatch_source_set_event_handler_f(dispatch_source_t source, dispatch_function_t handler) {
    shim_dispatch_source_set_event_handler(source, handler == nullptr ? nullptr : ^{
      darwin_guest_call_function(handler, dispatch_get_context(source));
    });
}
DARWIN_SHIM(dispatch_source_set_event_handler_f)

void shim_dispatch_source_set_cancel_handler_f(dispatch_source_t source, dispatch_function_t handler) {
    shim_dispatch_source_set_cancel_handler(source, handler == nullptr ? nullptr : ^{
      darwin_guest_call_function(handler, dispatch_get_context(source));
    });
}
DARWIN_SHIM(dispatch_source_set_cancel_handler_f)

// MARK: - I/O channels

// The handlers below hold copies of the guest handlers that they release in the process with their last calls, as
// darwin_dispatch_wrap does.

static void cleanup_call(void *raw) {
    apply_item *item = raw;
    DARWIN_GUEST_CALL(void (*)(const void *, const void *, size_t))(darwin_block_function(item->block), item->block,
                                                                   item->index);
    Block_release(item->block);
}

// libdispatch guards the descriptor of a channel against close until its cleanup handler is due.
dispatch_io_t shim_dispatch_io_create(dispatch_io_type_t type, int fd, dispatch_queue_t queue,
                                      void (^cleanup)(int error)) {
    int host = darwin_fd_host_dup(fd);
    darwin_process_ref ref = darwin_context_current();
    void *copy = cleanup == nullptr ? nullptr : Block_copy(cleanup);
    return dispatch_io_create(type, host, queue_for(queue), ^(int error) {
      if (host >= 0) {
          close(host);
      }
      if (copy != nullptr) {
          apply_item item = {.block = (void (^)(size_t))copy, .index = (size_t)error};
          item_run(ref, cleanup_call, &item);
      }
    });
}
DARWIN_SHIM(dispatch_io_create)

typedef struct {
    void (^handler)(bool, dispatch_data_t, int);
    bool done;
    dispatch_data_t data;
    int error;
} io_item;

static void io_item_call(void *raw) {
    io_item *item = raw;
    DARWIN_GUEST_CALL(void (*)(const void *, const void *, bool, dispatch_data_t, int))(
        darwin_block_function(item->handler), item->handler, item->done, item->data, item->error);
    if (item->done) {
        Block_release(item->handler);
    }
}

#define IO_HANDLER(copy)                                                                                               \
    ^(bool done, dispatch_data_t data, int error) {                                                                    \
      io_item item = {.handler = (dispatch_io_handler_t)copy, .done = done, .data = data, .error = error};             \
      item_run(ref, io_item_call, &item);                                                                              \
    }

void shim_dispatch_io_read(dispatch_io_t channel, off_t offset, size_t length, dispatch_queue_t queue,
                           dispatch_io_handler_t handler) {
    darwin_process_ref ref = darwin_context_current();
    void *copy = Block_copy(handler);
    dispatch_io_read(channel, offset, length, queue_for(queue), IO_HANDLER(copy));
}
DARWIN_SHIM(dispatch_io_read)

void shim_dispatch_io_write(dispatch_io_t channel, off_t offset, dispatch_data_t data, dispatch_queue_t queue,
                            dispatch_io_handler_t handler) {
    darwin_process_ref ref = darwin_context_current();
    void *copy = Block_copy(handler);
    dispatch_io_write(channel, offset, data, queue_for(queue), IO_HANDLER(copy));
}
DARWIN_SHIM(dispatch_io_write)

void shim_dispatch_io_barrier(dispatch_io_t channel, dispatch_block_t barrier) {
    WRAPPED(barrier, dispatch_io_barrier(channel, wrapped));
}
DARWIN_SHIM(dispatch_io_barrier)

typedef struct {
    void (^handler)(dispatch_data_t, int);
    dispatch_data_t data;
    int error;
} transfer_item;

static void transfer_item_call(void *raw) {
    transfer_item *item = raw;
    DARWIN_GUEST_CALL(void (*)(const void *, const void *, dispatch_data_t, int))(darwin_block_function(item->handler),
                                                                              item->handler, item->data, item->error);
    Block_release(item->handler);
}

// libdispatch has relinquished the descriptor of dispatch_read and dispatch_write once their handlers are enqueued.
static void (^transfer_handler(int host, void (^handler)(dispatch_data_t, int)))(dispatch_data_t, int) {
    darwin_process_ref ref = darwin_context_current();
    void *copy = Block_copy(handler);
    return Block_copy(^(dispatch_data_t data, int error) {
      close(host);
      transfer_item item = {.handler = (void (^)(dispatch_data_t, int))copy, .data = data, .error = error};
      item_run(ref, transfer_item_call, &item);
    });
}

void shim_dispatch_read(int fd, size_t length, dispatch_queue_t queue, void (^handler)(dispatch_data_t, int)) {
    if (darwin_process_current() == nullptr) {
        dispatch_read(fd, length, queue, handler);
        return;
    }
    int host = darwin_fd_host_dup(fd);
    void (^wrapped)(dispatch_data_t, int) = transfer_handler(host, handler);
    dispatch_read(host, length, queue_for(queue), wrapped);
    Block_release(wrapped);
}
DARWIN_SHIM(dispatch_read)

void shim_dispatch_write(int fd, dispatch_data_t data, dispatch_queue_t queue, void (^handler)(dispatch_data_t, int)) {
    if (darwin_process_current() == nullptr) {
        dispatch_write(fd, data, queue, handler);
        return;
    }
    int host = darwin_fd_host_dup(fd);
    void (^wrapped)(dispatch_data_t, int) = transfer_handler(host, handler);
    dispatch_write(host, data, queue_for(queue), wrapped);
    Block_release(wrapped);
}
DARWIN_SHIM(dispatch_write)

// MARK: - Swift overlay

// DispatchQueue.main and DispatchQueue.global(qos:) of libswiftDispatch, which guest Swift code calls instead of the
// C interfaces, returning owned references.
__attribute__((swiftcall)) static dispatch_queue_t overlay_main(void) {
    darwin_process *process = darwin_process_current();
    dispatch_queue_t queue = process == nullptr ? nullptr : darwin_dispatch_main_queue(process);
    if (queue == nullptr) {
        queue = (dispatch_queue_t)(void *)&_dispatch_main_q;
    }
    dispatch_retain(queue);
    return queue;
}
DARWIN_OVERRIDE("/usr/lib/swift/libswiftDispatch.dylib", "_$sSo17OS_dispatch_queueC8DispatchE4mainABvgZ",
                overlay_main)

__attribute__((swiftcall)) static dispatch_queue_t overlay_global(uint8_t qos) {
    static const intptr_t classes[] = {QOS_CLASS_BACKGROUND, QOS_CLASS_UTILITY, QOS_CLASS_DEFAULT,
                                       QOS_CLASS_USER_INITIATED, QOS_CLASS_USER_INTERACTIVE, QOS_CLASS_UNSPECIFIED};
    dispatch_queue_t queue = shim_dispatch_get_global_queue(qos < 6 ? classes[qos] : QOS_CLASS_DEFAULT, 0);
    dispatch_retain(queue);
    return queue;
}
DARWIN_OVERRIDE("/usr/lib/swift/libswiftDispatch.dylib",
                "_$sSo17OS_dispatch_queueC8DispatchE6global3qosAbC0D3QoSV0G6SClassO_tFZ", overlay_global)

void *darwin_overlay_queue_init_original;
extern char darwin_overlay_queue_init[];

dispatch_queue_t darwin_overlay_default_target(void) {
    dispatch_queue_t root = process_root();
    if (root != nullptr) {
        dispatch_retain(root);
    }
    return root;
}
DARWIN_OVERRIDE("/usr/lib/swift/libswiftDispatch.dylib",
                "_$sSo17OS_dispatch_queueC8DispatchE5label3qos10attributes20autoreleaseFrequency6targetABSS_AC0D3QoSVAbCE10"
                "AttributesVAbCE011AutoreleaseI0OABSgtcfC",
                darwin_overlay_queue_init)

// Overlay entries that take descriptors, pids or signals of guests, which they would pass to libdispatch themselves.
// Resilient values (DispatchData, StreamType and the event masks) come by address.

#define SWIFT __attribute__((swiftcall))
#define SELF __attribute__((swift_context))
#define DISPATCH_OVERLAY(name, function) DARWIN_OVERRIDE("/usr/lib/swift/libswiftDispatch.dylib", "_" name, function)

typedef SWIFT void (*error_closure)(int32_t error, void *context SELF);
typedef SWIFT void (*data_closure)(const dispatch_data_t *data, int32_t error, void *context SELF);

static void *(*overlay_retain)(void *object);
static void (*overlay_release)(void *object);

// DispatchIO(type:fileDescriptor:queue:cleanupHandler:). An initializer takes its queue and closure owned.
static SWIFT dispatch_io_t overlay_io_create(const uint8_t *type, int32_t fd, dispatch_queue_t queue,
                                             error_closure cleanup, void *context, const void *metatype SELF) {
    (void)metatype;
    dispatch_io_t channel = shim_dispatch_io_create(*type, fd, queue, ^(int error) {
      cleanup(error, context);
      overlay_release(context);
    });
    dispatch_release(queue);
    return channel;
}
DISPATCH_OVERLAY("$sSo14OS_dispatch_ioC8DispatchE4type14fileDescriptor5queue14cleanupHandlerA2bCE10StreamTypeO_s5Int32V"
                 "So0a1_b1_H0CyAKctcfC",
                 overlay_io_create)

static SWIFT void overlay_io_read(int32_t fd, intptr_t length, dispatch_queue_t queue, data_closure handler,
                                  void *context, const void *metatype SELF) {
    (void)metatype;
    overlay_retain(context);
    shim_dispatch_read(fd, (size_t)length, queue, ^(dispatch_data_t data, int error) {
      handler(&data, error, context);
      overlay_release(context);
    });
}
DISPATCH_OVERLAY("$sSo14OS_dispatch_ioC8DispatchE4read18fromFileDescriptor9maxLength16runningHandlerOn7handlerys5Int32V_"
                 "SiSo0a1_B6_queueCyAC0D4DataV_AJtctFZ",
                 overlay_io_read)

// The handler takes the data that was not written, an optional DispatchData that is nil as a null pointer.
static SWIFT void overlay_io_write(int32_t fd, const dispatch_data_t *data, dispatch_queue_t queue,
                                   data_closure handler, void *context, const void *metatype SELF) {
    (void)metatype;
    overlay_retain(context);
    shim_dispatch_write(fd, *data, queue, ^(dispatch_data_t remaining, int error) {
      handler(&remaining, error, context);
      overlay_release(context);
    });
}
DISPATCH_OVERLAY("$sSo14OS_dispatch_ioC8DispatchE5write16toFileDescriptor4data16runningHandlerOn7handlerys5Int32V_AC0D4"
                 "DataVSo0a1_B6_queueCyALSg_AJtctFZ",
                 overlay_io_write)

// The existentials that DispatchSource.make*Source return are of Objective-C protocols: the source objects themselves.
static SWIFT dispatch_source_t overlay_read_source(int32_t fd, dispatch_queue_t queue, const void *metatype SELF) {
    (void)metatype;
    return shim_dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0, queue);
}
DISPATCH_OVERLAY("$sSo18OS_dispatch_sourceC8DispatchE14makeReadSource14fileDescriptor5queueSo0a1_b1_C5_read_ps5Int32V_So0"
                 "a1_b1_J0CSgtFZ",
                 overlay_read_source)

static SWIFT dispatch_source_t overlay_write_source(int32_t fd, dispatch_queue_t queue, const void *metatype SELF) {
    (void)metatype;
    return shim_dispatch_source_create(DISPATCH_SOURCE_TYPE_WRITE, (uintptr_t)fd, 0, queue);
}
DISPATCH_OVERLAY("$sSo18OS_dispatch_sourceC8DispatchE15makeWriteSource14fileDescriptor5queueSo0a1_b1_C6_write_ps5Int32V_"
                 "So0a1_b1_J0CSgtFZ",
                 overlay_write_source)

static SWIFT dispatch_source_t overlay_file_system_source(int32_t fd, const uintptr_t *mask, dispatch_queue_t queue,
                                                          const void *metatype SELF) {
    (void)metatype;
    return shim_dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE, (uintptr_t)fd, *mask, queue);
}
DISPATCH_OVERLAY("$sSo18OS_dispatch_sourceC8DispatchE26makeFileSystemObjectSource14fileDescriptor9eventMask5queueSo0a1_"
                 "b1_C6_vnode_ps5Int32V_AbCE0fG5EventVSo0a1_b1_N0CSgtFZ",
                 overlay_file_system_source)

static SWIFT dispatch_source_t overlay_process_source(int32_t pid, const uintptr_t *mask, dispatch_queue_t queue,
                                                      const void *metatype SELF) {
    (void)metatype;
    return shim_dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, (uintptr_t)pid, *mask, queue);
}
DISPATCH_OVERLAY("$sSo18OS_dispatch_sourceC8DispatchE17makeProcessSource10identifier9eventMask5queueSo0a1_b1_C5_proc_ps5"
                 "Int32V_AbCE0F5EventVSo0a1_b1_K0CSgtFZ",
                 overlay_process_source)

static SWIFT dispatch_source_t overlay_signal_source(int32_t signal, dispatch_queue_t queue,
                                                     const void *metatype SELF) {
    (void)metatype;
    return shim_dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)signal, 0, queue);
}
DISPATCH_OVERLAY("$sSo18OS_dispatch_sourceC8DispatchE16makeSignalSource6signal5queueSo0a1_b1_c1_H0_ps5Int32V_So0a1_b1_I0"
                 "CSgtFZ",
                 overlay_signal_source)

extern char darwin_overlay_main[] __asm__("_$sSo17OS_dispatch_queueC21SwiptermDarwinRuntimeE10darwinMainABvgZ");
DISPATCH_OVERLAY("$sSo17OS_dispatch_queueC8DispatchE4mainABvgZ", darwin_overlay_main)

// Overlay entries that submit blocks, which they would hand to libdispatch as they are, and dispatchPrecondition, which
// would test the queues of host threads (darwin_dispatch.swift).
extern char darwin_overlay_async[];
extern char darwin_overlay_async_unsafe[];
extern char darwin_overlay_async_after[];
extern char darwin_overlay_async_after_unsafe[];
extern char darwin_overlay_async_after_wall[];
extern char darwin_overlay_async_after_wall_unsafe[];
extern char darwin_overlay_async_item[];
extern char darwin_overlay_async_group_item[];
extern char darwin_overlay_async_after_item[];
extern char darwin_overlay_async_after_wall_item[];
extern char darwin_overlay_sync_item[];
extern char darwin_overlay_async_and_wait_item[];
extern char darwin_overlay_sync[];
extern char darwin_overlay_sync_flags[];
extern char darwin_overlay_async_and_wait[];
extern char darwin_overlay_async_and_wait_flags[];
extern char darwin_overlay_group_notify[];
extern char darwin_overlay_group_notify_item[];
extern char darwin_overlay_source_event[];
extern char darwin_overlay_source_event_item[];
extern char darwin_overlay_source_cancel[];
extern char darwin_overlay_source_cancel_item[];
extern char darwin_overlay_source_registration[];
extern char darwin_overlay_source_registration_item[];
extern char darwin_overlay_precondition_test[];
extern char darwin_overlay_precondition[];
DISPATCH_OVERLAY("$sSo17OS_dispatch_queueC8DispatchE5async5group3qos5flags7executeySo0a1_b1_F0CSg_AC0D3QoSVAC0D13WorkIt"
                 "emFlagsVyyXBtF",
                 darwin_overlay_async)
DISPATCH_OVERLAY("$sSo17OS_dispatch_queueC8DispatchE11asyncUnsafe5group3qos5flags7executeySo0a1_b1_G0CSg_AC0D3QoSVAC0D1"
                 "3WorkItemFlagsVyyXBtF",
                 darwin_overlay_async_unsafe)
DISPATCH_OVERLAY("$sSo17OS_dispatch_queueC8DispatchE10asyncAfter8deadline3qos5flags7executeyAC0D4TimeV_AC0D3QoSVAC0D13W"
                 "orkItemFlagsVyyXBtF",
                 darwin_overlay_async_after)
DISPATCH_OVERLAY("$sSo17OS_dispatch_queueC8DispatchE16asyncAfterUnsafe8deadline3qos5flags7executeyAC0D4TimeV_AC0D3QoSVA"
                 "C0D13WorkItemFlagsVyyXBtF",
                 darwin_overlay_async_after_unsafe)
DISPATCH_OVERLAY("$sSo17OS_dispatch_queueC8DispatchE10asyncAfter12wallDeadline3qos5flags7executeyAC0D8WallTimeV_AC0D3Qo"
                 "SVAC0D13WorkItemFlagsVyyXBtF",
                 darwin_overlay_async_after_wall)
DISPATCH_OVERLAY("$sSo17OS_dispatch_queueC8DispatchE16asyncAfterUnsafe12wallDeadline3qos5flags7executeyAC0D8WallTimeV_A"
                 "C0D3QoSVAC0D13WorkItemFlagsVyyXBtF",
                 darwin_overlay_async_after_wall_unsafe)
DISPATCH_OVERLAY("$sSo17OS_dispatch_queueC8DispatchE5async7executeyAC0D8WorkItemC_tF", darwin_overlay_async_item)
DISPATCH_OVERLAY("$sSo17OS_dispatch_queueC8DispatchE5async5group7executeySo0a1_b1_F0C_AC0D8WorkItemCtF",
                 darwin_overlay_async_group_item)
DISPATCH_OVERLAY("$sSo17OS_dispatch_queueC8DispatchE10asyncAfter8deadline7executeyAC0D4TimeV_AC0D8WorkItemCtF",
                 darwin_overlay_async_after_item)
DISPATCH_OVERLAY("$sSo17OS_dispatch_queueC8DispatchE10asyncAfter12wallDeadline7executeyAC0D8WallTimeV_AC0D8WorkItemCtF",
                 darwin_overlay_async_after_wall_item)
DISPATCH_OVERLAY("$sSo17OS_dispatch_queueC8DispatchE4sync7executeyAC0D8WorkItemC_tF", darwin_overlay_sync_item)
DISPATCH_OVERLAY("$sSo17OS_dispatch_queueC8DispatchE12asyncAndWait7executeyAC0D8WorkItemC_tF",
                 darwin_overlay_async_and_wait_item)
DISPATCH_OVERLAY("$sSo17OS_dispatch_queueC8DispatchE4sync7executexxyKXE_tKlF", darwin_overlay_sync)
DISPATCH_OVERLAY("$sSo17OS_dispatch_queueC8DispatchE4sync5flags7executexAC0D13WorkItemFlagsV_xyKXEtKlF",
                 darwin_overlay_sync_flags)
DISPATCH_OVERLAY("$sSo17OS_dispatch_queueC8DispatchE12asyncAndWait7executexxyKXE_tKlF", darwin_overlay_async_and_wait)
DISPATCH_OVERLAY("$sSo17OS_dispatch_queueC8DispatchE12asyncAndWait5flags7executexAC0D13WorkItemFlagsV_xyKXEtKlF",
                 darwin_overlay_async_and_wait_flags)
DISPATCH_OVERLAY("$sSo17OS_dispatch_groupC8DispatchE6notify3qos5flags5queue7executeyAC0D3QoSV_AC0D13WorkItemFlagsVSo0a1"
                 "_b1_H0CyyXBtF",
                 darwin_overlay_group_notify)
DISPATCH_OVERLAY("$sSo17OS_dispatch_groupC8DispatchE6notify5queue4workySo0a1_b1_F0C_AC0D8WorkItemCtF",
                 darwin_overlay_group_notify_item)
DISPATCH_OVERLAY("$sSo18OS_dispatch_sourceP8DispatchE15setEventHandler3qos5flags7handleryAC0D3QoSV_AC0D13WorkItemFlagsV"
                 "yyXBSgtF",
                 darwin_overlay_source_event)
DISPATCH_OVERLAY("$sSo18OS_dispatch_sourceP8DispatchE15setEventHandler7handleryAC0D8WorkItemC_tF",
                 darwin_overlay_source_event_item)
DISPATCH_OVERLAY("$sSo18OS_dispatch_sourceP8DispatchE16setCancelHandler3qos5flags7handleryAC0D3QoSV_AC0D13WorkItemFlags"
                 "VyyXBSgtF",
                 darwin_overlay_source_cancel)
DISPATCH_OVERLAY("$sSo18OS_dispatch_sourceP8DispatchE16setCancelHandler7handleryAC0D8WorkItemC_tF",
                 darwin_overlay_source_cancel_item)
DISPATCH_OVERLAY("$sSo18OS_dispatch_sourceP8DispatchE22setRegistrationHandler3qos5flags7handleryAC0D3QoSV_AC0D13WorkIte"
                 "mFlagsVyyXBSgtF",
                 darwin_overlay_source_registration)
DISPATCH_OVERLAY("$sSo18OS_dispatch_sourceP8DispatchE22setRegistrationHandler7handleryAC0D8WorkItemC_tF",
                 darwin_overlay_source_registration_item)
DISPATCH_OVERLAY("$s8Dispatch25_dispatchPreconditionTestySbAA0A9PredicateOF", darwin_overlay_precondition_test)
DISPATCH_OVERLAY("$s8Dispatch20dispatchPrecondition9conditionyAA0A9PredicateOyXK_tF", darwin_overlay_precondition)

static void overlay_init(void) {
    void *library = dlopen("/usr/lib/swift/libswiftDispatch.dylib", RTLD_NOW | RTLD_GLOBAL);
    if (library == nullptr) {
        return;
    }
    overlay_retain = dlsym(RTLD_DEFAULT, "swift_retain");
    overlay_release = dlsym(RTLD_DEFAULT, "swift_release");
    darwin_overlay_queue_init_original =
        dlsym(library, "$sSo17OS_dispatch_queueC8DispatchE5label3qos10attributes20autoreleaseFrequency6targetABSS_"
                       "AC0D3QoSVAbCE10AttributesVAbCE011AutoreleaseI0OABSgtcfC");
}

// The main executor of the current process, else `executor`.
static executor_ref process_main_executor(executor_ref executor) {
    darwin_process *process = darwin_process_current();
    if (process != nullptr && darwin_dispatch_main_queue(process) != nullptr) {
        executor = process->dispatch->runner->executor_ref;
    }
    return executor;
}

// MARK: - Swift Concurrency

typedef struct swift_job swift_job;
typedef __attribute__((swiftcall)) void (*enqueue_original)(swift_job *job);
typedef __attribute__((swiftcall)) void (*enqueue_hook)(swift_job *job, enqueue_original original);
typedef __attribute__((swiftcall)) void (*enqueue_delay_original)(unsigned long long delay, swift_job *job);
typedef __attribute__((swiftcall)) void (*enqueue_delay_hook)(unsigned long long delay, swift_job *job,
                                                               enqueue_delay_original original);
typedef __attribute__((swiftcall)) void (*enqueue_deadline_original)(long long seconds, long long nanoseconds,
                                                                     long long tolerance_seconds,
                                                                     long long tolerance_nanoseconds, int clock,
                                                                     swift_job *job);
typedef __attribute__((swiftcall)) void (*enqueue_deadline_hook)(long long seconds, long long nanoseconds,
                                                                 long long tolerance_seconds,
                                                                 long long tolerance_nanoseconds, int clock,
                                                                 swift_job *job, enqueue_deadline_original original);
typedef __attribute__((swiftcall)) void (*drain_original)(void);
typedef __attribute__((swiftcall)) void (*drain_hook)(drain_original original, drain_original override);
typedef __attribute__((swiftcall)) void (*job_run_function)(swift_job *job, uintptr_t identity,
                                                            uintptr_t implementation);

static job_run_function job_run;
static enqueue_hook previous_global;
static enqueue_delay_hook previous_delay;
static enqueue_deadline_hook previous_deadline;
static enqueue_hook previous_main;
static drain_hook previous_drain;

typedef struct {
    darwin_process_ref ref;
    swift_job *job;
    executor_ref executor;
} job_item;

static void job_item_call(void *raw) {
    job_item *item = raw;
    job_run(item->job, item->executor.identity, item->executor.implementation);
}

static void job_item_run(void *raw) {
    job_item *item = raw;
    item_run(item->ref, job_item_call, item);
    free(item);
}

static job_item *job_item_create(swift_job *job) {
    job_item *item = malloc(sizeof(*item));
    *item = (job_item){.ref = darwin_context_current(), .job = job};
    return item;
}

// Jobs of the main actor of a process go to its main queue.
void darwin_main_executor_enqueue(main_runner *runner, swift_job *job) {
    job_item *item = malloc(sizeof(*item));
    *item = (job_item){.ref = runner->ref, .job = job, .executor = runner->executor_ref};
    pthread_mutex_lock(&runner->lock);
    if (runner->queue != nullptr) {
        dispatch_async_f(runner->queue, item, job_item_run);
        item = nullptr;
    }
    pthread_mutex_unlock(&runner->lock);
    free(item);
}

bool darwin_main_executor_isolated(main_runner *runner) {
    return on_runner_thread(runner);
}

typedef struct {
    swift_job *job;
    dispatch_time_t when;
} job_schedule;

static void job_schedule_current(void *raw) {
    job_schedule *schedule = raw;
    dispatch_queue_t root = dispatch_state(darwin_process_current())->root;
    job_item *item = job_item_create(schedule->job);
    if (schedule->when == DISPATCH_TIME_NOW) {
        dispatch_async_f(root, item, job_item_run);
    } else {
        dispatch_after_f(schedule->when, root, item, job_item_run);
    }
}

// The resume function of a job, whose offset the Swift Concurrency ABI fixes.
static uintptr_t job_code(swift_job *job) {
    return ((const uintptr_t *)job)[7];
}

// Guest jobs run on the queues of their process: the process of the thread that enqueues them, or else of the work
// item it runs, or else whose code they resume, as when a host thread resumes a continuation of a guest. Host jobs
// keep the host executors.
static darwin_process_ref job_process(swift_job *job) {
    darwin_process_ref ref = darwin_dispatch_queue_process();
    return ref.container != nullptr ? ref : darwin_code_process(job_code(job));
}

static bool job_schedule_guest(swift_job *job, dispatch_time_t when) {
    job_schedule schedule = {.job = job, .when = when};
    if (darwin_process_current() != nullptr) {
        job_schedule_current(&schedule);
        return true;
    }
    darwin_process_ref ref = job_process(job);
    return ref.container != nullptr && darwin_context_run(ref, job_schedule_current, &schedule);
}

__attribute__((swiftcall)) static void hook_enqueue_global(swift_job *job, enqueue_original original) {
    if (!job_schedule_guest(job, DISPATCH_TIME_NOW)) {
        previous_global != nullptr ? previous_global(job, original) : original(job);
    }
}

__attribute__((swiftcall)) static void hook_enqueue_delay(unsigned long long delay, swift_job *job,
                                                          enqueue_delay_original original) {
    if (!job_schedule_guest(job, dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay))) {
        previous_delay != nullptr ? previous_delay(delay, job, original) : original(delay, job);
    }
}

__attribute__((swiftcall)) static void hook_enqueue_deadline(long long seconds, long long nanoseconds,
                                                             long long tolerance_seconds,
                                                             long long tolerance_nanoseconds, int clock,
                                                             swift_job *job, enqueue_deadline_original original) {
    // Clock 1 is ContinuousClock and 2 SuspendingClock.
    uint64_t now = clock_gettime_nsec_np(clock == 1 ? CLOCK_MONOTONIC_RAW : CLOCK_UPTIME_RAW);
    int64_t deadline = seconds * 1000000000 + nanoseconds;
    int64_t delay = deadline > (int64_t)now ? deadline - (int64_t)now : 0;
    if (job_schedule_guest(job, dispatch_time(DISPATCH_TIME_NOW, delay))) {
        return;
    }
    if (previous_deadline != nullptr) {
        previous_deadline(seconds, nanoseconds, tolerance_seconds, tolerance_nanoseconds, clock, job, original);
    } else {
        original(seconds, nanoseconds, tolerance_seconds, tolerance_nanoseconds, clock, job);
    }
}

static void main_enqueue_current(void *job) {
    darwin_process *process = darwin_process_current();
    if (darwin_dispatch_main_queue(process) != nullptr) {
        darwin_main_executor_enqueue(process->dispatch->runner, job);
    }
}

// Jobs for the main executor go to the main executor of their process.
__attribute__((swiftcall)) static void hook_enqueue_main(swift_job *job, enqueue_original original) {
    darwin_process *process = darwin_process_current();
    if (process != nullptr && darwin_dispatch_main_queue(process) != nullptr) {
        darwin_main_executor_enqueue(process->dispatch->runner, job);
        return;
    }
    darwin_process_ref ref = job_process(job);
    if (process == nullptr && ref.container != nullptr && darwin_context_run(ref, main_enqueue_current, job)) {
        return;
    }
    previous_main != nullptr ? previous_main(job, original) : original(job);
}

__attribute__((swiftcall)) static void hook_drain(drain_original original, drain_original override) {
    if (darwin_process_current() == nullptr) {
        if (previous_drain != nullptr) {
            previous_drain(original, override);
        } else {
            override != nullptr ? override() : original();
        }
        return;
    }
    darwin_dispatch_main();
}

// The main executor of a guest is the one of its process, which runs its jobs on its main queue (darwin_dispatch.swift).
// Only the host main queue is the host's main executor.
typedef __attribute__((swiftcall)) executor_ref (*get_main_original)(void);
typedef __attribute__((swiftcall)) executor_ref (*get_main_hook)(get_main_original original);
typedef __attribute__((swiftcall)) bool (*is_main_original)(uintptr_t identity, uintptr_t implementation);
typedef __attribute__((swiftcall)) bool (*is_main_hook)(uintptr_t identity, uintptr_t implementation,
                                                        is_main_original original);
typedef __attribute__((swiftcall)) void (*check_isolated_original)(uintptr_t identity, uintptr_t implementation);
typedef __attribute__((swiftcall)) void (*check_isolated_hook)(uintptr_t identity, uintptr_t implementation,
                                                               check_isolated_original original);

static get_main_hook previous_get_main;
static get_main_original host_get_main;
// The identity of the host's main executor: the host main queue, or the object that stands for it in later runtimes.
static uintptr_t host_main_executor;

static bool is_host_main_executor(uintptr_t identity) {
    return identity == host_main_queue || (identity != 0 && identity == host_main_executor);
}
static is_main_hook previous_is_main;
static check_isolated_hook previous_check_isolated;

__attribute__((swiftcall)) static executor_ref hook_get_main(get_main_original original) {
    return process_main_executor(previous_get_main != nullptr ? previous_get_main(original) : original());
}

__attribute__((swiftcall)) static bool hook_is_main(uintptr_t identity, uintptr_t implementation,
                                                    is_main_original original) {
    if (is_process_main_executor(identity)) {
        return false;
    }
    return previous_is_main != nullptr ? previous_is_main(identity, implementation, original)
                                       : original(identity, implementation);
}

// Isolation to a process's main executor holds on the main thread of the process, as isolation to the main queue holds
// on the main thread.
__attribute__((swiftcall)) static void hook_check_isolated(uintptr_t identity, uintptr_t implementation,
                                                           check_isolated_original original) {
    if (is_process_main_executor(identity) && darwin_dispatch_is_main_thread()) {
        return;
    }
    previous_check_isolated != nullptr ? previous_check_isolated(identity, implementation, original)
                                       : original(identity, implementation);
}

void *darwin_task_create_original;
void *darwin_task_switch_original;
extern char darwin_guest_task_create[];
extern char darwin_guest_task_switch[];

// The executor that guest code means by an executor: the main executor of its process for the host main queue.
typedef struct {
    executor_ref executor;
} executor_request;

static void main_executor_in_context(void *raw) {
    executor_request *request = raw;
    request->executor = process_main_executor(request->executor);
}

// `code` is guest code that continues on the executor, which tells the process when the thread runs as none, as a job
// of a guest task that a host thread enqueued does.
executor_ref darwin_executor_for_guest(uintptr_t identity, uintptr_t implementation, uintptr_t code) {
    executor_ref executor = {identity, implementation};
    if (!is_host_main_executor(identity)) {
        return executor;
    }
    if (darwin_process_current() != nullptr) {
        return process_main_executor(executor);
    }
    executor_request request = {executor};
    darwin_context_run(darwin_code_process(code), main_executor_in_context, &request);
    return request.executor;
}

// TaskOptionRecord: flags, whose low byte is the kind, then the parent record; an initial serial executor record
// (kind 0) follows them with the executor.
typedef struct task_option {
    size_t flags;
    struct task_option *parent;
    uintptr_t identity;
    uintptr_t implementation;
} task_option;

void darwin_task_options_for_guest(task_option *options) {
    for (task_option *option = options; option != nullptr; option = option->parent) {
        if ((option->flags & 0xff) == 0) {
            executor_ref executor = darwin_executor_for_guest(option->identity, option->implementation, 0);
            option->identity = executor.identity;
            option->implementation = executor.implementation;
        }
    }
}
DARWIN_OVERRIDE("/usr/lib/swift/libswift_Concurrency.dylib", "_swift_task_create", darwin_guest_task_create)
DARWIN_OVERRIDE("/usr/lib/swift/libswift_Concurrency.dylib", "_swift_task_switch", darwin_guest_task_switch)

// The main executor that guest code hops to the main actor with. Runtimes before Swift 6 have no hook for the main
// executor, and their main actor is the host main queue.

__attribute__((swiftcall)) static executor_ref guest_get_main_executor(void) {
    return process_main_executor(host_get_main());
}
DARWIN_OVERRIDE("/usr/lib/swift/libswift_Concurrency.dylib", "_swift_task_getMainExecutor", guest_get_main_executor)

typedef __attribute__((swiftcall)) bool (*is_current_executor_function)(uintptr_t identity, uintptr_t implementation);
static is_current_executor_function host_is_current_executor;

__attribute__((swiftcall)) static bool guest_is_current_executor(uintptr_t identity, uintptr_t implementation) {
    if ((is_host_main_executor(identity) || is_process_main_executor(identity)) && darwin_thread_current() != nullptr &&
        darwin_dispatch_is_main_thread()) {
        return true;
    }
    return host_is_current_executor(identity, implementation);
}
DARWIN_OVERRIDE("/usr/lib/swift/libswift_Concurrency.dylib", "_swift_task_isCurrentExecutor",
                guest_is_current_executor)

void darwin_concurrency_global_init(void) {
    void *library = dlopen("/usr/lib/swift/libswift_Concurrency.dylib", RTLD_NOW | RTLD_GLOBAL);
    if (library == nullptr) {
        return;
    }
    job_run = (job_run_function)dlsym(library, "swift_job_run");
    host_is_current_executor = (is_current_executor_function)dlsym(library, "swift_task_isCurrentExecutor");
    host_get_main = (get_main_original)dlsym(library, "swift_task_getMainExecutor");
    if (host_get_main != nullptr) {
        host_main_executor = host_get_main().identity;
    }
    darwin_task_create_original = dlsym(library, "swift_task_create");
    darwin_task_switch_original = dlsym(library, "swift_task_switch");
    enqueue_hook *global = dlsym(library, "swift_task_enqueueGlobal_hook");
    enqueue_delay_hook *delay = dlsym(library, "swift_task_enqueueGlobalWithDelay_hook");
    enqueue_deadline_hook *deadline = dlsym(library, "swift_task_enqueueGlobalWithDeadline_hook");
    enqueue_hook *main = dlsym(library, "swift_task_enqueueMainExecutor_hook");
    drain_hook *drain = dlsym(library, "swift_task_asyncMainDrainQueue_hook");
    get_main_hook *get_main = dlsym(library, "swift_task_getMainExecutor_hook");
    is_main_hook *is_main = dlsym(library, "swift_task_isMainExecutor_hook");
    check_isolated_hook *check_isolated = dlsym(library, "swift_task_checkIsolated_hook");
    if (job_run == nullptr) {
        return;
    }
    if (global != nullptr) {
        previous_global = *global;
        *global = hook_enqueue_global;
    }
    if (delay != nullptr) {
        previous_delay = *delay;
        *delay = hook_enqueue_delay;
    }
    if (deadline != nullptr) {
        previous_deadline = *deadline;
        *deadline = hook_enqueue_deadline;
    }
    if (main != nullptr) {
        previous_main = *main;
        *main = hook_enqueue_main;
    }
    if (drain != nullptr) {
        previous_drain = *drain;
        *drain = hook_drain;
    }
    if (get_main != nullptr) {
        previous_get_main = *get_main;
        *get_main = hook_get_main;
    }
    if (is_main != nullptr) {
        previous_is_main = *is_main;
        *is_main = hook_is_main;
    }
    if (check_isolated != nullptr) {
        previous_check_isolated = *check_isolated;
        *check_isolated = hook_check_isolated;
    }
}

void darwin_dispatch_global_init(void) {
    overlay_init();
    retain_internal = (object_retain_internal)dlsym(RTLD_DEFAULT, "_os_object_retain_internal");
    release_internal = (object_release_internal)dlsym(RTLD_DEFAULT, "_os_object_release_internal");
    notify_queue = dispatch_queue_create("darwin.notify", DISPATCH_QUEUE_SERIAL);
}
