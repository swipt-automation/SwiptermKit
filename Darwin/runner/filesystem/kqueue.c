#include "runner/filesystem/kqueue.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/vfd.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/copy.h"
#include "shared/fs_client.h"
#include "shared/lock.h"
#include "shared/registry.h"
#include "shared/wait.h"
#include "shared/wait_limit.h"
#ifdef DARWIN_WORKER
#include "broker/message.h"
#include "broker/protocol.h"
#include "worker/events.h"
#include "worker/process.h"
#endif

#include <errno.h>
#include <os/lock.h>
#include <stdlib.h>
#include <string.h>
#include <sys/queue.h>
#include <sys/stat.h>
#include <unistd.h>

// MARK: - Structures of the kernel

typedef enum {
    KEVENT_LEGACY,
    KEVENT_64,
    KEVENT_QOS,
} kevent_type;

enum : size_t { KEVENT_MAX_SIZE = 72 };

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
    [KEVENT_QOS] = {KEVENT_MAX_SIZE, 24, 32, 16},
};

static_assert(sizeof(struct kevent) == 32 && offsetof(struct kevent, udata) == 24);
static_assert(sizeof(struct kevent64_s) == 48 && offsetof(struct kevent64_s, udata) == 24);

extern int kevent_qos(int queue, const void *changes, int change_count, void *events, int event_count, void *data_out,
                      size_t *data_available, unsigned flags);

typedef struct {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
} kevent_head;

enum : size_t { KEVENT_HEAD_SIZE = 12 };

typedef struct {
    int fd;
    kevent_type type;
    unsigned flags;
    void *data_out;
    size_t *data_available;
} kevent_call;

static int wait_native(const kevent_call *call, const void *changes, int change_count, void *events, int event_count,
                       const struct timespec *timeout) {
    switch (call->type) {
    case KEVENT_LEGACY:
        return (int)DARWIN_WAIT(SYS_kevent, call->fd, changes, change_count, events, event_count, timeout);
    case KEVENT_64:
        return (int)DARWIN_WAIT(SYS_kevent64, call->fd, changes, change_count, events, event_count, call->flags,
                                timeout);
    case KEVENT_QOS:
        return (int)DARWIN_WAIT(SYS_kevent_qos, call->fd, changes, change_count, events, event_count, call->data_out,
                                call->data_available, call->flags);
    }
}

// Makes one change. The caller may hold a lock, so the thread must not stop here.
static int change_native(const kevent_call *call, const void *change, void *receipt) {
    static const struct timespec none;
    int count = receipt ? 1 : 0;
    switch (call->type) {
    case KEVENT_LEGACY:
        return (kevent)(call->fd, change, 1, receipt, count, &none);
    case KEVENT_64:
        return (kevent64)(call->fd, change, 1, receipt, count, call->flags, &none);
    case KEVENT_QOS:
        return (kevent_qos)(call->fd, change, 1, receipt, count, call->data_out, call->data_available,
                            call->flags | KEVENT_FLAG_IMMEDIATE);
    }
}

static void write_event(uint8_t *event, const kevent_layout *layout, const kevent_head *head, uint32_t fflags,
                        int64_t data, uint64_t context) {
    memset(event, 0, layout->size);
    memcpy(event, head, KEVENT_HEAD_SIZE);
    memcpy(event + layout->fflags, &fflags, sizeof(fflags));
    memcpy(event + layout->data, &data, sizeof(data));
    memcpy(event + layout->context, &context, sizeof(context));
}

// MARK: - Watches

// What the kernel cannot watch, since only this process or the broker knows it.
typedef struct event_watch {
    TAILQ_ENTRY(event_watch) link;
    uint64_t id;
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t pending;
    int64_t data;
    uint64_t context;
    // NULL for a process.
    fs_client *client;
    apfs_ino_t ino;
    bool enabled;
    // Whether there can be something to report.
    bool active;
} event_watch;

typedef TAILQ_HEAD(event_watches, event_watch) event_watches;

// What the descriptors that dup(2) and its relatives make of one kqueue(2) share. The kernel reports the event
// `internal` of a queue as long as one of its watches is enabled and active.
typedef struct darwin_kqueue {
    LIST_ENTRY(darwin_kqueue) link;
    unsigned refcount;
    // One of the descriptors.
    int fd;
    // Whether the kernel has the events that serve the watches, which are of `type`.
    bool prepared;
    kevent_type type;
    event_watches watches;
#ifdef DARWIN_WORKER
    mach_port_t port;
#endif
} darwin_kqueue;

// Its address marks the events that only this file uses.
static const uint8_t internal;
static os_unfair_lock queues_lock = OS_UNFAIR_LOCK_INIT;
static LIST_HEAD(, darwin_kqueue) queues = LIST_HEAD_INITIALIZER(queues);
static _Atomic(darwin_kqueue *) descriptors[DARWIN_MAX_FILES];
static _Atomic uint32_t file_watch_count;
// How many of them each descriptor has.
static _Atomic uint16_t file_watches[DARWIN_MAX_FILES];
static uint64_t last_watch_id;

static darwin_kqueue *find_queue(int fd) {
    return (unsigned)fd < DARWIN_MAX_FILES ? descriptors[fd] : nullptr;
}

static int change_queue(const darwin_kqueue *queue, uint64_t ident, int16_t filter, uint16_t flags, uint32_t fflags) {
    kevent_call call = {.fd = queue->fd, .type = queue->type};
    alignas(uint64_t) uint8_t change[KEVENT_MAX_SIZE];
    write_event(change, &layouts[queue->type], &(kevent_head){.ident = ident, .filter = filter, .flags = flags}, fflags,
                0, (uintptr_t)&internal);
    return change_native(&call, change, nullptr);
}

static void wake(const darwin_kqueue *queue) {
    change_queue(queue, (uintptr_t)&internal, EVFILT_USER, 0, NOTE_TRIGGER);
}

static int change_client(const darwin_kqueue *queue, const fs_client *client, uint16_t flags) {
    int fd = fs_client_vnode_fd(client);
    return darwin_fd_unlimited(^{ return change_queue(queue, (uint64_t)fd, EVFILT_READ, flags, 0); });
}

static bool uses_client(const darwin_kqueue *queue, const fs_client *client) {
    const event_watch *watch;
    TAILQ_FOREACH(watch, &queue->watches, link) {
        if (watch->client == client) {
            return true;
        }
    }
    return false;
}

static int prepare_queue(darwin_kqueue *queue, kevent_type type) {
    if (queue->prepared) {
        return 0;
    }
    // The kernel ties a queue to the structure that it is first used with.
    queue->type = type;
    if (change_queue(queue, (uintptr_t)&internal, EVFILT_USER, EV_ADD | EV_CLEAR, 0) != 0) {
        return errno;
    }
#ifdef DARWIN_WORKER
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &queue->port) != KERN_SUCCESS) {
        return ENOMEM;
    }
    mach_port_limits_t limits = {.mpl_qlimit = MACH_PORT_QLIMIT_LARGE};
    mach_port_set_attributes(mach_task_self(), queue->port, MACH_PORT_LIMITS_INFO, (mach_port_info_t)&limits,
                             MACH_PORT_LIMITS_INFO_COUNT);
    change_queue(queue, queue->port, EVFILT_MACHPORT, EV_ADD, 0);
#endif
    queue->prepared = true;
    return 0;
}

// Ends what the server or the broker does for the watch.
static void remove_watch(darwin_kqueue *queue, event_watch *watch) {
    TAILQ_REMOVE(&queue->watches, watch, link);
    if (watch->client) {
        --file_watch_count;
        --file_watches[(int)watch->ident];
        fs_client_vnode_unwatch(watch->client, watch->ino, watch->id);
    }
#ifdef DARWIN_WORKER
    else if (!(watch->pending & NOTE_EXIT)) {
        darwin_client_unwatch_process(worker_process.broker, watch->id);
    }
#endif
    process_free(watch);
}

static void attach_descriptor(darwin_kqueue *queue, int fd) {
    ++queue->refcount;
    descriptors[fd] = queue;
}

static void detach_descriptor(int fd) {
    darwin_kqueue *queue = descriptors[fd];
    descriptors[fd] = nullptr;
    if (--queue->refcount) {
        for (int other = 0; queue->fd == fd; ++other) {
            if (descriptors[other] == queue) {
                queue->fd = other;
            }
        }
        return;
    }
    event_watch *watch, *next;
    TAILQ_FOREACH_SAFE(watch, &queue->watches, link, next) {
        remove_watch(queue, watch);
    }
#ifdef DARWIN_WORKER
    if (queue->prepared) {
        mach_port_mod_refs(mach_task_self(), queue->port, MACH_PORT_RIGHT_RECEIVE, -1);
    }
#endif
    LIST_REMOVE(queue, link);
    process_free(queue);
}

static void remove_file_watch(darwin_kqueue *queue, event_watch *watch) {
    fs_client *client = watch->client;
    remove_watch(queue, watch);
    if (!uses_client(queue, client)) {
        change_client(queue, client, EV_DELETE);
    }
}

bool darwin_kqueue_created(int fd) {
    darwin_kqueue *queue = process_calloc(1, sizeof(*queue));
    if (!queue) {
        errno = ENOMEM;
        return false;
    }
    queue->fd = fd;
    TAILQ_INIT(&queue->watches);
    os_unfair_lock_lock(&queues_lock);
    LIST_INSERT_HEAD(&queues, queue, link);
    attach_descriptor(queue, fd);
    os_unfair_lock_unlock(&queues_lock);
    return true;
}

void darwin_kqueue_copied(int source, int fd) {
    if (source == fd || !find_queue(source)) {
        return;
    }
    os_unfair_lock_lock(&queues_lock);
    darwin_kqueue *queue = find_queue(source);
    if (queue) {
        attach_descriptor(queue, fd);
    }
    os_unfair_lock_unlock(&queues_lock);
}

bool darwin_kqueue_contains(int fd) {
    return find_queue(fd) != nullptr;
}
DARWIN_ENTRY(darwin_kqueue_contains)

void darwin_kqueue_forget(int fd) {
    if ((unsigned)fd >= DARWIN_MAX_FILES || (!find_queue(fd) && !file_watches[fd])) {
        return;
    }
    os_unfair_lock_lock(&queues_lock);
    if (find_queue(fd)) {
        detach_descriptor(fd);
    }
    darwin_kqueue *queue;
    LIST_FOREACH(queue, &queues, link) {
        event_watch *watch, *next;
        TAILQ_FOREACH_SAFE(watch, &queue->watches, link, next) {
            if (watch->client && (int)watch->ident == fd) {
                remove_file_watch(queue, watch);
            }
        }
    }
    os_unfair_lock_unlock(&queues_lock);
}

void darwin_kqueue_moved(const fs_client *client, apfs_ino_t ino) {
    if (!file_watch_count) {
        return;
    }
    os_unfair_lock_lock(&queues_lock);
    darwin_kqueue *queue;
    LIST_FOREACH(queue, &queues, link) {
        event_watch *watch;
        TAILQ_FOREACH(watch, &queue->watches, link) {
            if (watch->client == client && watch->ino == ino && watch->filter != EVFILT_VNODE) {
                watch->active = true;
                if (watch->enabled) {
                    wake(queue);
                }
            }
        }
    }
    os_unfair_lock_unlock(&queues_lock);
}

#ifdef DARWIN_WORKER
void darwin_kqueue_close_all(void) {
    while (!LIST_EMPTY(&queues)) {
        int fd = LIST_FIRST(&queues)->fd;
        detach_descriptor(fd);
        (close)(fd);
    }
}
DARWIN_ENTRY(darwin_kqueue_close_all)

#else
// The kernel does not hand queues to a child.
void darwin_kqueue_fork_child(void) {
    LIST_INIT(&queues);
    memset(descriptors, 0, sizeof(descriptors));
    file_watch_count = 0;
    memset((void *)file_watches, 0, sizeof(file_watches));
}
#endif

// MARK: - Changes

// Whether the kernel must not see a change.
static bool handles(const kevent_head *head) {
#ifdef DARWIN_WORKER
    if (head->filter == EVFILT_PROC) {
        return true;
    }
#endif
    return (head->filter == EVFILT_VNODE || head->filter == EVFILT_READ || head->filter == EVFILT_WRITE) &&
           darwin_vfd_is_virtual((int)head->ident);
}

// Starts what makes the watch active, or changes what it is about.
static int watch_file(darwin_kqueue *queue, event_watch *watch, uint32_t events) {
    int error = -fs_client_vnode_watch(watch->client, watch->ino, events, watch->id);
    if (!error && change_client(queue, watch->client, EV_ADD | EV_CLEAR) != 0) {
        error = errno;
    }
    return error;
}

static int change_watch(const kevent_call *call, const kevent_head *head, uint32_t fflags, uint64_t context) {
    darwin_kqueue *queue = find_queue(call->fd);
    int unprepared = queue ? prepare_queue(queue, call->type) : EBADF;
    if (unprepared) {
        return unprepared;
    }
    event_watch *watch;
    TAILQ_FOREACH(watch, &queue->watches, link) {
        if (watch->ident == head->ident && watch->filter == head->filter) {
            break;
        }
    }
    bool process = head->filter == EVFILT_PROC;
    if (head->flags & EV_DELETE) {
        if (!watch) {
            return ENOENT;
        }
        if (process) {
            remove_watch(queue, watch);
        } else {
            remove_file_watch(queue, watch);
        }
        return 0;
    }
    if (head->flags & EV_ADD) {
        darwin_vfd_file file = {};
        apfs_stat info = {};
        if (!process) {
            if (!darwin_vfd_get_file((int)head->ident, &file)) {
                return EBADF;
            }
            int error = head->filter != EVFILT_VNODE ? -fs_client_getattr(file.client, file.ino, &info) : 0;
            if (error || S_ISDIR(info.mode)) {
                return error ?: EINVAL;
            }
        }
        if (!watch) {
            watch = process_calloc(1, sizeof(*watch));
            if (!watch) {
                return ENOMEM;
            }
            *watch = (event_watch){
                .id = process ? 0 : ++last_watch_id,
                .ident = head->ident,
                .filter = head->filter,
                .client = file.client,
                .ino = file.ino,
                .enabled = true,
            };
            TAILQ_INSERT_TAIL(&queue->watches, watch, link);
            if (!process) {
                ++file_watch_count;
                ++file_watches[(int)watch->ident];
            }
        }
#ifdef DARWIN_WORKER
        else if (process) {
            darwin_client_unwatch_process(worker_process.broker, watch->id);
        }
#endif
        watch->flags = (uint16_t)(head->flags & ~(EV_ENABLE | EV_DISABLE));
        watch->context = context;
#ifdef DARWIN_WORKER
        if (process) {
            watch->flags |= EV_CLEAR;
            int error = events_watch_process((pid_t)head->ident, fflags, queue->port, &watch->id);
            if (error) {
                remove_watch(queue, watch);
                return error;
            }
        } else
#endif
        {
            // The kernel looks at the size again after any event of the file.
            int error = watch_file(queue, watch, head->filter == EVFILT_VNODE ? fflags : UINT32_MAX);
            if (error) {
                remove_file_watch(queue, watch);
                return error;
            }
        }
    } else if (!watch) {
        return ENOENT;
    }
    if (head->flags & EV_DISABLE) {
        watch->enabled = false;
    } else if (head->flags & EV_ENABLE) {
        watch->enabled = true;
    }
    if (head->filter == EVFILT_READ || head->filter == EVFILT_WRITE) {
        watch->active = true;
    }
    if (watch->enabled && watch->active) {
        wake(queue);
    }
    return 0;
}

// Applies the changes one by one, since the kernel must not see all of them.
static int apply_changes(const kevent_call *call, const uint8_t *changes, int change_count, uint8_t *events,
                         int event_count) {
    const kevent_layout *layout = &layouts[call->type];
    int reported = 0;
    for (int index = 0; index < change_count; ++index) {
        alignas(uint64_t) uint8_t change[KEVENT_MAX_SIZE], receipt[KEVENT_MAX_SIZE];
        kevent_head head;
        // The events can take the place of the changes.
        if (!copyin(changes + (size_t)index * layout->size, change, layout->size)) {
            return -1;
        }
        memcpy(&head, change, KEVENT_HEAD_SIZE);
        int64_t error;
        if (handles(&head)) {
            uint32_t fflags;
            uint64_t context;
            memcpy(&fflags, change + layout->fflags, sizeof(fflags));
            memcpy(&context, change + layout->context, sizeof(context));
            os_unfair_lock_lock(&queues_lock);
            error = change_watch(call, &head, fflags, context);
            os_unfair_lock_unlock(&queues_lock);
        } else {
            kevent_head request = head;
            request.flags |= EV_RECEIPT;
            memcpy(change, &request, KEVENT_HEAD_SIZE);
            if (change_native(call, change, receipt) < 0) {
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
        memcpy(change, &head, KEVENT_HEAD_SIZE);
        memcpy(change + layout->data, &error, sizeof(error));
        if (!copyout(change, events + (size_t)reported++ * layout->size, layout->size)) {
            return -1;
        }
    }
    return reported;
}

// MARK: - Events

static void take_file_events(int queue_fd, fs_client *client) {
    os_unfair_lock_lock(&queues_lock);
    const darwin_kqueue *receiver = find_queue(queue_fd);
    fs_client_vnode_events(client, ^(const fs_vnode_event *event) {
        darwin_kqueue *queue;
        LIST_FOREACH(queue, &queues, link) {
            event_watch *watch;
            TAILQ_FOREACH(watch, &queue->watches, link) {
                if (watch->client != client || watch->id != event->watch_id) {
                    continue;
                }
                watch->pending |= event->events;
                watch->active = true;
                if (watch->enabled && queue != receiver) {
                    wake(queue);
                }
                return;
            }
        }
    });
    os_unfair_lock_unlock(&queues_lock);
}

#ifdef DARWIN_WORKER
static void take_process_events(int queue_fd) {
    os_unfair_lock_lock(&queues_lock);
    darwin_kqueue *queue = find_queue(queue_fd);
    broker_packet packet;
    while (queue && queue->prepared && broker_receive(queue->port, MACH_RCV_TIMEOUT, &packet) == KERN_SUCCESS) {
        darwin_event event;
        memcpy(&event, packet.message.data, sizeof(event));
        broker_packet_dispose(&packet);
        event_watch *watch;
        TAILQ_FOREACH(watch, &queue->watches, link) {
            if (!watch->client && watch->id == event.watch.id) {
                watch->pending |= event.watch.flags;
                watch->active = watch->pending != 0;
                if (event.watch.flags & NOTE_EXITSTATUS) {
                    watch->data = event.watch.data;
                }
                break;
            }
        }
    }
    os_unfair_lock_unlock(&queues_lock);
}

// Returns false to drop the event of a terminal that has nothing to read.
static bool accept_terminal(const kevent_call *call, uint8_t *event, kevent_head *head) {
    int64_t size;
    bool ended;
    switch (events_confirm_terminal((int)head->ident, &size, &ended)) {
    case TERMINAL_OTHER:
        return true;
    case TERMINAL_IDLE:
        if (head->flags & (EV_ONESHOT | EV_DISPATCH)) {
            head->flags = (uint16_t)((head->flags & ~EV_EOF) | EV_ADD | EV_ENABLE);
            memcpy(event, head, KEVENT_HEAD_SIZE);
            change_native(call, event, nullptr);
        }
        return false;
    case TERMINAL_READABLE:
        memcpy(event + layouts[call->type].data, &size, sizeof(size));
        head->flags = (uint16_t)(ended ? head->flags | EV_EOF : head->flags & ~EV_EOF);
        memcpy(event, head, KEVENT_HEAD_SIZE);
        return true;
    }
}
#endif

// Tells what the program sees of a watch. Returns false when it is not ready.
static bool report(event_watch *watch, const kevent_layout *layout, uint8_t *event) {
    kevent_head head = {.ident = watch->ident, .filter = watch->filter, .flags = watch->flags};
    uint32_t fflags = 0;
    int64_t data = 0;
    if (watch->filter == EVFILT_READ) {
        if (darwin_vfd_remaining((int)watch->ident, &data) != 0 || data == 0) {
            return false;
        }
    } else if (watch->filter == EVFILT_WRITE) {
        data = 1;
    } else {
        fflags = watch->pending;
        data = watch->data;
    }
    if (watch->filter == EVFILT_PROC && (fflags & NOTE_EXIT)) {
        watch->flags |= EV_ONESHOT;
        head.flags |= EV_EOF | EV_ONESHOT;
    }
    write_event(event, layout, &head, fflags, data, watch->context);
    return true;
}

// Adds the events of the watches behind the first `count` ones.
static int collect(const kevent_call *call, uint8_t *events, int count, int event_count) {
    const kevent_layout *layout = &layouts[call->type];
    os_unfair_lock_lock(&queues_lock);
    darwin_kqueue *queue = find_queue(call->fd);
    bool more = false;
    event_watch *last = queue ? TAILQ_LAST(&queue->watches, event_watches) : nullptr;
    for (event_watch *watch = last ? TAILQ_FIRST(&queue->watches) : nullptr, *next; watch; watch = next) {
        next = watch == last ? nullptr : TAILQ_NEXT(watch, link);
        if (!watch->enabled || !watch->active) {
            continue;
        }
        if (count == event_count) {
            more = true;
            break;
        }
        alignas(uint64_t) uint8_t event[KEVENT_MAX_SIZE];
        if (!report(watch, layout, event)) {
            watch->active = false;
            continue;
        }
        if (!copyout(event, events + (size_t)count * layout->size, layout->size)) {
            count = -1;
            more = true;
            break;
        }
        ++count;
        if (watch->flags & EV_ONESHOT) {
            if (watch->client) {
                remove_file_watch(queue, watch);
            } else {
                remove_watch(queue, watch);
            }
            continue;
        }
        // Others come first the next time.
        TAILQ_REMOVE(&queue->watches, watch, link);
        TAILQ_INSERT_TAIL(&queue->watches, watch, link);
        if (watch->flags & EV_CLEAR) {
            watch->active = false;
            watch->pending = 0;
        }
        if (watch->flags & EV_DISPATCH) {
            watch->enabled = false;
        }
        more |= watch->enabled && watch->active;
    }
    if (more) {
        wake(queue);
    }
    os_unfair_lock_unlock(&queues_lock);
    return count;
}

// Turns the events of the kernel into those that the program asked for.
static int accept_events(const kevent_call *call, uint8_t *events, int count, int event_count) {
    const kevent_layout *layout = &layouts[call->type];
    bool woken = false;
    int kept = 0;
    for (int index = 0; index < count; ++index) {
        alignas(uint64_t) uint8_t event[KEVENT_MAX_SIZE];
        if (!copyin(events + (size_t)index * layout->size, event, layout->size)) {
            return -1;
        }
        kevent_head head;
        memcpy(&head, event, KEVENT_HEAD_SIZE);
        uint64_t context;
        memcpy(&context, event + layout->context, sizeof(context));
        if (context == (uintptr_t)&internal && (head.filter == EVFILT_USER || head.filter == EVFILT_MACHPORT)) {
#ifdef DARWIN_WORKER
            if (head.filter == EVFILT_MACHPORT) {
                take_process_events(call->fd);
            }
#endif
            woken = true;
            continue;
        }
        if (!(head.flags & EV_ERROR)) {
            fs_client *client = head.filter == EVFILT_READ && !darwin_fd_public((int)head.ident)
                                    ? fs_client_of_vnode_fd((int)head.ident)
                                    : nullptr;
            if (client) {
                take_file_events(call->fd, client);
                woken = true;
                continue;
            }
#ifdef DARWIN_WORKER
            if (head.filter == EVFILT_READ && !accept_terminal(call, event, &head)) {
                continue;
            }
#endif
        }
        if (!copyout(event, events + (size_t)kept++ * layout->size, layout->size)) {
            return -1;
        }
    }
    return woken ? collect(call, events, kept, event_count) : kept;
}

static int wait_events(const kevent_call *call, const uint8_t *changes, int change_count, uint8_t *events,
                       int event_count, const struct timespec *timeout) {
    if (!darwin_fd_visible(call->fd)) {
        return -1;
    }
    const kevent_layout *layout = &layouts[call->type];
    for (int index = 0; index < change_count; ++index) {
        kevent_head head;
        if (!copyin(changes + (size_t)index * layout->size, &head, KEVENT_HEAD_SIZE)) {
            return -1;
        }
        if (handles(&head)) {
            int reported = apply_changes(call, changes, change_count, events, event_count);
            if (reported || !event_count || (call->flags & KEVENT_FLAG_ERROR_EVENTS)) {
                return reported;
            }
            change_count = 0;
        }
    }
    wait_limit limit = limit_after(timeout);
    struct timespec storage;
    for (;;) {
        int count = wait_native(call, change_count ? changes : nullptr, change_count, events, event_count, timeout);
        if (count > 0) {
            count = accept_events(call, events, count, event_count);
            if (!count) {
                change_count = 0;
                timeout = limit_remaining(&limit, &storage);
                continue;
            }
        }
        return count;
    }
}

int shim_kevent(int fd, const struct kevent *changes, int change_count, struct kevent *events, int event_count,
                const struct timespec *timeout) {
    struct timespec interval;
    if (timeout && !copyin(timeout, &interval, sizeof(interval))) {
        return -1;
    }
    kevent_call call = {.fd = fd, .type = KEVENT_LEGACY};
    return wait_events(&call, (const uint8_t *)changes, change_count, (uint8_t *)events, event_count,
                       timeout ? &interval : nullptr);
}
DARWIN_CALL(kevent)

static int shim_kevent64(int fd, const struct kevent64_s *changes, int change_count, struct kevent64_s *events,
                         int event_count, unsigned flags, const struct timespec *timeout) {
    struct timespec interval;
    if (timeout && !copyin(timeout, &interval, sizeof(interval))) {
        return -1;
    }
    kevent_call call = {.fd = fd, .type = KEVENT_64, .flags = flags};
    return wait_events(&call, (const uint8_t *)changes, change_count, (uint8_t *)events, event_count,
                       timeout ? &interval : nullptr);
}
DARWIN_CALL(kevent64)

static int shim_kevent_qos(int fd, const void *changes, int change_count, void *events, int event_count, void *data_out,
                           size_t *data_available, unsigned flags) {
    kevent_call call = {
        .fd = fd, .type = KEVENT_QOS, .flags = flags, .data_out = data_out, .data_available = data_available};
    return wait_events(&call, changes, change_count, events, event_count, nullptr);
}
DARWIN_CALL(kevent_qos)
