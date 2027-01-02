#pragma once

#include "shared/common.h"
#include "shared/gate.h"

#include <pthread.h>
#include <mach/mach.h>
#include <os/lock.h>
#include <signal.h>

enum : size_t {
    THREAD_FIRST_KEY = 1,
    THREAD_KEYS = 1024,
};

typedef struct guest_thread {
    struct guest_thread *next;
    void *values[THREAD_KEYS];
    // The mapping that holds the stack, with its guard at the start.
    void *mapping;
    size_t mapping_size;
    size_t guard_size;
    uintptr_t stack_top;
    _Atomic sigset_t mask;
    _Atomic sigset_t waiting;
    stack_t alternate;
    char name[64];
    int cancel_state;
    int cancel_type;
    qos_class_t qos_class;
    int qos_priority;
    // What the thread was known as in the process that forked, until another thread takes the address.
    _Atomic(pthread_t) ancestor;
    int error;
    // What the runner keeps for each thread.
    _Alignas(16) uint8_t records[8192];
    _Alignas(16) uint8_t shells[PATH_MAX + 32];
    uint8_t failure[PATH_MAX + 256];
    _Alignas(16) uint8_t loader_depth[16];
    _Alignas(16) uint8_t last_opened[16];
    _Alignas(16) uint8_t host_failure[PATH_MAX + 256];
    char crypt_result[512];
    char login[256];

    // The frame that a forked child continues from through a signal that it raises.
    const struct signal_frame *pending_restore;
    bool pending_signal;

    // Meaningless in a forked child.
    // What getdelim(3) read last, on the heap of the host.
    char *line;
    size_t line_size;
    pthread_t pthread;
    // The native thread-specific data.
    void **storage;
    mach_port_t port;
    uint64_t id;
    void *(*entry)(void *);
    void *argument;
    bool exiting;
    bool foreign;
} guest_thread;

typedef struct {
    bool used;
    void (*destructor)(void *);
} thread_key;

typedef struct {
    os_unfair_lock lock;
    guest_thread main;
    // The main thread, or the one that forked.
    guest_thread *leader;
    bool leader_exited;
    // Every thread, the leader included.
    guest_thread *first;
    unsigned starting;
    size_t key_count;
    thread_key keys[THREAD_KEYS];
} threads_state;

void threads_init(void);
int threads_start(size_t stack_size);
// Saves the native state of the caller before the guest is copied to another worker.
void threads_capture(void);
// Makes the calling thread, which is the only one, stand for the thread that forked.
void threads_restored(guest_thread *thread);
void threads_reset(void);

// Null in a thread of a host framework that never ran code of the guest.
static inline guest_thread *thread_self(void) {
    const darwin_gate *gate = darwin_gate_current();
    return gate ? gate->record : nullptr;
}

guest_thread *thread_current(void);
// The one that stands for `thread`, unless it is a thread of a host framework.
guest_thread *thread_named(pthread_t thread);
void thread_adopt(guest_thread *thread);
// Ends what the program keeps for the calling thread.
void thread_ended(guest_thread *thread);
void threads_link(guest_thread *thread, bool started);
// Returns whether the calling thread is the last one of a program whose main thread is gone.
bool threads_unlink(guest_thread *thread);
bool threads_leader_exits(void);
// The port of the thread that the kernel knows by `id`, or MACH_PORT_NULL.
mach_port_t threads_find(uint64_t id);
// Counts threads that are not linked yet.
void threads_expect(int count);
// Unmaps the stacks of the threads that ended.
void threads_reap(void);

void threads_clear_values(void);
// The leader is the only thread that an earlier process may have known.
void threads_forget_ancestor(pthread_t thread);
// A runtime may locate its value in the native thread pointer's storage and then access it directly. Every worker keeps
// the same native slots for the guest, so that a forked child finds them in place.
extern pthread_key_t threads_native_keys[THREAD_KEYS];
// The thread of this process that `thread` stands for, which may come from before a fork.
pthread_t thread_native(pthread_t thread);
// Whether no thread of the program is left but the leader, which has to be the calling one.
bool threads_all_exited(void);
[[noreturn]] void thread_returned(void *value);
// The highest class that the threads of the program run at, or QOS_CLASS_UNSPECIFIED.
extern qos_class_t threads_qos_clamp;
void threads_set_qos_clamp(qos_class_t clamp);

int guest_thread_create(pthread_t *out, const pthread_attr_t *attributes, void *(*entry)(void *), void *argument);
// Returns false without a free key.
bool thread_key_make(pthread_key_t *key);
int guest_key_create(pthread_key_t *key, void (*destructor)(void *));
int guest_key_delete(pthread_key_t key);
void *guest_getspecific(pthread_key_t key);
int guest_setspecific(pthread_key_t key, const void *value);
