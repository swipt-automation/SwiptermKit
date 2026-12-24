#include "worker/events.h"

#include "broker/message.h"
#include "broker/protocol.h"
#include "runner/filesystem/descriptors.h"
#include "worker/control.h"
#include "worker/shim.h"
#include "worker/process.h"
#include "worker/terminal.h"

#include <errno.h>
#include <os/lock.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/select.h>
#include <time.h>

// MARK: - Time

typedef struct {
    bool infinite;
    uint64_t deadline;
} wait_limit;

static wait_limit limit_after(const struct timespec *timeout) {
    if (!timeout) {
        return (wait_limit){.infinite = true};
    }
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), delay;
    if (__builtin_mul_overflow((uint64_t)timeout->tv_sec, NSEC_PER_SEC, &delay) ||
        __builtin_add_overflow(delay, now + (uint64_t)timeout->tv_nsec, &delay)) {
        return (wait_limit){.infinite = true};
    }
    return (wait_limit){.deadline = delay};
}

static const struct timespec *limit_remaining(const wait_limit *limit, struct timespec *storage) {
    if (limit->infinite) {
        return nullptr;
    }
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t left = limit->deadline > now ? limit->deadline - now : 0;
    *storage = (struct timespec){.tv_sec = (time_t)(left / NSEC_PER_SEC), .tv_nsec = (long)(left % NSEC_PER_SEC)};
    return storage;
}

// MARK: - Terminals

typedef enum : uint32_t {
    STATE_READABLE = 1 << 0,
    STATE_ENDED = 1 << 1,
} terminal_state;

static size_t available(const darwin_pty_handle *handle) {
    return handle->endpoint.master ? handle->page->master_out_avail : handle->page->slave_in_avail;
}

static uint32_t state_of(const darwin_pty_handle *handle) {
    const darwin_pty_page *page = handle->page;
    bool ended = handle->endpoint.master ? page->master_eof != 0
                                         : page->master_closed || page->revoked_gen > handle->endpoint.revoked_gen;
    return (ended ? STATE_ENDED | STATE_READABLE : 0) | (available(handle) ? STATE_READABLE : 0);
}

// Tells what a terminal has, or returns false for another descriptor.
static bool peek(int fd, uint32_t *state) {
    darwin_pty_handle handle;
    if (!terminal_enter(fd, &handle)) {
        return false;
    }
    *state = state_of(&handle);
    terminal_leave();
    return true;
}

// The same once the kernel reported that a wake byte is there.
static bool confirm(int fd, uint32_t *state) {
    darwin_pty_handle handle;
    if (!terminal_enter(fd, &handle)) {
        return false;
    }
    *state = darwin_client_pty_readable(worker_process.broker, &handle, fd) ? STATE_READABLE | state_of(&handle) : 0;
    terminal_leave();
    return true;
}

// MARK: - poll

enum : short { POLL_READ = POLLIN | POLLRDNORM };

static int poll_files(struct pollfd *files, nfds_t count, const struct timespec *timeout) {
    wait_limit limit = limit_after(timeout);
    for (;;) {
        bool ready = false;
        for (nfds_t index = 0; index < count && !ready; ++index) {
            uint32_t state;
            ready = (files[index].events & POLL_READ) && peek(files[index].fd, &state) && state;
        }
        struct timespec storage;
        const struct timespec *remaining = limit_remaining(&limit, &storage);
        int milliseconds = -1;
        if (ready) {
            milliseconds = 0;
        } else if (remaining) {
            uint64_t left = (uint64_t)remaining->tv_sec * 1000 + (uint64_t)(remaining->tv_nsec + 999999) / 1000000;
            milliseconds = (int)MIN(left, (uint64_t)INT_MAX);
        }
        int result = poll(files, count, milliseconds);
        if (result < 0) {
            return -1;
        }
        int found = 0;
        for (nfds_t index = 0; index < count; ++index) {
            struct pollfd *file = &files[index];
            uint32_t state;
            bool terminal = file->revents & POLL_READ             ? confirm(file->fd, &state)
                            : ready && (file->events & POLL_READ) ? peek(file->fd, &state)
                                                                  : false;
            if (terminal) {
                file->revents &= ~POLL_READ;
                if (state & STATE_READABLE) {
                    file->revents |= file->events & POLL_READ;
                }
                if (state & STATE_ENDED) {
                    file->revents = (short)((file->revents & ~(POLLOUT | POLLWRBAND)) | POLLHUP);
                }
            }
            found += file->revents != 0;
        }
        if (found || (!ready && milliseconds == 0)) {
            return found;
        }
    }
}

int guest_poll(struct pollfd *files, nfds_t count, int timeout) {
    struct timespec time = {.tv_sec = timeout / 1000, .tv_nsec = timeout % 1000 * 1000000L};
    return poll_files(files, count, timeout < 0 ? nullptr : &time);
}
WORKER_SHIM_AS(poll, guest_poll)

// MARK: - select

static size_t set_size(int count) {
    return (size_t)howmany(count, NFDBITS) * sizeof(fd_mask);
}

static bool set_contains(const fd_set *set, int fd) {
    return (((const fd_mask *)set)[fd / (int)NFDBITS] & (fd_mask)(1u << (fd % (int)NFDBITS))) != 0;
}

static void set_change(fd_set *set, int fd, bool present) {
    fd_mask *word = &((fd_mask *)set)[fd / (int)NFDBITS];
    fd_mask bit = (fd_mask)(1u << (fd % (int)NFDBITS));
    *word = present ? *word | bit : *word & ~bit;
}

static int wait_select(int count, fd_set *reading, fd_set *writing, fd_set *failing, const struct timespec *timeout,
                       const sigset_t *mask) {
    if (!reading || count <= 0 || count > (1 << 16)) {
        return pselect(count, reading, writing, failing, timeout, mask);
    }
    size_t size = set_size(count);
    fd_mask wanted_read[size / sizeof(fd_mask)], wanted_write[size / sizeof(fd_mask)],
        wanted_fail[size / sizeof(fd_mask)];
    memcpy(wanted_read, reading, size);
    if (writing) {
        memcpy(wanted_write, writing, size);
    }
    if (failing) {
        memcpy(wanted_fail, failing, size);
    }
    wait_limit limit = limit_after(timeout);
    for (;;) {
        bool ready = false;
        for (int fd = 0; fd < count && !ready; ++fd) {
            uint32_t state;
            ready = set_contains((fd_set *)wanted_read, fd) && peek(fd, &state) && state;
        }
        struct timespec storage;
        const struct timespec *remaining = limit_remaining(&limit, &storage);
        if (ready) {
            storage = (struct timespec){};
            remaining = &storage;
        }
        int result = pselect(count, reading, writing, failing, remaining, mask);
        if (result < 0) {
            return -1;
        }
        for (int fd = 0; fd < count; ++fd) {
            if (!set_contains((fd_set *)wanted_read, fd)) {
                continue;
            }
            bool reported = set_contains(reading, fd);
            uint32_t state;
            if ((reported || ready) && (reported ? confirm(fd, &state) : peek(fd, &state)) &&
                reported != ((state & STATE_READABLE) != 0)) {
                set_change(reading, fd, !reported);
                result += reported ? -1 : 1;
            }
        }
        if (result || (!ready && remaining && !remaining->tv_sec && !remaining->tv_nsec)) {
            return result;
        }
        memcpy(reading, wanted_read, size);
        if (writing) {
            memcpy(writing, wanted_write, size);
        }
        if (failing) {
            memcpy(failing, wanted_fail, size);
        }
    }
}

static int shim_select(int count, fd_set *reading, fd_set *writing, fd_set *failing, struct timeval *timeout) {
    struct timespec time;
    if (timeout) {
        if (timeout->tv_sec < 0 || timeout->tv_usec < 0 || timeout->tv_usec >= (int)USEC_PER_SEC) {
            return shim_fail(EINVAL);
        }
        TIMEVAL_TO_TIMESPEC(timeout, &time);
    }
    return wait_select(count, reading, writing, failing, timeout ? &time : nullptr, nullptr);
}
WORKER_SHIM(select)

static int shim_pselect(int count, fd_set *reading, fd_set *writing, fd_set *failing, const struct timespec *timeout,
                        const sigset_t *mask) {
    guest_thread *thread = thread_current();
    sigset_t previous = thread->mask;
    if (mask) {
        thread->mask = *mask;
    }
    int result = wait_select(count, reading, writing, failing, timeout, mask);
    thread->mask = previous;
    return result;
}
WORKER_SHIM(pselect)

// MARK: - kqueue

typedef struct process_watch {
    struct process_watch *next;
    uint64_t id;
    pid_t process;
    uint16_t flags;
    uint32_t wanted;
    uint32_t pending;
    int64_t data;
    uint64_t context;
    bool enabled;
} process_watch;

typedef enum {
    KEVENT_LEGACY,
    KEVENT_64,
    KEVENT_QOS,
} kevent_type;

typedef struct {
    _Atomic uint32_t count;
    uint16_t flags;
    bool enabled;
    uint64_t context;
} signal_watch;

// The signal thread walks the queues without a lock, so they are never freed, only used again.
typedef struct event_queue {
    struct event_queue *next;
    _Atomic int fd;
    kevent_type type;
    mach_port_t port;
    process_watch *processes;
    // The signals that have a watch.
    _Atomic sigset_t signals;
    _Atomic bool woken;
    signal_watch signal[NSIG];
} event_queue;

static os_unfair_lock queues_lock = OS_UNFAIR_LOCK_INIT;
static _Atomic(event_queue *) queues;

// The three structures begin with the same members and differ in where the others lie.
typedef struct {
    size_t size;
    size_t fflags;
    size_t data;
    size_t context;
} kevent_layout;

static const kevent_layout layouts[] = {
    [KEVENT_LEGACY] = {32, 12, 16, 24},
    [KEVENT_64] = {48, 12, 16, 24},
    [KEVENT_QOS] = {72, 24, 32, 16},
};

typedef struct {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
} kevent_head;

static_assert(sizeof(struct kevent) == 32 && offsetof(struct kevent, udata) == 24);
static_assert(sizeof(struct kevent64_s) == 48 && offsetof(struct kevent64_s, udata) == 24);

typedef struct {
    int fd;
    kevent_type type;
    unsigned flags;
    void *data_out;
    size_t *data_available;
} kevent_call;

extern int kevent_qos(int queue, const void *changes, int change_count, void *events, int event_count, void *data_out,
                      size_t *data_available, unsigned flags);

enum : unsigned { EVENTS_IMMEDIATE = 0x1 };

static int native(const kevent_call *call, const void *changes, int change_count, void *events, int event_count,
                  const struct timespec *timeout, bool immediate) {
    static const struct timespec none;
    switch (call->type) {
    case KEVENT_LEGACY:
        return kevent(call->fd, changes, change_count, events, event_count, immediate ? &none : timeout);
    case KEVENT_64:
        return kevent64(call->fd, changes, change_count, events, event_count, call->flags, immediate ? &none : timeout);
    case KEVENT_QOS:
        return kevent_qos(call->fd, changes, change_count, events, event_count, call->data_out, call->data_available,
                          call->flags | (immediate ? EVENTS_IMMEDIATE : 0));
    }
}

static sigset_t lock_queues(void) {
    sigset_t previous;
    signals_block(&previous);
    os_unfair_lock_lock(&queues_lock);
    return previous;
}

static void unlock_queues(sigset_t previous) {
    os_unfair_lock_unlock(&queues_lock);
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
}

static event_queue *find_queue(int fd) {
    event_queue *queue = queues;
    while (queue && queue->fd != fd) {
        queue = queue->next;
    }
    return queue;
}

static int change_wakeup(const kevent_call *call, mach_port_t port, uint16_t flags) {
    alignas(uint64_t) uint8_t change[72] = {};
    memcpy(change, &(kevent_head){.ident = port, .filter = EVFILT_MACHPORT, .flags = flags}, 12);
    return native(call, change, 1, nullptr, 0, nullptr, true);
}

static void wake(event_queue *queue) {
    if (atomic_exchange(&queue->woken, true)) {
        return;
    }
    darwin_event event = {.kind = DARWIN_EVENT_WATCH};
    broker_message message = {.kind = BROKER_EVENT, .data = &event, .size = sizeof(event)};
    broker_destination destination = {.port = queue->port, .type = MACH_MSG_TYPE_MAKE_SEND, .wait = false};
    if (broker_send(destination, &message) != KERN_SUCCESS) {
        // The queue is full of notifications, each of which makes the reader look at the signals too.
        queue->woken = false;
    }
}

static void release_queue(event_queue *queue) {
    change_wakeup(&(kevent_call){.fd = queue->fd, .type = queue->type}, queue->port, EV_DELETE);
    queue->signals = 0;
    while (queue->processes) {
        process_watch *watch = queue->processes;
        queue->processes = watch->next;
        darwin_client_unwatch_process(worker_process.broker, watch->id);
        free(watch);
    }
    queue->fd = -1;
}

void events_forget(int fd) {
    if (fd < 0 || !find_queue(fd)) {
        return;
    }
    sigset_t previous = lock_queues();
    event_queue *queue = find_queue(fd);
    if (queue) {
        release_queue(queue);
    }
    unlock_queues(previous);
}

void events_lock(void) {
    os_unfair_lock_lock(&queues_lock);
}

void events_unlock(void) {
    os_unfair_lock_unlock(&queues_lock);
}

void events_reset(void) {
    for (event_queue *queue = queues; queue; queue = queue->next) {
        if (queue->fd >= 0) {
            release_queue(queue);
        }
    }
}

static event_queue *create_queue(void) {
    mach_port_t port;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) != KERN_SUCCESS) {
        errno = ENOMEM;
        return nullptr;
    }
    mach_port_limits_t limits = {.mpl_qlimit = MACH_PORT_QLIMIT_LARGE};
    mach_port_set_attributes(mach_task_self(), port, MACH_PORT_LIMITS_INFO, (mach_port_info_t)&limits,
                             MACH_PORT_LIMITS_INFO_COUNT);
    event_queue *queue = calloc(1, sizeof(*queue));
    queue->fd = -1;
    queue->port = port;
    queue->next = queues;
    queues = queue;
    return queue;
}

static event_queue *open_queue(const kevent_call *call) {
    event_queue *queue = find_queue(call->fd);
    if (queue) {
        return queue;
    }
    queue = find_queue(-1) ?: create_queue();
    // The kernel ties a queue to the structure that it is first used with.
    if (!queue || change_wakeup(call, queue->port, EV_ADD) != 0) {
        return nullptr;
    }
    queue->type = call->type;
    queue->fd = call->fd;
    return queue;
}

static process_watch **find_watch(event_queue *queue, pid_t process) {
    process_watch **link = &queue->processes;
    while (*link && (*link)->process != process) {
        link = &(*link)->next;
    }
    return link;
}

static void remove_watch(process_watch **link) {
    process_watch *watch = *link;
    *link = watch->next;
    free(watch);
}

static void announce_again(const event_queue *queue, const process_watch *watch) {
    darwin_event event = {.kind = DARWIN_EVENT_WATCH, .watch = {.id = watch->id, .process = watch->process}};
    broker_message message = {.kind = BROKER_EVENT, .data = &event, .size = sizeof(event)};
    broker_send((broker_destination){.port = queue->port, .type = MACH_MSG_TYPE_MAKE_SEND, .wait = false}, &message);
}

int events_watch_process(pid_t process, uint32_t flags, mach_port_t port, uint64_t *watch_id) {
    static _Atomic uint64_t next_id;
    *watch_id = ++next_id;
    if (mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) {
        return ENOMEM;
    }
    int error = darwin_client_watch_process(worker_process.broker, process, flags, *watch_id, port);
    mach_port_deallocate(mach_task_self(), port);
    return error;
}

static int change_process_watch(const kevent_call *call, const kevent_head *head, uint32_t fflags, uint64_t context) {
    pid_t process = (pid_t)head->ident;
    event_queue *queue = open_queue(call);
    if (!queue) {
        return errno;
    }
    process_watch **link = find_watch(queue, process);
    process_watch *watch = *link;
    if (head->flags & EV_DELETE) {
        if (!watch) {
            return ENOENT;
        }
        darwin_client_unwatch_process(worker_process.broker, watch->id);
        remove_watch(link);
        return 0;
    }
    if (head->flags & EV_ADD) {
        if (!watch) {
            watch = calloc(1, sizeof(*watch));
            watch->process = process;
            watch->enabled = true;
            watch->next = queue->processes;
            queue->processes = watch;
            link = &queue->processes;
        } else {
            darwin_client_unwatch_process(worker_process.broker, watch->id);
        }
        watch->flags = head->flags;
        watch->wanted = fflags;
        watch->context = context;
        int error = events_watch_process(process, fflags, queue->port, &watch->id);
        if (error) {
            remove_watch(link);
            return error;
        }
    } else if (!watch) {
        return ENOENT;
    }
    if (head->flags & EV_DISABLE) {
        watch->enabled = false;
    } else if (head->flags & EV_ENABLE) {
        watch->enabled = true;
        if (watch->pending) {
            announce_again(queue, watch);
        }
    }
    return 0;
}

static int change_signal_watch(const kevent_call *call, const kevent_head *head, uint64_t context) {
    if (!head->ident || head->ident >= NSIG) {
        // The kernel accepts these too.
        return head->flags & EV_ADD ? 0 : ENOENT;
    }
    event_queue *queue = open_queue(call);
    if (!queue) {
        return errno;
    }
    sigset_t bit = sigmask((int)head->ident);
    signal_watch *watch = &queue->signal[head->ident];
    bool exists = (queue->signals & bit) != 0;
    if (!exists && !(head->flags & EV_ADD)) {
        return ENOENT;
    }
    if (head->flags & EV_DELETE) {
        queue->signals &= ~bit;
        signals_publish();
        return 0;
    }
    if (head->flags & EV_ADD) {
        watch->context = context;
        if (!exists) {
            watch->flags = head->flags;
            watch->count = 0;
            watch->enabled = true;
            queue->signals |= bit;
            signals_publish();
        }
    }
    if (head->flags & EV_DISABLE) {
        watch->enabled = false;
    } else if (head->flags & EV_ENABLE) {
        watch->enabled = true;
        if (watch->count) {
            wake(queue);
        }
    }
    return 0;
}

sigset_t events_signals(void) {
    sigset_t signals = 0;
    for (const event_queue *queue = queues; queue; queue = queue->next) {
        signals |= queue->signals;
    }
    return signals;
}

void events_signal(int number) {
    for (event_queue *queue = queues; queue; queue = queue->next) {
        if (queue->signals & sigmask(number)) {
            ++queue->signal[number].count;
            wake(queue);
        }
    }
}

static void write_event(uint8_t *event, const kevent_layout *layout, const kevent_head *head, uint32_t fflags,
                        int64_t data, uint64_t context) {
    memset(event, 0, layout->size);
    memcpy(event, head, 12);
    memcpy(event + layout->fflags, &fflags, sizeof(fflags));
    memcpy(event + layout->data, &data, sizeof(data));
    memcpy(event + layout->context, &context, sizeof(context));
}

static uint16_t reported_flags(uint16_t flags) {
    return (flags & ~(EV_ENABLE | EV_DISABLE | EV_RECEIPT)) | EV_CLEAR;
}

static int take_signal_events(int fd, const kevent_layout *layout, uint8_t *events, int capacity) {
    sigset_t previous = lock_queues();
    event_queue *queue = find_queue(fd);
    int taken = 0;
    for (int number = 1; queue && number < NSIG; ++number) {
        signal_watch *watch = &queue->signal[number];
        if (!(queue->signals & sigmask(number)) || !watch->enabled || !watch->count) {
            continue;
        }
        if (taken == capacity) {
            wake(queue);
            break;
        }
        kevent_head head = {.ident = (uint64_t)number, .filter = EVFILT_SIGNAL, .flags = reported_flags(watch->flags)};
        write_event(events + (size_t)taken++ * layout->size, layout, &head, 0, atomic_exchange(&watch->count, 0),
                    watch->context);
        if (watch->flags & EV_ONESHOT) {
            queue->signals &= ~sigmask(number);
            signals_publish();
        } else if (watch->flags & EV_DISPATCH) {
            watch->enabled = false;
        }
    }
    unlock_queues(previous);
    return taken;
}

// Turns the next notification into an event. Returns false when there is none to report.
static bool take_process_event(int fd, uint64_t port, const kevent_layout *layout, uint8_t *event, bool *ours) {
    sigset_t previous = lock_queues();
    event_queue *queue = find_queue(fd);
    *ours = queue && queue->port == port;
    broker_packet packet;
    bool reported = false;
    if (*ours && broker_receive(queue->port, MACH_RCV_TIMEOUT, &packet) == KERN_SUCCESS) {
        darwin_event notification;
        memcpy(&notification, packet.message.data, sizeof(notification));
        broker_packet_dispose(&packet);
        if (!notification.watch.id) {
            queue->woken = false;
        }
        process_watch **link = find_watch(queue, notification.watch.process);
        process_watch *watch = *link;
        if (watch && watch->id == notification.watch.id) {
            watch->pending |= notification.watch.flags;
            if (notification.watch.flags & NOTE_EXITSTATUS) {
                watch->data = notification.watch.data;
            }
            if (watch->enabled && watch->pending) {
                bool ended = (watch->pending & NOTE_EXIT) != 0;
                kevent_head head = {
                    .ident = (uint64_t)watch->process,
                    .filter = EVFILT_PROC,
                    .flags = reported_flags(watch->flags) | (ended ? EV_EOF | EV_ONESHOT : 0),
                };
                write_event(event, layout, &head, watch->pending, watch->data, watch->context);
                reported = true;
                watch->pending = 0;
                if (ended) {
                    remove_watch(link);
                } else if (watch->flags & EV_ONESHOT) {
                    darwin_client_unwatch_process(worker_process.broker, watch->id);
                    remove_watch(link);
                } else if (watch->flags & EV_DISPATCH) {
                    watch->enabled = false;
                }
            }
        }
    }
    unlock_queues(previous);
    return reported;
}

static void rearm(const kevent_call *call, const uint8_t *event) {
    kevent_head head;
    memcpy(&head, event, 12);
    if (!(head.flags & (EV_ONESHOT | EV_DISPATCH))) {
        return;
    }
    uint8_t change[72];
    memcpy(change, event, layouts[call->type].size);
    head.flags = (uint16_t)((head.flags & ~EV_EOF) | EV_ADD | EV_ENABLE);
    memcpy(change, &head, 12);
    native(call, change, 1, nullptr, 0, nullptr, true);
}

// Decides what an event of the kernel means for the program. Returns false to drop it.
static bool accept_event(const kevent_call *call, uint8_t *event, bool *woken) {
    const kevent_layout *layout = &layouts[call->type];
    kevent_head head;
    memcpy(&head, event, 12);
    if (head.flags & EV_ERROR) {
        return true;
    }
    if (head.filter == EVFILT_MACHPORT) {
        bool ours;
        bool reported = take_process_event(call->fd, head.ident, layout, event, &ours);
        *woken |= ours;
        return reported || !ours;
    }
    if (head.filter != EVFILT_READ) {
        return true;
    }
    darwin_pty_handle handle;
    int fd = (int)head.ident;
    if (!terminal_enter(fd, &handle)) {
        return true;
    }
    bool ready = darwin_client_pty_readable(worker_process.broker, &handle, fd);
    int64_t size = (int64_t)available(&handle);
    bool ended = (state_of(&handle) & STATE_ENDED) != 0;
    terminal_leave();
    if (!ready) {
        rearm(call, event);
        return false;
    }
    memcpy(event + layout->data, &size, sizeof(size));
    head.flags = (uint16_t)(ended ? head.flags | EV_EOF : head.flags & ~EV_EOF);
    memcpy(event, &head, 12);
    return true;
}

// Applies the changes one by one, since the kernel must not see those that are about processes and signals.
static int apply_changes(const kevent_call *call, const uint8_t *changes, int change_count, uint8_t *events,
                         int event_count) {
    const kevent_layout *layout = &layouts[call->type];
    int reported = 0;
    for (int index = 0; index < change_count; ++index) {
        uint8_t change[72], receipt[72];
        kevent_head head;
        memcpy(change, changes + (size_t)index * layout->size, layout->size);
        memcpy(&head, change, 12);
        int64_t error;
        if (head.filter == EVFILT_PROC || head.filter == EVFILT_SIGNAL) {
            uint32_t fflags;
            uint64_t context;
            memcpy(&fflags, change + layout->fflags, sizeof(fflags));
            memcpy(&context, change + layout->context, sizeof(context));
            sigset_t previous = lock_queues();
            error = head.filter == EVFILT_PROC ? change_process_watch(call, &head, fflags, context)
                                               : change_signal_watch(call, &head, context);
            unlock_queues(previous);
        } else {
            kevent_head request = head;
            request.flags |= EV_RECEIPT;
            memcpy(change, &request, 12);
            if (native(call, change, 1, receipt, 1, nullptr, true) < 0) {
                return -1;
            }
            memcpy(&error, receipt + layout->data, sizeof(error));
        }
        if (!error && !(head.flags & EV_RECEIPT)) {
            continue;
        }
        if (reported == event_count) {
            if (error) {
                return shim_fail((int)error);
            }
            continue;
        }
        head.flags |= EV_ERROR;
        memcpy(change, &head, 12);
        memcpy(change + layout->data, &error, sizeof(error));
        memcpy(events + (size_t)reported++ * layout->size, change, layout->size);
    }
    return reported;
}

static int wait_events(const kevent_call *call, const uint8_t *changes, int change_count, uint8_t *events,
                       int event_count, const struct timespec *timeout) {
    const kevent_layout *layout = &layouts[call->type];
    for (int index = 0; index < change_count; ++index) {
        kevent_head head;
        memcpy(&head, changes + (size_t)index * layout->size, 12);
        if (head.filter == EVFILT_PROC || head.filter == EVFILT_SIGNAL) {
            int reported = apply_changes(call, changes, change_count, events, event_count);
            if (reported || !event_count) {
                return reported;
            }
            change_count = 0;
            break;
        }
    }
    wait_limit limit = limit_after(timeout);
    bool immediate = (call->type != KEVENT_LEGACY && (call->flags & EVENTS_IMMEDIATE)) ||
                     (timeout && !timeout->tv_sec && !timeout->tv_nsec);
    for (;;) {
        struct timespec storage;
        const struct timespec *remaining = limit_remaining(&limit, &storage);
        int count =
            native(call, change_count ? changes : nullptr, change_count, events, event_count, remaining, immediate);
        change_count = 0;
        if (count <= 0) {
            return count;
        }
        int kept = 0;
        bool woken = false;
        for (int index = 0; index < count; ++index) {
            uint8_t *event = events + (size_t)index * layout->size;
            if (accept_event(call, event, &woken)) {
                memmove(events + (size_t)kept++ * layout->size, event, layout->size);
            }
        }
        if (woken) {
            kept += take_signal_events(call->fd, layout, events + (size_t)kept * layout->size, event_count - kept);
        }
        if (kept) {
            return kept;
        }
    }
}

int guest_kevent(int queue, const struct kevent *changes, int change_count, struct kevent *events, int event_count,
                 const struct timespec *timeout) {
    kevent_call call = {.fd = queue, .type = KEVENT_LEGACY};
    return darwin_fd_visible(queue)
               ? wait_events(&call, (const uint8_t *)changes, change_count, (uint8_t *)events, event_count, timeout)
               : -1;
}
WORKER_SHIM_AS(kevent, guest_kevent)

static int shim_kevent64(int queue, const struct kevent64_s *changes, int change_count, struct kevent64_s *events,
                         int event_count, unsigned flags, const struct timespec *timeout) {
    kevent_call call = {.fd = queue, .type = KEVENT_64, .flags = flags};
    return darwin_fd_visible(queue)
               ? wait_events(&call, (const uint8_t *)changes, change_count, (uint8_t *)events, event_count, timeout)
               : -1;
}
WORKER_SHIM(kevent64)

static int shim_kevent_qos(int queue, const void *changes, int change_count, void *events, int event_count,
                           void *data_out, size_t *data_available, unsigned flags) {
    kevent_call call = {
        .fd = queue, .type = KEVENT_QOS, .flags = flags, .data_out = data_out, .data_available = data_available};
    return darwin_fd_visible(queue) ? wait_events(&call, changes, change_count, events, event_count, nullptr) : -1;
}
WORKER_SHIM(kevent_qos)
