#include "darwin_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

enum : int {
    // How often a kevent wait re-evaluates descriptors whose EV_CLEAR event was delivered while they stay ready.
    CLEARED_RECHECK_MS = 20,
};

// MARK: - Mach ports

typedef struct port_message {
    struct port_message *next;
    // The header and body as sent.
    mach_msg_size_t size;
    alignas(mach_msg_header_t) char bytes[];
} port_message;

// A receive right of a task. Its messages come from the threads of the same process and carry no rights.
struct darwin_port {
    mach_port_name_t name;
    mach_port_msgcount_t limit;
    mach_port_msgcount_t count;
    port_message *head;
    port_message **tail;
    darwin_port *next;
};

// Called with the sync lock of `process` held.
static darwin_port *port_find_locked(darwin_process *process, mach_port_name_t name) {
    darwin_port *port = process->ports;
    while (port != nullptr && port->name != name) {
        port = port->next;
    }
    return port;
}

static bool port_pending(darwin_process *process, mach_port_name_t name) {
    pthread_mutex_lock(&process->sync_lock);
    darwin_port *port = port_find_locked(process, name);
    bool pending = port != nullptr && port->count > 0;
    pthread_mutex_unlock(&process->sync_lock);
    return pending;
}

// Receives the next message of the port watched by an EVFILT_MACHPORT event into the buffer that ext[0] and ext[1]
// describe, as kevent does for MACH_RCV_MSG.
static void port_receive_event(darwin_process *process, struct kevent64_s *event) {
    mach_msg_option_t options = (mach_msg_option_t)event->fflags;
    pthread_mutex_lock(&process->sync_lock);
    darwin_port *port = port_find_locked(process, (mach_port_name_t)event->ident);
    port_message *message = port == nullptr ? nullptr : port->head;
    if (message == nullptr) {
        pthread_mutex_unlock(&process->sync_lock);
        event->fflags = MACH_RCV_INVALID_NAME;
        return;
    }
    mach_msg_size_t size = message->size + (mach_msg_size_t)sizeof(mach_msg_trailer_t);
    event->data = 0;
    if (event->ext[1] < size) {
        event->fflags = MACH_RCV_TOO_LARGE;
        event->data = size;
        if ((options & MACH_RCV_LARGE) != 0) {
            pthread_mutex_unlock(&process->sync_lock);
            return;
        }
    } else {
        char *buffer = (char *)(uintptr_t)event->ext[0];
        memcpy(buffer, message->bytes, message->size);
        mach_msg_header_t *header = (mach_msg_header_t *)buffer;
        header->msgh_bits = MACH_MSGH_BITS(0, MACH_MSG_TYPE_PORT_SEND);
        header->msgh_remote_port = MACH_PORT_NULL;
        header->msgh_local_port = port->name;
        mach_msg_trailer_t trailer = {.msgh_trailer_type = MACH_MSG_TRAILER_FORMAT_0,
                                      .msgh_trailer_size = sizeof(trailer)};
        memcpy(buffer + message->size, &trailer, sizeof(trailer));
        event->fflags = MACH_MSG_SUCCESS;
        event->ext[1] = size;
    }
    port->head = message->next;
    if (port->head == nullptr) {
        port->tail = &port->head;
    }
    port->count--;
    pthread_mutex_unlock(&process->sync_lock);
    free(message);
}

// MARK: - kqueue

typedef struct knote {
    // ident, filter, the flags reported back, the requested fflags and data, udata and ext.
    struct kevent64_s request;
    bool enabled;
    // EVFILT_READ, EVFILT_WRITE and EVFILT_VNODE: the file that descriptor `ident` referred to. Not retained; closing
    // the descriptor removes the note.
    darwin_file *file;
    // EVFILT_VNODE: a host kqueue watching the host descriptor of `file`.
    darwin_file *vnode;
    // Pending activation of EVFILT_PROC and EVFILT_USER, the EVFILT_SIGNAL count, and the EVFILT_VNODE fflags.
    bool active;
    uint32_t fflags;
    int64_t data;
    // EVFILT_TIMER, in CLOCK_MONOTONIC nanoseconds; `period` is 0 for a timer that fires once.
    uint64_t deadline;
    uint64_t period;
    // EV_CLEAR on a descriptor: the data delivered last while the descriptor stayed ready.
    bool cleared;
    int64_t cleared_data;
    struct knote *next;
} knote;

typedef struct darwin_kqueue {
    pthread_mutex_t lock;
    darwin_waitqueue queue;
    // The process whose descriptors the notes refer to and whose signals they count.
    darwin_process *owner;
    knote *notes;
    // Bumped whenever the notes change, so that a waiting kevent rebuilds its wait set.
    uint64_t generation;
    struct darwin_kqueue *next;
} darwin_kqueue;

// Every kqueue, for the hooks that run on descriptor close, signal posting and process exit.
static pthread_mutex_t registry_lock = PTHREAD_MUTEX_INITIALIZER;
static darwin_kqueue *registry;

typedef struct {
    bool ready;
    int64_t data;
    uint32_t fflags;
    uint16_t flags;
} knote_state;

static bool filter_uses_fd(int16_t filter) {
    return filter == EVFILT_READ || filter == EVFILT_WRITE || filter == EVFILT_VNODE;
}

static void kqueue_changed_locked(darwin_kqueue *kq) {
    kq->generation++;
    darwin_waitqueue_wake(&kq->queue);
}

static void knote_unlink_locked(darwin_kqueue *kq, knote *note) {
    for (knote **link = &kq->notes; *link != nullptr; link = &(*link)->next) {
        if (*link == note) {
            *link = note->next;
            if (note->vnode != nullptr) {
                darwin_file_release(note->vnode);
            }
            free(note);
            return;
        }
    }
}

static knote_state fd_peek(darwin_kqueue *kq, knote *note) {
    knote_state state = {};
    darwin_file *file = darwin_fd_borrow(kq->owner, (int)note->request.ident);
    if (file == nullptr) {
        return state;
    }
    if (file != note->file) {
        darwin_file_put(file);
        return state;
    }
    bool reading = note->request.filter == EVFILT_READ;
    short events = reading ? POLLIN : POLLOUT;
    if (file->fd >= 0 && !file->stream) {
        struct stat info;
        if (reading && fstat(file->fd, &info) == 0) {
            off_t offset = lseek(file->fd, 0, SEEK_CUR);
            state.data = offset < 0 ? 0 : info.st_size - offset;
            state.ready = state.data > 0;
        } else {
            state.ready = !reading;
        }
        darwin_file_put(file);
        return state;
    }
    short revents;
    if (file->fd >= 0) {
        struct pollfd descriptor = {.fd = file->fd, .events = events};
        revents = poll(&descriptor, 1, 0) > 0 ? descriptor.revents : 0;
    } else {
        revents = file->ops->poll == nullptr ? events : file->ops->poll(file, events);
    }
    state.ready = (revents & (events | POLLHUP | POLLERR)) != 0;
    if ((revents & POLLHUP) != 0) {
        state.flags |= EV_EOF;
    }
    if (state.ready && reading) {
        int available = 0;
        if (file->fd >= 0) {
            (void)ioctl(file->fd, FIONREAD, &available);
        } else if (file->ops->ioctl != nullptr) {
            (void)file->ops->ioctl(file, FIONREAD, &available);
        }
        state.data = available;
    } else if (state.ready) {
        int buffer = 0, queued = 0;
        socklen_t length = sizeof(int);
        if (file->fd >= 0 && getsockopt(file->fd, SOL_SOCKET, SO_SNDBUF, &buffer, &length) == 0 &&
            getsockopt(file->fd, SOL_SOCKET, SO_NWRITE, &queued, &length) == 0) {
            state.data = buffer > queued ? buffer - queued : 0;
        } else {
            state.data = (state.flags & EV_EOF) != 0 ? 0 : 16384;
        }
    }
    if (state.ready && (note->request.fflags & NOTE_LOWAT) != 0 && (state.flags & EV_EOF) == 0 &&
        state.data < note->request.data) {
        state.ready = false;
    }
    darwin_file_put(file);
    if (!state.ready) {
        note->cleared = false;
    } else if (note->cleared && state.data == note->cleared_data) {
        state.ready = false;
    }
    return state;
}

// Readiness of a note without consuming it. Called with the kqueue lock held.
static knote_state knote_peek(darwin_kqueue *kq, knote *note, uint64_t now) {
    knote_state state = {};
    switch (note->request.filter) {
    case EVFILT_READ:
    case EVFILT_WRITE:
        return fd_peek(kq, note);
    case EVFILT_PROC:
        state.ready = note->active;
        state.data = note->data;
        state.fflags = note->fflags;
        state.flags = EV_EOF | EV_ONESHOT;
        return state;
    case EVFILT_SIGNAL:
        state.ready = note->data > 0;
        state.data = note->data;
        return state;
    case EVFILT_TIMER:
        state.ready = note->deadline != 0 && now >= note->deadline;
        state.data = note->period == 0 ? 1 : 1 + (int64_t)((now - note->deadline) / note->period);
        return state;
    case EVFILT_USER:
        state.ready = note->active;
        state.fflags = note->fflags;
        return state;
    case EVFILT_MACHPORT:
        state.ready = port_pending(kq->owner, (mach_port_name_t)note->request.ident);
        state.data = (int64_t)note->request.ident;
        return state;
    case EVFILT_VNODE: {
        struct kevent64_s event;
        const struct timespec immediately = {};
        while (kevent64(note->vnode->fd, nullptr, 0, &event, 1, 0, &immediately) > 0) {
            note->fflags |= event.fflags;
        }
        state.ready = note->fflags != 0;
        state.fflags = note->fflags;
        return state;
    }
    default:
        return state;
    }
}

// Whether a note that no descriptor wait covers is ready. Called with the kqueue lock held.
static bool kqueue_virtual_ready_locked(darwin_kqueue *kq, uint64_t now) {
    for (knote *note = kq->notes; note != nullptr; note = note->next) {
        if (note->enabled && !filter_uses_fd(note->request.filter) && knote_peek(kq, note, now).ready) {
            return true;
        }
    }
    return false;
}

static uint64_t timer_ns(int64_t value, uint32_t fflags) {
    if ((fflags & NOTE_SECONDS) != 0) {
        return (uint64_t)value * 1000000000;
    }
    if ((fflags & NOTE_USECONDS) != 0) {
        return (uint64_t)value * 1000;
    }
    if ((fflags & NOTE_NSECONDS) != 0) {
        return (uint64_t)value;
    }
    if ((fflags & NOTE_MACHTIME) != 0) {
        mach_timebase_info_data_t timebase;
        mach_timebase_info(&timebase);
        return (uint64_t)value * timebase.numer / timebase.denom;
    }
    return (uint64_t)value * 1000000;
}

static int timer_arm(knote *note) {
    if (note->request.data < 0) {
        return EINVAL;
    }
    uint64_t now = darwin_monotonic_ns();
    uint64_t value = timer_ns(note->request.data, note->request.fflags);
    if ((note->request.fflags & NOTE_ABSOLUTE) != 0) {
        struct timeval wall;
        gettimeofday(&wall, nullptr);
        uint64_t wall_ns = (uint64_t)wall.tv_sec * 1000000000 + (uint64_t)wall.tv_usec * 1000;
        note->deadline = value > wall_ns ? now + (value - wall_ns) : now;
        note->period = 0;
    } else {
        note->deadline = now + value;
        note->period = (note->request.flags & EV_ONESHOT) != 0 ? 0 : value;
    }
    if (note->deadline == 0) {
        note->deadline = 1;
    }
    return 0;
}

static void user_apply(knote *note, uint32_t fflags) {
    uint32_t value = fflags & NOTE_FFLAGSMASK;
    switch (fflags & NOTE_FFCTRLMASK) {
    case NOTE_FFAND:
        note->fflags &= value;
        break;
    case NOTE_FFOR:
        note->fflags |= value;
        break;
    case NOTE_FFCOPY:
        note->fflags = value;
        break;
    default:
        break;
    }
    if ((fflags & NOTE_TRIGGER) != 0) {
        note->active = true;
    }
}

static int vnode_watch(knote *note) {
    struct kevent64_s watch = {
        .ident = (uint64_t)note->file->fd,
        .filter = EVFILT_VNODE,
        .flags = EV_ADD | EV_CLEAR,
        .fflags = note->request.fflags,
    };
    return kevent64(note->vnode->fd, &watch, 1, nullptr, 0, 0, nullptr) == 0 ? 0 : errno;
}

static knote *knote_find_locked(darwin_kqueue *kq, uint64_t ident, int16_t filter) {
    for (knote *note = kq->notes; note != nullptr; note = note->next) {
        if (note->request.ident == ident && note->request.filter == filter) {
            return note;
        }
    }
    return nullptr;
}

static int kqueue_add_locked(darwin_kqueue *kq, const struct kevent64_s *change, darwin_process *watched) {
    knote *note = calloc(1, sizeof(*note));
    note->request = *change;
    note->request.flags = (change->flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH | EV_UDATA_SPECIFIC)) | EV_ADD;
    note->enabled = (change->flags & EV_DISABLE) == 0;
    switch (change->filter) {
    case EVFILT_READ:
    case EVFILT_WRITE: {
        darwin_file *file = darwin_fd_borrow(kq->owner, (int)change->ident);
        if (file == nullptr || change->ident > INT_MAX) {
            if (file != nullptr) {
                darwin_file_put(file);
            }
            free(note);
            return EBADF;
        }
        note->file = file;
        darwin_file_put(file);
        break;
    }
    case EVFILT_VNODE: {
        darwin_file *file = darwin_fd_borrow(kq->owner, (int)change->ident);
        if (file == nullptr || change->ident > INT_MAX || file->fd < 0) {
            if (file != nullptr) {
                darwin_file_put(file);
            }
            free(note);
            return file == nullptr || change->ident > INT_MAX ? EBADF : EINVAL;
        }
        note->file = file;
        darwin_file_put(file);
        int host = kqueue();
        if (host < 0) {
            int error = errno;
            free(note);
            return error;
        }
        note->vnode = darwin_file_create(host, O_RDONLY, nullptr);
        int error = vnode_watch(note);
        if (error != 0) {
            darwin_file_release(note->vnode);
            free(note);
            return error;
        }
        break;
    }
    case EVFILT_PROC:
        if (watched == nullptr) {
            free(note);
            return ESRCH;
        }
        note->request.flags |= EV_CLEAR;
        break;
    case EVFILT_SIGNAL:
        if (change->ident == 0 || change->ident >= NSIG) {
            free(note);
            return EINVAL;
        }
        note->request.flags |= EV_CLEAR;
        break;
    case EVFILT_TIMER: {
        note->request.flags |= EV_CLEAR;
        int error = timer_arm(note);
        if (error != 0) {
            free(note);
            return error;
        }
        break;
    }
    case EVFILT_USER:
        note->fflags = 0;
        user_apply(note, change->fflags);
        break;
    case EVFILT_MACHPORT: {
        pthread_mutex_lock(&kq->owner->sync_lock);
        bool found = port_find_locked(kq->owner, (mach_port_name_t)change->ident) != nullptr;
        pthread_mutex_unlock(&kq->owner->sync_lock);
        if (!found) {
            free(note);
            return EINVAL;
        }
        break;
    }
    default:
        free(note);
        return EINVAL;
    }
    note->next = kq->notes;
    kq->notes = note;
    return 0;
}

static int kqueue_modify_locked(darwin_kqueue *kq, knote *note, const struct kevent64_s *change) {
    uint16_t flags = change->flags;
    if ((flags & EV_DELETE) != 0) {
        knote_unlink_locked(kq, note);
        return 0;
    }
    if ((flags & EV_ADD) != 0) {
        note->request.udata = change->udata;
        note->request.ext[0] = change->ext[0];
        note->request.ext[1] = change->ext[1];
        if (note->request.filter != EVFILT_USER) {
            note->request.fflags = change->fflags;
            note->request.data = change->data;
        }
        if (note->request.filter == EVFILT_TIMER) {
            int error = timer_arm(note);
            if (error != 0) {
                return error;
            }
        }
        if (note->request.filter == EVFILT_VNODE) {
            int error = vnode_watch(note);
            if (error != 0) {
                return error;
            }
        }
        note->enabled = true;
    }
    if (note->request.filter == EVFILT_USER) {
        user_apply(note, change->fflags);
    }
    if ((flags & EV_ENABLE) != 0) {
        note->enabled = true;
    }
    if ((flags & EV_DISABLE) != 0) {
        note->enabled = false;
    }
    return 0;
}

static darwin_process *process_any_locked(darwin_container *container, pid_t pid) {
    for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
        if (process->pid == pid && process->state == DARWIN_PROCESS_RUNNING) {
            return process;
        }
    }
    return nullptr;
}

static int kqueue_apply(darwin_kqueue *kq, const struct kevent64_s *change) {
    switch (change->filter) {
    case EVFILT_READ:
    case EVFILT_WRITE:
    case EVFILT_PROC:
    case EVFILT_SIGNAL:
    case EVFILT_TIMER:
    case EVFILT_USER:
    case EVFILT_MACHPORT:
    case EVFILT_VNODE:
        break;
    default:
        return EINVAL;
    }
    darwin_container *container = kq->owner->container;
    bool watching = change->filter == EVFILT_PROC;
    if (watching) {
        pthread_mutex_lock(&container->lock);
    }
    pthread_mutex_lock(&kq->lock);
    knote *note = knote_find_locked(kq, change->ident, change->filter);
    int error = 0;
    if (note != nullptr) {
        error = kqueue_modify_locked(kq, note, change);
    } else if ((change->flags & EV_ADD) != 0) {
        darwin_process *watched = watching ? process_any_locked(container, (pid_t)change->ident) : nullptr;
        error = kqueue_add_locked(kq, change, watched);
    } else {
        error = ENOENT;
    }
    kqueue_changed_locked(kq);
    pthread_mutex_unlock(&kq->lock);
    if (watching) {
        pthread_mutex_unlock(&container->lock);
    }
    return error;
}

// Moves ready events to `events` and applies EV_ONESHOT, EV_DISPATCH and EV_CLEAR. Called with the kqueue lock held.
static int kqueue_collect_locked(darwin_kqueue *kq, struct kevent64_s *events, int capacity) {
    uint64_t now = darwin_monotonic_ns();
    int count = 0;
    for (knote *note = kq->notes, *next; note != nullptr && count < capacity; note = next) {
        next = note->next;
        if (!note->enabled) {
            continue;
        }
        knote_state state = knote_peek(kq, note, now);
        if (!state.ready) {
            continue;
        }
        struct kevent64_s *event = &events[count++];
        *event = note->request;
        event->flags = note->request.flags | (state.flags & EV_EOF);
        event->fflags = state.fflags;
        event->data = state.data;
        if (note->request.filter == EVFILT_MACHPORT && (note->request.fflags & MACH_RCV_MSG) != 0) {
            event->fflags = note->request.fflags;
            port_receive_event(kq->owner, event);
        }
        if ((note->request.flags & EV_ONESHOT) != 0 || (state.flags & EV_ONESHOT) != 0) {
            event->flags |= state.flags & EV_ONESHOT;
            knote_unlink_locked(kq, note);
            continue;
        }
        if ((note->request.flags & EV_DISPATCH) != 0) {
            note->enabled = false;
        }
        switch (note->request.filter) {
        case EVFILT_SIGNAL:
            note->data = 0;
            break;
        case EVFILT_TIMER:
            if (note->period == 0) {
                note->deadline = 0;
            } else {
                note->deadline += (uint64_t)state.data * note->period;
            }
            break;
        case EVFILT_USER:
            if ((note->request.flags & EV_CLEAR) != 0) {
                note->active = false;
                note->fflags = 0;
            }
            break;
        case EVFILT_VNODE:
            if ((note->request.flags & EV_CLEAR) != 0) {
                note->fflags = 0;
            }
            break;
        default:
            if ((note->request.flags & EV_CLEAR) != 0) {
                note->cleared = true;
                note->cleared_data = state.data;
            }
            break;
        }
    }
    return count;
}

static ssize_t kqueue_read(darwin_file *file, void *buffer, size_t size) {
    (void)file;
    (void)buffer;
    (void)size;
    errno = ENXIO;
    return -1;
}

static ssize_t kqueue_write(darwin_file *file, const void *buffer, size_t size) {
    (void)file;
    (void)buffer;
    (void)size;
    errno = ENXIO;
    return -1;
}

static short kqueue_poll(darwin_file *file, short events) {
    darwin_kqueue *kq = file->object;
    uint64_t now = darwin_monotonic_ns();
    bool ready = false;
    pthread_mutex_lock(&kq->lock);
    for (knote *note = kq->notes; note != nullptr && !ready; note = note->next) {
        ready = note->enabled && knote_peek(kq, note, now).ready;
    }
    pthread_mutex_unlock(&kq->lock);
    return ready ? (short)(events & (POLLIN | POLLRDNORM)) : 0;
}

static darwin_waitqueue *kqueue_waitqueue(darwin_file *file) {
    return &((darwin_kqueue *)file->object)->queue;
}

static void kqueue_release(darwin_file *file) {
    darwin_kqueue *kq = file->object;
    pthread_mutex_lock(&registry_lock);
    for (darwin_kqueue **link = &registry; *link != nullptr; link = &(*link)->next) {
        if (*link == kq) {
            *link = kq->next;
            break;
        }
    }
    pthread_mutex_unlock(&registry_lock);
    while (kq->notes != nullptr) {
        knote_unlink_locked(kq, kq->notes);
    }
    pthread_mutex_destroy(&kq->lock);
    pthread_mutex_destroy(&kq->queue.lock);
    free(kq);
}

const darwin_file_ops darwin_kqueue_ops = {
    .read = kqueue_read,
    .write = kqueue_write,
    .poll = kqueue_poll,
    .waitqueue = kqueue_waitqueue,
    .release = kqueue_release,
};

int shim_kqueue(void) {
    darwin_process *process = darwin_process_current();
    darwin_kqueue *kq = calloc(1, sizeof(*kq));
    pthread_mutex_init(&kq->lock, nullptr);
    darwin_waitqueue_init(&kq->queue);
    kq->owner = process;
    pthread_mutex_lock(&registry_lock);
    kq->next = registry;
    registry = kq;
    pthread_mutex_unlock(&registry_lock);
    darwin_file *file = darwin_file_create_object(&darwin_kqueue_ops, kq, O_RDWR, nullptr);
    return darwin_fd_install(process, file, 0, true);
}
DARWIN_SHIM(kqueue)

// MARK: - Hooks

void darwin_kqueues_fd_closed(darwin_process *process, int fd) {
    pthread_mutex_lock(&registry_lock);
    for (darwin_kqueue *kq = registry; kq != nullptr; kq = kq->next) {
        if (kq->owner != process) {
            continue;
        }
        pthread_mutex_lock(&kq->lock);
        bool changed = false;
        for (knote *note = kq->notes, *next; note != nullptr; note = next) {
            next = note->next;
            if (filter_uses_fd(note->request.filter) && note->request.ident == (uint64_t)fd) {
                knote_unlink_locked(kq, note);
                changed = true;
            }
        }
        if (changed) {
            kqueue_changed_locked(kq);
        }
        pthread_mutex_unlock(&kq->lock);
    }
    pthread_mutex_unlock(&registry_lock);
}

void darwin_event_signal_locked(darwin_process *process, int signal) {
    pthread_mutex_lock(&registry_lock);
    for (darwin_kqueue *kq = registry; kq != nullptr; kq = kq->next) {
        if (kq->owner != process) {
            continue;
        }
        pthread_mutex_lock(&kq->lock);
        knote *note = knote_find_locked(kq, (uint64_t)signal, EVFILT_SIGNAL);
        if (note != nullptr) {
            note->data++;
            kqueue_changed_locked(kq);
        }
        pthread_mutex_unlock(&kq->lock);
    }
    pthread_mutex_unlock(&registry_lock);
}

void darwin_event_exit_locked(darwin_process *process) {
    pthread_mutex_lock(&registry_lock);
    for (darwin_kqueue *kq = registry; kq != nullptr; kq = kq->next) {
        pthread_mutex_lock(&kq->lock);
        knote *note = knote_find_locked(kq, (uint64_t)process->pid, EVFILT_PROC);
        if (note != nullptr && (note->request.fflags & NOTE_EXIT) != 0) {
            note->active = true;
            note->fflags = NOTE_EXIT;
            if ((note->request.fflags & NOTE_EXITSTATUS) != 0) {
                note->fflags |= NOTE_EXITSTATUS;
                note->data = process->status & 0xFFFF;
            }
            kqueue_changed_locked(kq);
        }
        pthread_mutex_unlock(&kq->lock);
    }
    pthread_mutex_unlock(&registry_lock);
}

// Wakes the kqueues of `process` that watch the port named `name`.
static void port_notify(darwin_process *process, mach_port_name_t name) {
    pthread_mutex_lock(&registry_lock);
    for (darwin_kqueue *kq = registry; kq != nullptr; kq = kq->next) {
        if (kq->owner != process) {
            continue;
        }
        pthread_mutex_lock(&kq->lock);
        if (knote_find_locked(kq, name, EVFILT_MACHPORT) != nullptr) {
            kqueue_changed_locked(kq);
        }
        pthread_mutex_unlock(&kq->lock);
    }
    pthread_mutex_unlock(&registry_lock);
}

static mach_port_name_t port_create(mach_port_msgcount_t limit) {
    darwin_process *process = darwin_process_current();
    darwin_port *port = calloc(1, sizeof(*port));
    port->limit = limit;
    port->tail = &port->head;
    pthread_mutex_lock(&process->sync_lock);
    port->name = ++process->port_names;
    port->next = process->ports;
    process->ports = port;
    pthread_mutex_unlock(&process->sync_lock);
    return port->name;
}

kern_return_t shim_mach_port_allocate(ipc_space_t task, mach_port_right_t right, mach_port_name_t *name) {
    (void)task;
    if (right != MACH_PORT_RIGHT_RECEIVE) {
        return KERN_INVALID_VALUE;
    }
    *name = port_create(MACH_PORT_QLIMIT_DEFAULT);
    return KERN_SUCCESS;
}
DARWIN_SHIM(mach_port_allocate)

// The rights of the task are the receive rights of the emulated ports, returned in memory the caller deallocates.
kern_return_t shim_mach_port_names(ipc_space_t task, mach_port_name_array_t *names, mach_msg_type_number_t *name_count,
                                   mach_port_type_array_t *types, mach_msg_type_number_t *type_count) {
    (void)task;
    darwin_process *process = darwin_process_current();
    pthread_mutex_lock(&process->sync_lock);
    mach_msg_type_number_t count = 0;
    for (darwin_port *port = process->ports; port != nullptr; port = port->next) {
        count++;
    }
    vm_address_t name_array = 0;
    vm_address_t type_array = 0;
    if (count > 0 &&
        (vm_allocate(mach_task_self(), &name_array, count * sizeof(mach_port_name_t), VM_FLAGS_ANYWHERE) !=
             KERN_SUCCESS ||
         vm_allocate(mach_task_self(), &type_array, count * sizeof(mach_port_type_t), VM_FLAGS_ANYWHERE) !=
             KERN_SUCCESS)) {
        pthread_mutex_unlock(&process->sync_lock);
        if (name_array != 0) {
            vm_deallocate(mach_task_self(), name_array, count * sizeof(mach_port_name_t));
        }
        return KERN_RESOURCE_SHORTAGE;
    }
    mach_msg_type_number_t index = 0;
    for (darwin_port *port = process->ports; port != nullptr; port = port->next, ++index) {
        ((mach_port_name_t *)name_array)[index] = port->name;
        ((mach_port_type_t *)type_array)[index] = MACH_PORT_TYPE_RECEIVE;
    }
    pthread_mutex_unlock(&process->sync_lock);
    *names = (mach_port_name_array_t)name_array;
    *types = (mach_port_type_array_t)type_array;
    *name_count = count;
    *type_count = count;
    return KERN_SUCCESS;
}
DARWIN_SHIM(mach_port_names)

// The send right that MPO_INSERT_SEND_RIGHT asks for needs no record, and the other options only affect rights and
// kernel bookkeeping that the emulated ports do not have.
kern_return_t shim_mach_port_construct(ipc_space_t task, mach_port_options_t *options, mach_port_context_t context,
                                       mach_port_name_t *name) {
    (void)task;
    (void)context;
    mach_port_msgcount_t limit = MACH_PORT_QLIMIT_DEFAULT;
    if ((options->flags & MPO_QLIMIT) != 0) {
        if (options->mpl.mpl_qlimit > MACH_PORT_QLIMIT_MAX) {
            return KERN_INVALID_VALUE;
        }
        limit = options->mpl.mpl_qlimit;
    }
    *name = port_create(limit);
    return KERN_SUCCESS;
}
DARWIN_SHIM(mach_port_construct)

kern_return_t shim_mach_port_insert_right(ipc_space_t task, mach_port_name_t name, mach_port_t right,
                                          mach_msg_type_name_t disposition) {
    (void)task;
    darwin_process *process = darwin_process_current();
    pthread_mutex_lock(&process->sync_lock);
    bool found = port_find_locked(process, name) != nullptr;
    pthread_mutex_unlock(&process->sync_lock);
    if (!found) {
        return KERN_INVALID_NAME;
    }
    return right == name && disposition == MACH_MSG_TYPE_MAKE_SEND ? KERN_SUCCESS : KERN_INVALID_CAPABILITY;
}
DARWIN_SHIM(mach_port_insert_right)

kern_return_t shim_mach_port_set_attributes(ipc_space_t task, mach_port_name_t name, mach_port_flavor_t flavor,
                                            mach_port_info_t info, mach_msg_type_number_t count) {
    (void)task;
    if (flavor != MACH_PORT_LIMITS_INFO || count < MACH_PORT_LIMITS_INFO_COUNT) {
        return KERN_INVALID_ARGUMENT;
    }
    mach_port_msgcount_t limit = ((mach_port_limits_t *)info)->mpl_qlimit;
    if (limit > MACH_PORT_QLIMIT_MAX) {
        return KERN_INVALID_VALUE;
    }
    darwin_process *process = darwin_process_current();
    pthread_mutex_lock(&process->sync_lock);
    darwin_port *port = port_find_locked(process, name);
    if (port != nullptr) {
        port->limit = limit;
    }
    pthread_mutex_unlock(&process->sync_lock);
    return port != nullptr ? KERN_SUCCESS : KERN_INVALID_NAME;
}
DARWIN_SHIM(mach_port_set_attributes)

// Sends a message without rights to a port of the process. Sending never blocks: a full queue fails the send with
// MACH_SEND_TIMED_OUT. Messages are received only through EVFILT_MACHPORT.
mach_msg_return_t shim_mach_msg(mach_msg_header_t *message, mach_msg_option_t option, mach_msg_size_t send_size,
                                mach_msg_size_t receive_size, mach_port_name_t receive_name,
                                mach_msg_timeout_t timeout, mach_port_name_t notify) {
    (void)receive_size;
    (void)receive_name;
    (void)timeout;
    (void)notify;
    if ((option & MACH_RCV_MSG) != 0) {
        return MACH_RCV_INVALID_NAME;
    }
    if ((option & MACH_SEND_MSG) == 0) {
        return MACH_MSG_SUCCESS;
    }
    mach_msg_type_name_t disposition = MACH_MSGH_BITS_REMOTE(message->msgh_bits);
    if (send_size < sizeof(*message) || (message->msgh_bits & MACH_MSGH_BITS_COMPLEX) != 0 ||
        message->msgh_local_port != MACH_PORT_NULL ||
        (disposition != MACH_MSG_TYPE_COPY_SEND && disposition != MACH_MSG_TYPE_MAKE_SEND)) {
        return MACH_SEND_INVALID_HEADER;
    }
    darwin_process *process = darwin_process_current();
    mach_port_name_t name = message->msgh_remote_port;
    pthread_mutex_lock(&process->sync_lock);
    darwin_port *port = port_find_locked(process, name);
    if (port == nullptr) {
        pthread_mutex_unlock(&process->sync_lock);
        return MACH_SEND_INVALID_DEST;
    }
    if (port->count >= port->limit) {
        pthread_mutex_unlock(&process->sync_lock);
        return MACH_SEND_TIMED_OUT;
    }
    port_message *queued = malloc(sizeof(*queued) + send_size);
    queued->next = nullptr;
    queued->size = send_size;
    memcpy(queued->bytes, message, send_size);
    ((mach_msg_header_t *)queued->bytes)->msgh_size = send_size;
    *port->tail = queued;
    port->tail = &queued->next;
    port->count++;
    pthread_mutex_unlock(&process->sync_lock);
    port_notify(process, name);
    return MACH_MSG_SUCCESS;
}
DARWIN_SHIM(mach_msg)

void darwin_ports_free(darwin_process *process) {
    while (process->ports != nullptr) {
        darwin_port *port = process->ports;
        process->ports = port->next;
        while (port->head != nullptr) {
            port_message *message = port->head;
            port->head = message->next;
            free(message);
        }
        free(port);
    }
}

// MARK: - kevent

// The object a kevent wait polls besides the descriptors: ready once the notes changed or a note that no descriptor
// covers fired.
typedef struct {
    darwin_kqueue *kq;
    uint64_t generation;
} kqueue_watch;

static short watch_poll(darwin_file *file, short events) {
    kqueue_watch *watch = file->object;
    darwin_kqueue *kq = watch->kq;
    pthread_mutex_lock(&kq->lock);
    bool ready = kq->generation != watch->generation || kqueue_virtual_ready_locked(kq, darwin_monotonic_ns());
    pthread_mutex_unlock(&kq->lock);
    return ready ? events : 0;
}

static darwin_waitqueue *watch_waitqueue(darwin_file *file) {
    return &((kqueue_watch *)file->object)->kq->queue;
}

static void watch_release(darwin_file *file) {
    free(file->object);
}

static const darwin_file_ops watch_ops = {
    .poll = watch_poll,
    .waitqueue = watch_waitqueue,
    .release = watch_release,
};

// Builds the wait set for the current notes: the watch first, then every descriptor note that may become ready.
// Returns the number of entries and the milliseconds until the next timer or cleared re-check, or -1. Called with the
// kqueue lock held.
static size_t kqueue_wait_set_locked(darwin_kqueue *kq, darwin_poll_entry **entries_out, int *timeout_ms) {
    size_t capacity = 1;
    for (knote *note = kq->notes; note != nullptr; note = note->next) {
        capacity++;
    }
    darwin_poll_entry *entries = darwin_call_alloc(capacity * sizeof(*entries));
    size_t count = 1;
    uint64_t now = darwin_monotonic_ns();
    uint64_t next = 0;
    for (knote *note = kq->notes; note != nullptr; note = note->next) {
        if (!note->enabled) {
            continue;
        }
        if (note->request.filter == EVFILT_TIMER && note->deadline != 0 && (next == 0 || note->deadline < next)) {
            next = note->deadline;
        }
        if (note->request.filter == EVFILT_VNODE) {
            darwin_file *vnode = darwin_file_retain(note->vnode);
            darwin_file_hold(vnode);
            entries[count++] = (darwin_poll_entry){.file = vnode, .events = POLLIN};
            continue;
        }
        if (!filter_uses_fd(note->request.filter)) {
            continue;
        }
        if (note->cleared) {
            uint64_t recheck = now + (uint64_t)CLEARED_RECHECK_MS * 1000000;
            if (next == 0 || recheck < next) {
                next = recheck;
            }
            continue;
        }
        darwin_file *file = darwin_fd_borrow(kq->owner, (int)note->request.ident);
        if (file == nullptr) {
            continue;
        }
        if (file != note->file) {
            darwin_file_put(file);
            continue;
        }
        entries[count++] = (darwin_poll_entry){
            .file = file,
            .events = note->request.filter == EVFILT_READ ? POLLIN : POLLOUT,
        };
    }
    *timeout_ms = next == 0 ? -1 : next <= now ? 0 : (int)((next - now + 999999) / 1000000);
    *entries_out = entries;
    return count;
}

static int kevent_common(int fd, const struct kevent64_s *changes, int change_count, struct kevent64_s *events,
                         int event_count, unsigned int flags, const struct timespec *timeout) {
    if (change_count < 0 || event_count < 0) {
        errno = EINVAL;
        return -1;
    }
    darwin_file *file = darwin_fd_borrow(darwin_process_current(), fd);
    if (file == nullptr) {
        return -1;
    }
    if (file->ops != &darwin_kqueue_ops) {
        darwin_file_put(file);
        errno = EBADF;
        return -1;
    }
    darwin_kqueue *kq = file->object;
    int count = 0;
    for (int index = 0; index < change_count; ++index) {
        struct kevent64_s change = changes[index];
        int error = kqueue_apply(kq, &change);
        if (error == 0 && (change.flags & EV_RECEIPT) == 0) {
            continue;
        }
        if (count < event_count) {
            change.flags = EV_ERROR | (change.flags & ~EV_ERROR);
            change.data = error;
            events[count++] = change;
        } else if (error != 0) {
            darwin_file_put(file);
            errno = error;
            return -1;
        }
    }
    if ((flags & KEVENT_FLAG_ERROR_EVENTS) != 0 || count > 0) {
        darwin_file_put(file);
        return count;
    }
    int64_t timeout_ns = -1;
    if ((flags & KEVENT_FLAG_IMMEDIATE) != 0) {
        timeout_ns = 0;
    } else if (timeout != nullptr) {
        if (timeout->tv_sec < 0 || timeout->tv_nsec < 0 || timeout->tv_nsec >= 1000000000) {
            darwin_file_put(file);
            errno = EINVAL;
            return -1;
        }
        timeout_ns = timeout->tv_sec > INT32_MAX ? INT64_MAX
                                                  : (int64_t)timeout->tv_sec * 1000000000 + timeout->tv_nsec;
    }
    uint64_t deadline = timeout_ns > 0 ? darwin_monotonic_ns() + (uint64_t)timeout_ns : 0;
    kqueue_watch *watch = malloc(sizeof(*watch));
    watch->kq = kq;
    darwin_file *watch_file = darwin_file_create_object(&watch_ops, watch, O_RDONLY, nullptr);
    darwin_file_hold(watch_file);
    int result = 0;
    for (;;) {
        pthread_mutex_lock(&kq->lock);
        count += kqueue_collect_locked(kq, events + count, event_count - count);
        uint64_t now = darwin_monotonic_ns();
        if (count > 0 || event_count == 0 || timeout_ns == 0 || (deadline != 0 && now >= deadline)) {
            pthread_mutex_unlock(&kq->lock);
            result = count;
            break;
        }
        watch->generation = kq->generation;
        darwin_poll_entry *entries;
        int wait_ms;
        size_t entry_count = kqueue_wait_set_locked(kq, &entries, &wait_ms);
        pthread_mutex_unlock(&kq->lock);
        if (deadline != 0) {
            uint64_t left = (deadline - now + 999999) / 1000000;
            int capped = left > INT32_MAX ? INT32_MAX : (int)left;
            wait_ms = wait_ms < 0 || capped < wait_ms ? capped : wait_ms;
        }
        entries[0] = (darwin_poll_entry){.file = watch_file, .events = POLLIN};
        int ready = darwin_files_poll(entries, entry_count, wait_ms);
        for (size_t index = 1; index < entry_count; ++index) {
            darwin_file_put(entries[index].file);
        }
        darwin_call_free(entries);
        if (ready < 0 && darwin_signals_settle(false)) {
            errno = EINTR;
            result = -1;
            break;
        }
    }
    darwin_file_put(watch_file);
    darwin_file_put(file);
    return result;
}

int shim_kevent64(int fd, const struct kevent64_s *changes, int change_count, struct kevent64_s *events,
                  int event_count, unsigned int flags, const struct timespec *timeout) {
    int result = kevent_common(fd, changes, change_count, events, event_count, flags, timeout);
    darwin_call_restarts(0);
    return result;
}
DARWIN_SHIM(kevent64)

int shim_kevent(int fd, const struct kevent *changes, int change_count, struct kevent *events, int event_count,
                const struct timespec *timeout) {
    if (change_count < 0 || event_count < 0) {
        errno = EINVAL;
        return -1;
    }
    struct kevent64_s *wide_changes = darwin_call_alloc(((size_t)change_count + 1) * sizeof(*wide_changes));
    struct kevent64_s *wide_events = darwin_call_alloc(((size_t)event_count + 1) * sizeof(*wide_events));
    for (int index = 0; index < change_count; ++index) {
        const struct kevent *change = &changes[index];
        wide_changes[index] = (struct kevent64_s){
            .ident = change->ident,
            .filter = change->filter,
            .flags = change->flags,
            .fflags = change->fflags,
            .data = change->data,
            .udata = (uint64_t)(uintptr_t)change->udata,
        };
    }
    int result = kevent_common(fd, wide_changes, change_count, wide_events, event_count, 0, timeout);
    for (int index = 0; index < result; ++index) {
        const struct kevent64_s *event = &wide_events[index];
        events[index] = (struct kevent){
            .ident = (uintptr_t)event->ident,
            .filter = event->filter,
            .flags = event->flags,
            .fflags = event->fflags,
            .data = (intptr_t)event->data,
            .udata = (void *)(uintptr_t)event->udata,
        };
    }
    int error = errno;
    darwin_call_free(wide_changes);
    darwin_call_free(wide_events);
    darwin_call_restarts(0);
    errno = error;
    return result;
}
DARWIN_SHIM(kevent)

// MARK: - select

int shim___darwin_check_fd_set_overflow(int fd, const void *set, int unlimited) {
    (void)set;
    return fd >= 0 && (unlimited != 0 || fd < FD_SETSIZE);
}
DARWIN_SHIM(__darwin_check_fd_set_overflow)

static int select_common(int count, fd_set *readable, fd_set *writable, fd_set *exceptional, int timeout_ms) {
    if (count < 0) {
        errno = EINVAL;
        return -1;
    }
    if (count > DARWIN_MAX_FDS) {
        count = DARWIN_MAX_FDS;
    }
    fd_set *sets[3] = {readable, writable, exceptional};
    static const short set_events[3] = {POLLIN, POLLOUT, POLLPRI};
    darwin_process *process = darwin_process_current();
    darwin_poll_entry *entries = darwin_call_alloc(((size_t)count + 1) * sizeof(*entries));
    int *fds = darwin_call_alloc(((size_t)count + 1) * sizeof(int));
    size_t used = 0;
    int error = 0;
    for (int fd = 0; fd < count && error == 0; ++fd) {
        short events = 0;
        for (int set = 0; set < 3; ++set) {
            if (sets[set] != nullptr && FD_ISSET(fd, sets[set])) {
                events |= set_events[set];
            }
        }
        if (events == 0) {
            continue;
        }
        darwin_file *file = darwin_fd_borrow(process, fd);
        if (file == nullptr) {
            error = EBADF;
            break;
        }
        fds[used] = fd;
        entries[used++] = (darwin_poll_entry){.file = file, .events = events};
    }
    int ready = error != 0 ? -1 : darwin_files_poll(entries, used, timeout_ms);
    if (ready >= 0) {
        for (int set = 0; set < 3; ++set) {
            if (sets[set] != nullptr) {
                for (int fd = 0; fd < count; ++fd) {
                    FD_CLR(fd, sets[set]);
                }
            }
        }
        ready = 0;
        for (size_t index = 0; index < used; ++index) {
            short revents = entries[index].revents;
            short events = entries[index].events;
            bool marks[3] = {
                (events & POLLIN) != 0 && (revents & (POLLIN | POLLHUP | POLLERR)) != 0,
                (events & POLLOUT) != 0 && (revents & (POLLOUT | POLLHUP | POLLERR)) != 0,
                (events & POLLPRI) != 0 && (revents & POLLPRI) != 0,
            };
            for (int set = 0; set < 3; ++set) {
                if (marks[set]) {
                    FD_SET(fds[index], sets[set]);
                    ready++;
                }
            }
        }
    }
    for (size_t index = 0; index < used; ++index) {
        darwin_file_put(entries[index].file);
    }
    darwin_call_free(entries);
    darwin_call_free(fds);
    if (error != 0) {
        errno = error;
        return -1;
    }
    if (ready < 0) {
        darwin_signals_deliver();
        errno = EINTR;
    }
    return ready;
}

static int timeout_ms_of(int64_t seconds, int64_t nanoseconds) {
    if (seconds < 0 || nanoseconds < 0 || nanoseconds >= 1000000000) {
        return -2;
    }
    if (seconds > INT32_MAX / 1000 - 1) {
        return INT32_MAX;
    }
    return (int)(seconds * 1000 + (nanoseconds + 999999) / 1000000);
}

int shim_select(int count, fd_set *readable, fd_set *writable, fd_set *exceptional, struct timeval *timeout) {
    int timeout_ms = timeout == nullptr ? -1 : timeout_ms_of(timeout->tv_sec, (int64_t)timeout->tv_usec * 1000);
    if (timeout_ms == -2) {
        errno = EINVAL;
        return -1;
    }
    return select_common(count, readable, writable, exceptional, timeout_ms);
}
DARWIN_SHIM(select)

int shim_pselect(int count, fd_set *readable, fd_set *writable, fd_set *exceptional, const struct timespec *timeout,
                 const sigset_t *mask) {
    int timeout_ms = timeout == nullptr ? -1 : timeout_ms_of(timeout->tv_sec, timeout->tv_nsec);
    if (timeout_ms == -2) {
        errno = EINVAL;
        return -1;
    }
    if (mask == nullptr) {
        return select_common(count, readable, writable, exceptional, timeout_ms);
    }
    darwin_thread *thread = darwin_thread_current();
    thread->suspend_mask = thread->mask;
    thread->restore_suspend_mask = true;
    thread->mask = *mask;
    int result = select_common(count, readable, writable, exceptional, timeout_ms);
    if (thread->restore_suspend_mask) {
        thread->restore_suspend_mask = false;
        thread->mask = thread->suspend_mask;
        if (darwin_signals_deliverable(thread) != 0) {
            int error = errno;
            darwin_signals_deliver();
            errno = error;
        }
    }
    return result;
}
DARWIN_SHIM(pselect)
