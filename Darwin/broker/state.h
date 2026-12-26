#pragma once

#include "broker/protocol.h"
#include "shared/common.h"

#include <dispatch/dispatch.h>
#include <pthread.h>
#include <sys/event.h>
#include <sys/queue.h>

enum : uint32_t {
    BROKER_DIRTY_WAITERS = 1 << 0,
    BROKER_DIRTY_PTYS = 1 << 1,
    BROKER_DIRTY_WORKERS = 1 << 2,
    BROKER_DIRTY_ALL = BROKER_DIRTY_WAITERS | BROKER_DIRTY_PTYS | BROKER_DIRTY_WORKERS,
};

typedef struct {
    uint64_t key;
    void *value;
} broker_map_entry;

typedef struct {
    broker_map_entry *entries;
    size_t count;
    size_t capacity;
} broker_map;

static inline size_t broker_hash_u64(uint64_t value) {
    value ^= value >> 33;
    value *= 0xff51afd7ed558ccdULL;
    value ^= value >> 33;
    value *= 0xc4ceb9fe1a85ec53ULL;
    value ^= value >> 33;
    return (size_t)value;
}

static inline void *broker_map_get(const broker_map *map, uint64_t key) {
    if (!map->capacity) {
        return nullptr;
    }
    size_t mask = map->capacity - 1;
    size_t index = broker_hash_u64(key) & mask;
    while (map->entries[index].value) {
        if (map->entries[index].key == key) {
            return map->entries[index].value;
        }
        index = (index + 1) & mask;
    }
    return nullptr;
}

void broker_map_put(broker_map *map, uint64_t key, void *value);
void broker_map_remove(broker_map *map, uint64_t key);
void broker_map_free(broker_map *map);

typedef struct worker worker;
typedef struct process process;
typedef struct claim claim;
typedef struct endpoint endpoint;
typedef struct pty pty;
typedef struct image_slot image_slot;

typedef enum : uint8_t {
    IMAGE_KEY_SHA256 = 1,
    IMAGE_KEY_STAT = 2,
} image_key_kind;

typedef struct {
    image_key_kind kind;

    union {
        uint8_t sha256[32];

        struct {
            uint64_t dev;
            uint64_t ino;
            int64_t file_size;
            int64_t mtime_sec;
            int64_t mtime_nsec;
            int64_t ctime_sec;
            int64_t ctime_nsec;
            int64_t slice_offset;
            uint64_t slice_size;
        } stat;
    };
} image_key;

struct image_slot {
    TAILQ_ENTRY(image_slot) entry;
    uint64_t id;
    uint64_t base;
    uint64_t size;
    uint64_t signed_vmsize;
    bool has_signed_vmsize;
    image_key key;
    size_t ref_count;
};

typedef enum {
    WORKER_LAUNCHING,
    WORKER_IDLE,
    WORKER_ASSIGNED,
    WORKER_LEAVING,
} worker_state;

typedef enum {
    DEBUGGER_NONE,
    DEBUGGER_ATTACHING,
    DEBUGGER_ATTACHED,
} debugger_state;

typedef struct request {
    mach_port_t reply;
    uint64_t id;
} request;

struct worker {
    TAILQ_ENTRY(worker) entry;
    uint64_t id;
    worker_state state;
    bool recycling;
    bool killed;
    mach_port_t channel;
    mach_port_t control;
    mach_port_t task;
    darwin_worker_identity identity;
    uint64_t counted_ticks;
    uint64_t counted_energy;
    uint64_t idle_since;
    uint64_t *slot_refs;
    size_t slot_ref_count;
    size_t slot_ref_capacity;
    debugger_state debugger;
    darwin_debug_reason debugger_reason;
    // The rest lasts for one assignment.
    mach_port_t port;
    mach_port_t events;
    process *process;
    claim *claim;
    darwin_jit_traits jit;
    uint64_t jit_started;
    // When to give up on the debugger, or 0.
    uint64_t jit_deadline;
    bool jit_used;
    bool jit_missed;
    // Waits until a debugger is attached.
    request jit_request;
};

typedef enum {
    CLAIM_QUEUED,
    CLAIM_ASSIGNED,
    CLAIM_PREPARED,
} claim_state;

// A process that waits for a worker to take it over.
struct claim {
    TAILQ_ENTRY(claim) entry;
    darwin_assignment_kind kind;
    claim_state state;
    process *requester;
    process *process;
    char name[DARWIN_PROCESS_NAME_SIZE];
    bool wants_jit;
    worker *worker;
    request request;
    // The new worker of an exec, held until the commit.
    request ready;
    void *data;
    size_t size;
    mach_port_t *ports;
    size_t port_count;
    uint64_t *slot_refs;
    size_t slot_ref_count;
    uint64_t fd_mask;
    uint8_t emfile_retries;
    pid_t assigned_parent;
};

typedef enum {
    PROCESS_EMBRYO,
    PROCESS_RUNNING,
    PROCESS_STOPPED,
    PROCESS_ZOMBIE,
} process_state;

struct process {
    TAILQ_ENTRY(process) entry;
    pid_t id;
    char name[DARWIN_PROCESS_NAME_SIZE];
    pid_t parent;
    pid_t group;
    pid_t session;
    uint32_t pty;
    // 1-based index into the container registry, or 0 when unknown.
    uint32_t registry_slot;
    process_state state;
    int status;
    bool stop_pending;
    bool continue_pending;
    bool executed;
    bool hosted;
    worker *worker;
    darwin_signal_state signals;
    uint64_t continue_sequence;
    // Signals are held while no worker can take them.
    bool holding;
    uint32_t held;
    darwin_event held_events[NSIG];
    uint64_t timer_deadline;
    uint64_t timer_interval;
};

typedef struct watch {
    TAILQ_ENTRY(watch) entry;
    process *owner;
    pid_t target;
    uint64_t id;
    uint32_t flags;
    mach_port_t port;
} watch;

typedef enum {
    WAITER_CHILD,
    WAITER_READ,
    WAITER_CONTROL,
    WAITER_WRITE,
} waiter_kind;

typedef struct waiter {
    TAILQ_ENTRY(waiter) entry;
    waiter_kind kind;
    process *process;
    request request;
    // The process was in the background and got the signal; it tries again once it continues.
    bool parked;
    uint64_t deadline;
    size_t seen;

    union {
        broker_process_value child;
        broker_pty_read read;
        broker_pty_control control;
    };
} waiter;

typedef enum {
    CALLBACK_LAUNCH,
    CALLBACK_KILL,
    CALLBACK_ENDED,
    CALLBACK_STARTED,
    CALLBACK_PROCESS_ENDED,
    CALLBACK_EXITED,
    CALLBACK_PTY,
    CALLBACK_DEBUG,
} callback_kind;

typedef struct callback {
    STAILQ_ENTRY(callback) entry;
    callback_kind kind;
    uint64_t id;
    int value;
    pid_t pid;
    mach_port_t port;
    char *message;
} callback;

struct endpoint {
    TAILQ_ENTRY(endpoint) entry;
    pty *owner;
    uint32_t id;
    // -1 once revoked
    int fd;
    bool master;
    bool reading;
    uint32_t marker_epoch;
    uint32_t revoked_gen;
    uint64_t device;
    uint64_t inode;
};

enum {
    INPUT_CHARACTER = 0xff,
    INPUT_QUOTED = 1 << 8,
    INPUT_END = 1 << 9,
    INPUT_EOF = 1 << 10,
};

typedef struct {
    uint16_t *items;
    size_t head;
    // End of the complete lines
    size_t committed;
    size_t tail;
    size_t capacity;
} input_queue;

typedef struct {
    uint8_t *bytes;
    size_t head;
    size_t tail;
    size_t capacity;
} output_queue;

struct pty {
    TAILQ_ENTRY(pty) entry;
    uint32_t id;
    darwin_pty_page *page;
    mach_port_t page_entry;
    struct termios termios;
    struct winsize window;
    pid_t session;
    pid_t foreground;
    bool hosted;
    bool master_closed;
    bool master_eof;
    bool ever_opened;
    bool stopped;
    bool literal;
    bool discarding;
    bool write_blocked;
    size_t column;
    size_t line_column;
    uint32_t revoked_gen;
    uint32_t slave_epoch;
    uint32_t master_epoch;
    uint32_t host_epoch;
    uint32_t active;
    endpoint *master;
    TAILQ_HEAD(, endpoint) slaves;
    input_queue input;
    output_queue output;
};

struct darwin_broker {
    pthread_mutex_t lock;
    pthread_t thread;
    darwin_broker_options options;
    int queue;
    mach_port_t set;
    mach_port_t notifications;
    mach_port_t service_port;
    bool stopping;
    // Set by a launch that failed, until the next process or worker.
    bool launch_paused;
    // Set by an attempt to attach to an idle worker that failed, until the next process.
    bool debugger_paused;
    int jit_history;
    broker_map jit_records;
    uint32_t dirty;
    uint64_t next_worker;
    uint64_t next_image_id;
    uint64_t sequence;
    pid_t last_process;
    uint32_t next_endpoint;
    int32_t ended_slot;
    size_t idle_target;
    size_t idle_workers_count;
    size_t launching_workers_count;
    size_t recycling_workers_count;
    size_t stopped_processes;
    dispatch_group_t requests;
    broker_map workers_by_id;
    broker_map workers_by_port;
    broker_map processes_by_id;
    broker_map slots_by_id;
    image_slot **slots_by_key;
    size_t slots_by_key_count;
    size_t slots_by_key_capacity;
    broker_map ptys_by_id;
    broker_map endpoints_by_id;
    endpoint **endpoints_by_stat;
    size_t endpoints_by_stat_count;
    size_t endpoints_by_stat_capacity;
    TAILQ_HEAD(worker_list, worker) workers;
    TAILQ_HEAD(, image_slot) image_slots;
    TAILQ_HEAD(, claim) claims;
    TAILQ_HEAD(, process) processes;
    TAILQ_HEAD(, watch) watches;
    TAILQ_HEAD(, waiter) waiters;
    TAILQ_HEAD(, pty) ptys;
    STAILQ_HEAD(, callback) callbacks;
};

uint64_t broker_now(void);
void broker_wake(darwin_broker *broker);
callback *broker_callback(darwin_broker *broker, callback_kind kind, uint64_t id, int value);
void broker_reply(request *request, int error, const void *data, size_t size);
bool broker_reply_message(request *request, broker_message message, mach_msg_type_name_t port_type);
mach_port_t broker_port_create(darwin_broker *broker);
void broker_port_destroy(mach_port_t *port);
void broker_right_release(mach_port_t *port);
void broker_watch_death(darwin_broker *broker, mach_port_t port);

worker *worker_find(darwin_broker *broker, uint64_t id);
void worker_message(darwin_broker *broker, worker *worker, broker_message *message);
// `reason` may be NULL.
void worker_ended(darwin_broker *broker, worker *worker, const char *reason);
void worker_kill(darwin_broker *broker, worker *worker);
// Attributes what the worker used since the last call to its process.
void worker_count_usage(darwin_broker *broker, worker *worker);
// Ends the assignment of a worker and tells it whether it returns to the pool.
void worker_leave(darwin_broker *broker, worker *worker, request *request, bool clean);
void workers_replenish(darwin_broker *broker);
uint64_t workers_trim(darwin_broker *broker, uint64_t now);
void claim_create(darwin_broker *broker, darwin_assignment_kind kind, process *requester, process *process,
                  request request, const void *data, size_t size, const mach_port_t *ports, size_t port_count);
void claims_cancel(darwin_broker *broker, process *requester);
void claim_ready(darwin_broker *broker, worker *worker, broker_message *message);
// `message` may be NULL.
void claim_fail(darwin_broker *broker, claim *claim, int error, const char *message);
void claim_commit(darwin_broker *broker, process *process, request *request);

process *process_find(darwin_broker *broker, pid_t id);
process *process_create(darwin_broker *broker, const process *parent);
void process_remove(darwin_broker *broker, process *process);
void process_exit(darwin_broker *broker, process *process, int status);
void process_message(darwin_broker *broker, worker *requester, process *process, broker_message *message);

uint64_t slots_macho_vmsize(int fd);
bool slots_cached_vmsize(darwin_broker *broker, const image_key *key, uint64_t *vmsize_out);
void slots_set_signed_vmsize(darwin_broker *broker, uint64_t id, uint64_t signed_vmsize);
void slots_acquire(darwin_broker *broker, worker *requester, const image_key *key, uint64_t size, uint64_t *id_out,
                   uint64_t *base_out, uint64_t *size_out);
void slots_claim_fork(darwin_broker *broker, claim *claim, const void *data, size_t size);
void slots_transfer_claim(darwin_broker *broker, claim *claim, worker *worker);
void slots_claim_release(darwin_broker *broker, claim *claim);
void slots_worker_drop(darwin_broker *broker, worker *worker);
void slots_destroy(darwin_broker *broker);
void process_signal(darwin_broker *broker, process *process, int signal, pid_t sender);
void process_release_signals(darwin_broker *broker, process *process);
bool group_signal(darwin_broker *broker, pid_t group, int signal, pid_t sender);
bool group_orphaned(darwin_broker *broker, pid_t group);
void process_send_group(process *process);
void watches_fire(darwin_broker *broker, process *process, uint32_t flags, int64_t data);
void watches_drop(darwin_broker *broker, const process *owner, mach_port_t port);
uint64_t timers_run(darwin_broker *broker, uint64_t now);

bool jit_available(const darwin_broker *broker);
void jit_records_load(darwin_broker *broker);
void jit_records_free(darwin_broker *broker);
bool jit_prefers(darwin_broker *broker, const darwin_jit_traits *traits);
bool jit_finds_better(darwin_broker *broker, const worker *current, const darwin_jit_traits *traits);
// `traits` may be NULL.
void jit_started(darwin_broker *broker, worker *worker, const darwin_jit_traits *traits);
void jit_use(darwin_broker *broker, worker *worker, bool traced, request request);
void jit_ended(worker *worker);
// Keeps a debugger attached to one of the idle workers.
void jit_attach_idle(darwin_broker *broker);
uint64_t jit_run(darwin_broker *broker, uint64_t now);
void worker_send_event(const worker *worker, const darwin_event *event);

waiter *waiter_add(darwin_broker *broker, process *process, waiter_kind kind, request request);
void waiters_drop(darwin_broker *broker, const process *process);
void waiters_run(darwin_broker *broker);
bool child_waiter_run(darwin_broker *broker, waiter *waiter);

bool pty_message(darwin_broker *broker, process *process, broker_message *message);
bool pty_waiter_run(darwin_broker *broker, waiter *waiter);
void pty_event(darwin_broker *broker, uint32_t endpoint, bool eof);
void ptys_update(darwin_broker *broker);
void ptys_destroy(darwin_broker *broker);
pty *pty_find(darwin_broker *broker, uint32_t id);
void pty_attach(darwin_broker *broker, pty *pty, process *process);
void pty_revoke(darwin_broker *broker, pty *pty);
void pty_flush(pty *pty, bool input, bool output);

void line_input(darwin_broker *broker, pty *pty, const uint8_t *bytes, size_t size);
void line_output(pty *pty, const uint8_t *bytes, size_t size);
void line_set_canonical(darwin_broker *broker, pty *pty, bool canonical);
size_t line_available(const pty *pty);
bool line_has_room(const pty *pty);
// Returns -1 when the input only suspended the foreground group.
ssize_t line_read(darwin_broker *broker, pty *pty, uint8_t *bytes, size_t size);
void output_push(output_queue *queue, const uint8_t *bytes, size_t size);
