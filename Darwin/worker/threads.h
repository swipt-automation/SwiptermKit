#pragma once

#include "shared/common.h"

#include <pthread.h>
#include <mach/mach.h>
#include <os/lock.h>
#include <signal.h>

enum : size_t {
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
    unsigned shard;
    _Atomic sigset_t mask;
    _Atomic sigset_t waiting;
    stack_t alternate;
    // Counts the handlers whose signal interrupts system calls.
    uint64_t interruptions;
    // What the runner keeps for each thread.
    _Alignas(16) uint8_t records[8192];
    _Alignas(16) uint8_t shells[PATH_MAX + 32];
    uint8_t failure[PATH_MAX + 256];
    _Alignas(16) uint8_t loader_depth[16];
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
    unsigned created;
    unsigned starting;
    size_t key_count;
    thread_key keys[THREAD_KEYS];
} threads_state;

int threads_init(void);
int threads_start(size_t stack_size);
// Save the caller's native thread-specific values before copying the guest to another worker.
void threads_capture(void);
// Makes the calling thread, which is the only one, stand for the thread that forked.
void threads_restored(guest_thread *thread);
void threads_reset(void);
// Null in a thread of a host framework that never ran code of the guest.
guest_thread *thread_self(void);
guest_thread *thread_current(void);
void threads_suspend(bool suspend);
bool threads_all_exited(void);
[[noreturn]] void thread_returned(void *value);

int guest_thread_create(pthread_t *out, const pthread_attr_t *attributes, void *(*entry)(void *), void *argument);
int guest_key_create(pthread_key_t *key, void (*destructor)(void *));
int guest_key_delete(pthread_key_t key);
void *guest_getspecific(pthread_key_t key);
int guest_setspecific(pthread_key_t key, const void *value);
