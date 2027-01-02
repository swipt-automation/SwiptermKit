#include "broker/state.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/ttydefaults.h>
#include <unistd.h>

enum {
    OUTPUT_LIMIT = 65536,
    SOCKET_BUFFER = 32768,
    PTY_EVENT_READ_LIMIT = 16384,
};

#define store(field, value) atomic_store_explicit(&(field), (value), memory_order_release)

static size_t hash_endpoint_stat(uint64_t device, uint64_t inode) {
    return broker_hash_u64((device * 0x9e3779b97f4a7c15ULL) ^ inode);
}

static void endpoint_stat_grow(darwin_broker *broker) {
    size_t capacity = broker->endpoints_by_stat_capacity ? broker->endpoints_by_stat_capacity * 2 : 32;
    endpoint **entries = calloc(capacity, sizeof(*entries));
    size_t mask = capacity - 1;
    for (size_t index = 0; index < broker->endpoints_by_stat_capacity; ++index) {
        endpoint *item = broker->endpoints_by_stat[index];
        if (!item) {
            continue;
        }
        size_t slot = hash_endpoint_stat(item->device, item->inode) & mask;
        while (entries[slot]) {
            slot = (slot + 1) & mask;
        }
        entries[slot] = item;
    }
    free(broker->endpoints_by_stat);
    broker->endpoints_by_stat = entries;
    broker->endpoints_by_stat_capacity = capacity;
}

static void endpoint_stat_put(darwin_broker *broker, endpoint *item) {
    if ((broker->endpoints_by_stat_count + 1) * 2 > broker->endpoints_by_stat_capacity) {
        endpoint_stat_grow(broker);
    }
    size_t mask = broker->endpoints_by_stat_capacity - 1;
    size_t slot = hash_endpoint_stat(item->device, item->inode) & mask;
    while (broker->endpoints_by_stat[slot]) {
        slot = (slot + 1) & mask;
    }
    broker->endpoints_by_stat[slot] = item;
    ++broker->endpoints_by_stat_count;
}

static void endpoint_stat_remove(darwin_broker *broker, const endpoint *item) {
    if (!broker->endpoints_by_stat_capacity) {
        return;
    }
    size_t mask = broker->endpoints_by_stat_capacity - 1;
    size_t index = hash_endpoint_stat(item->device, item->inode) & mask;
    while (broker->endpoints_by_stat[index]) {
        if (broker->endpoints_by_stat[index] == item) {
            size_t hole = index;
            for (size_t next = (hole + 1) & mask; broker->endpoints_by_stat[next]; next = (next + 1) & mask) {
                const endpoint *entry = broker->endpoints_by_stat[next];
                size_t ideal = hash_endpoint_stat(entry->device, entry->inode) & mask;
                if (((next - ideal) & mask) >= ((next - hole) & mask)) {
                    broker->endpoints_by_stat[hole] = broker->endpoints_by_stat[next];
                    hole = next;
                }
            }
            broker->endpoints_by_stat[hole] = nullptr;
            --broker->endpoints_by_stat_count;
            return;
        }
        index = (index + 1) & mask;
    }
}

static endpoint *find_endpoint_by_stat(const darwin_broker *broker, uint64_t device, uint64_t inode) {
    if (!broker->endpoints_by_stat_capacity) {
        return nullptr;
    }
    size_t mask = broker->endpoints_by_stat_capacity - 1;
    size_t index = hash_endpoint_stat(device, inode) & mask;
    while (broker->endpoints_by_stat[index]) {
        endpoint *item = broker->endpoints_by_stat[index];
        if (item->device == device && item->inode == inode) {
            return item;
        }
        index = (index + 1) & mask;
    }
    return nullptr;
}

pty *pty_find(darwin_broker *broker, uint32_t id) {
    return broker_map_get(&broker->ptys_by_id, id);
}

static endpoint *find_endpoint(const darwin_broker *broker, const pty *pty, uint32_t id) {
    endpoint *item = broker_map_get(&broker->endpoints_by_id, id);
    return item && item->owner == pty && item->fd >= 0 ? item : nullptr;
}

static size_t output_size(const pty *pty) {
    return pty->line.output.tail - pty->line.output.head;
}

static bool has_notice(const pty *pty) {
    return pty->active && ((pty->packet && pty->line.notices) || (pty->user_control && pty->user_command));
}

// What the master can read.
static size_t master_size(const pty *pty) {
    size_t size = pty->line.stopped ? 0 : output_size(pty);
    return size ?: has_notice(pty);
}

static void mark(const endpoint *endpoint) {
    const uint8_t byte = 0;
    send(endpoint->fd, &byte, 1, MSG_DONTWAIT);
}

static void store_attributes(pty *pty) {
    darwin_pty_page *page = pty->page;
    uint32_t sequence = atomic_load_explicit(&page->sequence, memory_order_relaxed);
    atomic_store_explicit(&page->sequence, sequence + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    const struct termios *termios = &pty->line.termios;
    atomic_store_explicit(&page->input_flags, (uint32_t)termios->c_iflag, memory_order_relaxed);
    atomic_store_explicit(&page->output_flags, (uint32_t)termios->c_oflag, memory_order_relaxed);
    atomic_store_explicit(&page->control_flags, (uint32_t)termios->c_cflag, memory_order_relaxed);
    atomic_store_explicit(&page->local_flags, (uint32_t)termios->c_lflag, memory_order_relaxed);
    atomic_store_explicit(&page->input_speed, (uint32_t)termios->c_ispeed, memory_order_relaxed);
    atomic_store_explicit(&page->output_speed, (uint32_t)termios->c_ospeed, memory_order_relaxed);
    for (size_t index = 0; index < NCCS; ++index) {
        atomic_store_explicit(&page->characters[index], termios->c_cc[index], memory_order_relaxed);
    }
    uint64_t window;
    static_assert(sizeof(window) == sizeof(pty->window));
    memcpy(&window, &pty->window, sizeof(window));
    atomic_store_explicit(&page->window, window, memory_order_relaxed);
    store(page->sequence, sequence + 2);
}

static void publish(pty *pty) {
    darwin_pty_page *page = pty->page;
    if (atomic_load_explicit(&page->local_flags, memory_order_relaxed) != (uint32_t)pty->line.termios.c_lflag) {
        store_attributes(pty);
    }
    uint32_t input = pty->master_closed         ? 0
                     : line_pending(&pty->line) ? DARWIN_PTY_PENDING
                                                : (uint32_t)line_available(&pty->line);
    if (input == 0 && atomic_load_explicit(&page->slave_in_avail, memory_order_relaxed) != 0) {
        store(page->slave_epoch, ++pty->slave_epoch);
    }
    store(page->slave_in_avail, input);
    if (input > 0) {
        endpoint *item;
        TAILQ_FOREACH(item, &pty->slaves, entry) {
            if (item->fd >= 0 && item->marker_epoch != pty->slave_epoch) {
                item->marker_epoch = pty->slave_epoch;
                mark(item);
            }
        }
    }
    uint32_t output = (uint32_t)master_size(pty);
    if (output == 0 && atomic_load_explicit(&page->master_out_avail, memory_order_relaxed) != 0) {
        store(page->master_epoch, ++pty->master_epoch);
    }
    store(page->master_out_avail, output);
    if (output > 0 && pty->master && pty->master->marker_epoch != pty->master_epoch) {
        pty->master->marker_epoch = pty->master_epoch;
        mark(pty->master);
    }
}

static void set_eof(darwin_broker *broker, pty *pty, bool eof) {
    pty->master_eof = eof;
    store(pty->page->master_eof, eof);
    if (eof && pty->master) {
        mark(pty->master);
    } else if (eof && pty->hosted) {
        broker_callback(broker, CALLBACK_PTY, pty->id, DARWIN_PTY_EVENT_EOF);
    }
}

static void set_foreground(pty *pty, pid_t group) {
    pty->foreground = group;
    store(pty->page->foreground, group);
}

static void set_session(pty *pty, pid_t session) {
    pty->session = session;
    store(pty->page->session, session);
}

static void notice_flow_characters(pty *pty) {
    const struct termios *termios = &pty->line.termios;
    bool used = (termios->c_iflag & IXON) && termios->c_cc[VSTOP] == CSTOP && termios->c_cc[VSTART] == CSTART;
    if (pty->flow_characters != used) {
        pty->flow_characters = used;
        pty->line.notices &= ~(TIOCPKT_NOSTOP | TIOCPKT_DOSTOP);
        pty->line.notices |= used ? TIOCPKT_DOSTOP : TIOCPKT_NOSTOP;
    }
}

static void set_termios(pty *pty, const struct termios *termios, bool flush) {
    line_set_termios(&pty->line, termios, flush);
    notice_flow_characters(pty);
    if (pty->packet && (termios->c_lflag & EXTPROC)) {
        pty->line.notices |= TIOCPKT_IOCTL;
    }
    store_attributes(pty);
}

static void set_window(darwin_broker *broker, pty *pty, const struct winsize *window) {
    if (memcmp(&pty->window, window, sizeof(*window)) == 0) {
        return;
    }
    pty->window = *window;
    store_attributes(pty);
    if (pty->foreground) {
        group_signal(broker, pty->foreground, SIGWINCH, 0);
    }
}

static void default_termios(struct termios *termios) {
    *termios = (struct termios){
        .c_iflag = TTYDEF_IFLAG | IUTF8,
        .c_oflag = TTYDEF_OFLAG,
        .c_cflag = TTYDEF_CFLAG,
        .c_lflag = TTYDEF_LFLAG,
        .c_ispeed = TTYDEF_SPEED,
        .c_ospeed = TTYDEF_SPEED,
    };
    static const cc_t characters[NCCS] = {
        [VEOF] = CEOF,       [VEOL] = _POSIX_VDISABLE, [VEOL2] = _POSIX_VDISABLE, [VERASE] = CERASE,
        [VWERASE] = CWERASE, [VKILL] = CKILL,          [VREPRINT] = CREPRINT,     [VINTR] = CINTR,
        [VQUIT] = CQUIT,     [VSUSP] = CSUSP,          [VDSUSP] = CDSUSP,         [VSTART] = CSTART,
        [VSTOP] = CSTOP,     [VLNEXT] = CLNEXT,        [VDISCARD] = CDISCARD,     [VMIN] = CMIN,
        [VTIME] = CTIME,     [VSTATUS] = CSTATUS,      [7] = _POSIX_VDISABLE,     [19] = _POSIX_VDISABLE,
    };
    memcpy(termios->c_cc, characters, sizeof(characters));
}

static int create(darwin_broker *broker, const struct termios *termios, const struct winsize *window, bool hosted,
                  pty **pty_out) {
    vm_address_t address;
    mach_port_t entry;
    memory_object_size_t size = vm_page_size;
    static_assert(sizeof(darwin_pty_page) <= 4096);
    if (vm_allocate(mach_task_self(), &address, vm_page_size, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) {
        return ENOMEM;
    }
    if (mach_make_memory_entry_64(mach_task_self(), &size, address, VM_PROT_READ, &entry, MACH_PORT_NULL) !=
        KERN_SUCCESS) {
        vm_deallocate(mach_task_self(), address, vm_page_size);
        return ENOMEM;
    }
    pty *item = calloc(1, sizeof(*item));
    item->id = 1;
    while (pty_find(broker, item->id)) {
        ++item->id;
    }
    item->page = (darwin_pty_page *)address;
    item->page_entry = entry;
    item->hosted = hosted;
    item->slave_epoch = item->master_epoch = 1;
    store(item->page->mode, S_IRUSR | S_IWUSR | S_IWGRP);
    TAILQ_INIT(&item->slaves);
    if (termios) {
        item->line.termios = *termios;
    } else {
        default_termios(&item->line.termios);
    }
    item->flow_characters = true;
    notice_flow_characters(item);
    if (window) {
        item->window = *window;
    }
    store_attributes(item);
    TAILQ_INSERT_TAIL(&broker->ptys, item, entry);
    broker_map_put(&broker->ptys_by_id, item->id, item);
    *pty_out = item;
    return 0;
}

static void destroy(darwin_broker *broker, pty *pty) {
    broker_map_remove(&broker->ptys_by_id, pty->id);
    TAILQ_REMOVE(&broker->ptys, pty, entry);
    process *process;
    TAILQ_FOREACH(process, &broker->processes, entry) {
        if (process->pty == pty->id) {
            process->pty = 0;
            process_send_group(process);
        }
    }
    endpoint *item;
    while ((item = TAILQ_FIRST(&pty->slaves))) {
        TAILQ_REMOVE(&pty->slaves, item, entry);
        broker_map_remove(&broker->endpoints_by_id, item->id);
        endpoint_stat_remove(broker, item);
        if (item->fd >= 0) {
            close(item->fd);
        }
        free(item);
    }
    if (pty->master) {
        broker_map_remove(&broker->endpoints_by_id, pty->master->id);
        endpoint_stat_remove(broker, pty->master);
        close(pty->master->fd);
        free(pty->master);
    }
    broker_right_release(&pty->page_entry);
    vm_deallocate(mach_task_self(), (vm_address_t)pty->page, vm_page_size);
    free(pty->line.input.items);
    free(pty->line.output.bytes);
    free(pty);
}

static int create_endpoint(darwin_broker *broker, pty *pty, bool master, int *fd_out, endpoint **endpoint_out) {
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) < 0) {
        return errno;
    }
    for (size_t index = 0; index < 2; ++index) {
        const int enabled = 1, size = SOCKET_BUFFER;
        setsockopt(fds[index], SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
        setsockopt(fds[index], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
        setsockopt(fds[index], SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
        fcntl(fds[index], F_SETFD, FD_CLOEXEC);
    }
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    struct stat status;
    uint32_t id = ++broker->next_endpoint;
    struct kevent changes[2];
    EV_SET(&changes[0], fds[0], EVFILT_READ, EV_ADD, 0, 0, (void *)(uintptr_t)id);
    // Reports that the peer is gone while reads are paused.
    EV_SET(&changes[1], fds[0], EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, (void *)(uintptr_t)id);
    if (fstat(fds[1], &status) < 0 || kevent(broker->queue, changes, master ? 2 : 1, nullptr, 0, nullptr) < 0) {
        int error = errno;
        close(fds[0]);
        close(fds[1]);
        return error;
    }
    endpoint *item = calloc(1, sizeof(*item));
    item->owner = pty;
    item->id = id;
    item->fd = fds[0];
    item->master = master;
    item->reading = true;
    item->revoked_gen = pty->revoked_gen;
    item->device = (uint64_t)status.st_dev;
    item->inode = status.st_ino;
    broker_map_put(&broker->endpoints_by_id, id, item);
    endpoint_stat_put(broker, item);
    if (master) {
        pty->master = item;
    } else {
        TAILQ_INSERT_TAIL(&pty->slaves, item, entry);
    }
    *fd_out = fds[1];
    *endpoint_out = item;
    return 0;
}

static int open_slave(darwin_broker *broker, pty *pty, int *fd_out, endpoint **endpoint_out) {
    if (pty->master_closed) {
        return EIO;
    }
    int error = create_endpoint(broker, pty, false, fd_out, endpoint_out);
    if (!error) {
        ++pty->active;
        pty->ever_opened = true;
        if (pty->master_eof) {
            set_eof(broker, pty, false);
        }
    }
    return error;
}

static void set_reading(darwin_broker *broker, endpoint *endpoint, bool reading) {
    if (endpoint->reading != reading) {
        endpoint->reading = reading;
        struct kevent change;
        EV_SET(&change, endpoint->fd, EVFILT_READ, reading ? EV_ENABLE : EV_DISABLE, 0, 0,
               (void *)(uintptr_t)endpoint->id);
        kevent(broker->queue, &change, 1, nullptr, 0, nullptr);
    }
}

// Takes what the slaves wrote so far, regardless of the limit of the output queue.
static void collect(pty *pty, bool discard) {
    endpoint *item;
    TAILQ_FOREACH(item, &pty->slaves, entry) {
        int pending = 0;
        if (item->fd < 0 || ioctl(item->fd, FIONREAD, &pending) < 0) {
            continue;
        }
        while (pending > 0) {
            uint8_t bytes[4096];
            ssize_t size = recv(item->fd, bytes, MIN((size_t)pending, sizeof(bytes)), 0);
            if (size <= 0) {
                break;
            }
            if (!discard) {
                line_output(&pty->line, bytes, (size_t)size);
            }
            pending -= (int)size;
        }
    }
}

static void flush(pty *pty, bool input, bool output) {
    if (output) {
        collect(pty, true);
    }
    line_flush(&pty->line, input, output);
    publish(pty);
}

static void apply(darwin_broker *broker, pty *pty, const line_effects *effects) {
    if (effects->flush_slaves) {
        collect(pty, true);
    }
    if (!effects->signals || !pty->foreground) {
        return;
    }
    publish(pty);
    for (int signal = 1; signal < NSIG; ++signal) {
        if (sigismember(&effects->signals, signal)) {
            group_signal(broker, pty->foreground, signal, 0);
        }
    }
}

static void type(darwin_broker *broker, pty *pty, const uint8_t *bytes, size_t size) {
    line_effects effects = {};
    line_input(&pty->line, bytes, size, &effects);
    apply(broker, pty, &effects);
}

static void settle(darwin_broker *broker, pty *pty) {
    if (pty->line.termios.c_lflag & PENDIN) {
        line_effects effects = {};
        line_settle(&pty->line, &effects);
        apply(broker, pty, &effects);
        broker->dirty |= BROKER_DIRTY_WAITERS | BROKER_DIRTY_PTYS;
    }
}

static void close_slave(darwin_broker *broker, pty *pty, endpoint *endpoint) {
    broker_map_remove(&broker->endpoints_by_id, endpoint->id);
    endpoint_stat_remove(broker, endpoint);
    close(endpoint->fd);
    TAILQ_REMOVE(&pty->slaves, endpoint, entry);
    free(endpoint);
    if (--pty->active == 0) {
        pty->exclusive = false;
        set_eof(broker, pty, true);
    }
    broker->dirty |= BROKER_DIRTY_WAITERS | BROKER_DIRTY_PTYS;
}

static void close_master(darwin_broker *broker, pty *pty) {
    if (pty->master_closed) {
        return;
    }
    pty->master_closed = true;
    store(pty->page->master_closed, 1);
    if (pty->master) {
        broker_map_remove(&broker->endpoints_by_id, pty->master->id);
        endpoint_stat_remove(broker, pty->master);
        close(pty->master->fd);
        free(pty->master);
        pty->master = nullptr;
    }
    flush(pty, true, true);
    endpoint *item;
    TAILQ_FOREACH(item, &pty->slaves, entry) {
        if (item->fd >= 0) {
            mark(item);
        }
    }
    process *leader = pty->session ? process_find(broker, pty->session) : nullptr;
    if (leader) {
        process_signal(broker, leader, SIGHUP, 0);
    } else if (!pty->session && pty->foreground) {
        group_signal(broker, pty->foreground, SIGHUP, 0);
    }
    broker->dirty |= BROKER_DIRTY_WAITERS | BROKER_DIRTY_PTYS;
}

static void drop_session(darwin_broker *broker, pty *pty) {
    process *item;
    TAILQ_FOREACH(item, &broker->processes, entry) {
        if (item->session == pty->session && item->pty == pty->id) {
            item->pty = 0;
            process_send_group(item);
        }
    }
    if (pty->foreground) {
        group_signal(broker, pty->foreground, SIGHUP, 0);
        group_signal(broker, pty->foreground, SIGCONT, 0);
    }
    set_session(pty, 0);
    set_foreground(pty, 0);
}

void pty_revoke(darwin_broker *broker, pty *pty) {
    collect(pty, false);
    store(pty->page->revoked_gen, ++pty->revoked_gen);
    drop_session(broker, pty);
    endpoint *item;
    TAILQ_FOREACH(item, &pty->slaves, entry) {
        if (item->fd >= 0) {
            close(item->fd);
            item->fd = -1;
        }
    }
    pty->active = 0;
    pty->exclusive = false;
    flush(pty, true, false);
    if (!pty->master_eof && pty->ever_opened) {
        set_eof(broker, pty, true);
    }
    broker->dirty |= BROKER_DIRTY_WAITERS | BROKER_DIRTY_PTYS;
}

void pty_attach(darwin_broker *broker, pty *pty, process *process) {
    process->pty = pty->id;
    set_session(pty, process->session);
    set_foreground(pty, process->group);
    broker->dirty |= BROKER_DIRTY_PTYS;
}

void pty_event(darwin_broker *broker, uint32_t id, bool closed) {
    endpoint *endpoint = broker_map_get(&broker->endpoints_by_id, id);
    if (!endpoint || endpoint->fd < 0) {
        return;
    }
    pty *pty = endpoint->owner;
    if (closed) {
        close_master(broker, pty);
        return;
    }
    size_t total = 0;
    while (total < PTY_EVENT_READ_LIMIT &&
           (endpoint->master ? line_has_room(&pty->line) : !pty->line.stopped && output_size(pty) < OUTPUT_LIMIT)) {
        uint8_t bytes[4096];
        size_t want = MIN(sizeof(bytes), (size_t)PTY_EVENT_READ_LIMIT - total);
        ssize_t size = recv(endpoint->fd, bytes, want, 0);
        if (size < 0) {
            break;
        }
        if (size == 0) {
            if (endpoint->master) {
                close_master(broker, pty);
            } else {
                close_slave(broker, pty, endpoint);
            }
            return;
        }
        total += (size_t)size;
        if (endpoint->master) {
            type(broker, pty, bytes, (size_t)size);
        } else {
            line_output(&pty->line, bytes, (size_t)size);
        }
    }
    if (total > 0) {
        broker->dirty |= BROKER_DIRTY_WAITERS | BROKER_DIRTY_PTYS;
    }
}

void ptys_update(darwin_broker *broker) {
    pty *pty, *next;
    TAILQ_FOREACH_SAFE(pty, &broker->ptys, entry, next) {
        if (pty->master_closed && pty->active == 0) {
            destroy(broker, pty);
            continue;
        }
        publish(pty);
        endpoint *item;
        TAILQ_FOREACH(item, &pty->slaves, entry) {
            if (item->fd >= 0) {
                set_reading(broker, item, !pty->line.stopped && output_size(pty) < OUTPUT_LIMIT);
            }
        }
        if (pty->master) {
            set_reading(broker, pty->master, line_has_room(&pty->line));
        }
        darwin_pty_event events = 0;
        if (pty->hosted && !pty->line.stopped && output_size(pty) > 0 && pty->host_epoch != pty->master_epoch) {
            pty->host_epoch = pty->master_epoch;
            events |= DARWIN_PTY_EVENT_OUTPUT;
        }
        if (pty->write_blocked && line_has_room(&pty->line)) {
            pty->write_blocked = false;
            events |= DARWIN_PTY_EVENT_WRITABLE;
        }
        if (events && !pty->master_closed) {
            broker_callback(broker, CALLBACK_PTY, pty->id, (int)events);
        }
    }
}

void ptys_destroy(darwin_broker *broker) {
    pty *pty;
    while ((pty = TAILQ_FIRST(&broker->ptys))) {
        destroy(broker, pty);
    }
}

typedef enum {
    JOB_ALLOWED,
    JOB_PARKED,
    JOB_REFUSED,
} job_access;

static job_access check_job(darwin_broker *broker, const pty *pty, waiter *waiter, int signal, bool blocked) {
    process *process = waiter->process;
    if (process->pty != pty->id || process->group == pty->foreground) {
        waiter->parked = false;
        return JOB_ALLOWED;
    }
    if (waiter->parked) {
        return JOB_PARKED;
    }
    if (blocked || sigismember(&process->signals.ignored, signal)) {
        return signal == SIGTTIN ? JOB_REFUSED : JOB_ALLOWED;
    }
    if (group_orphaned(broker, process->group)) {
        return JOB_REFUSED;
    }
    waiter->parked = true;
    group_signal(broker, process->group, signal, 0);
    return JOB_PARKED;
}

static void reply_read(waiter *waiter, const void *bytes, size_t size, bool clear, bool *sent) {
    broker_pty_read_reply head = {.clear_marker = clear};
    broker_message message = {.data = &head, .size = sizeof(head), .tail = bytes, .tail_size = size};
    *sent = broker_reply_message(&waiter->request, message, 0);
}

// In the modes of TIOCPKT and TIOCUCNTL a byte that tells what follows precedes what the master reads.
static void run_prefixed_read(darwin_broker *broker, pty *pty, waiter *waiter) {
    uint8_t bytes[BROKER_READ_MAX];
    bool sent;
    if (waiter->read.size == 0) {
        reply_read(waiter, nullptr, 0, false, &sent);
        return;
    }
    size_t limit = MIN(waiter->read.size, (size_t)BROKER_READ_MAX);
    size_t size = 1, taken = 0;
    bool noticed = has_notice(pty);
    uint8_t *notice = pty->packet ? &pty->line.notices : &pty->user_command;
    uint8_t value = noticed ? *notice : TIOCPKT_DATA;
    bytes[0] = value;
    if (noticed) {
        if (pty->packet && (value & TIOCPKT_IOCTL)) {
            size_t length = MIN(limit - size, sizeof(pty->line.termios));
            memcpy(bytes + size, &pty->line.termios, length);
            size += length;
        }
        *notice = 0;
    } else {
        taken = MIN(output_size(pty), limit - size);
        memcpy(bytes + size, pty->line.output.bytes + pty->line.output.head, taken);
        size += taken;
        pty->line.output.head += taken;
    }
    publish(pty);
    reply_read(waiter, bytes, size, master_size(pty) == 0, &sent);
    if (!sent) {
        pty->line.output.head -= taken;
        if (noticed) {
            *notice = value;
        }
    }
    if (pty->line.output.head == pty->line.output.tail) {
        pty->line.output.head = pty->line.output.tail = 0;
    }
    broker->dirty |= BROKER_DIRTY_PTYS;
}

static bool run_master_read(darwin_broker *broker, pty *pty, waiter *waiter) {
    size_t available = pty->line.stopped ? 0 : output_size(pty);
    bool sent;
    if ((pty->packet || pty->user_control) && master_size(pty) > 0) {
        run_prefixed_read(broker, pty, waiter);
        return true;
    }
    if (available > 0) {
        size_t size = MIN(available, waiter->read.size);
        size_t head = pty->line.output.head;
        const uint8_t *bytes = pty->line.output.bytes + head;
        pty->line.output.head += size;
        publish(pty);
        reply_read(waiter, bytes, size, size == available, &sent);
        if (!sent) {
            pty->line.output.head = head;
        } else {
            if (pty->line.output.head == pty->line.output.tail) {
                pty->line.output.head = pty->line.output.tail = 0;
            }
            broker->dirty |= BROKER_DIRTY_PTYS;
        }
        return true;
    }
    if (pty->master_eof) {
        reply_read(waiter, nullptr, 0, false, &sent);
        return true;
    }
    if (waiter->read.nonblocking) {
        broker_pty_read_reply reply = {.clear_marker = true};
        broker_reply(&waiter->request, EAGAIN, &reply, sizeof(reply));
        return true;
    }
    return false;
}

static bool input_ready(const pty *pty, waiter *waiter) {
    if (pty->line.termios.c_lflag & ICANON) {
        return line_available(&pty->line) > 0;
    }
    size_t size = pty->line.input.tail - pty->line.input.head;
    size_t minimum = pty->line.termios.c_cc[VMIN];
    if (waiter->read.nonblocking) {
        return size > 0 || minimum == 0;
    }
    uint64_t interval = pty->line.termios.c_cc[VTIME] * (NSEC_PER_SEC / 10);
    if (size > 0 && size >= minimum) {
        return true;
    }
    if (minimum == 0 && interval == 0) {
        return true;
    }
    if (interval == 0 || (minimum > 0 && size == 0)) {
        waiter->deadline = 0;
        return false;
    }
    uint64_t now = broker_now();
    if (!waiter->deadline || size != waiter->seen) {
        waiter->seen = size;
        waiter->deadline = now + interval;
    }
    return now >= waiter->deadline;
}

static bool run_read(darwin_broker *broker, waiter *waiter) {
    pty *pty = pty_find(broker, waiter->read.endpoint.pty);
    bool sent;
    if (!pty || pty->master_closed || !find_endpoint(broker, pty, waiter->read.endpoint.endpoint)) {
        reply_read(waiter, nullptr, 0, false, &sent);
        return true;
    }
    if (waiter->read.endpoint.master) {
        return run_master_read(broker, pty, waiter);
    }
    settle(broker, pty);
    switch (check_job(broker, pty, waiter, SIGTTIN, waiter->read.blocked)) {
    case JOB_ALLOWED:
        break;
    case JOB_PARKED:
        return false;
    case JOB_REFUSED:
        broker_reply(&waiter->request, EIO, nullptr, 0);
        return true;
    }
    bool ready = input_ready(pty, waiter);
    if (!ready && !waiter->read.nonblocking) {
        return false;
    }
    uint8_t bytes[BROKER_READ_MAX];
    size_t head = pty->line.input.head, committed = pty->line.input.committed;
    line_effects effects = {};
    ssize_t size = ready ? line_read(&pty->line, bytes, waiter->read.size, &effects) : 0;
    apply(broker, pty, &effects);
    if (size < 0) {
        return false;
    }
    publish(pty);
    bool clear = line_available(&pty->line) == 0;
    if (!ready) {
        broker_pty_read_reply reply = {.clear_marker = clear};
        broker_reply(&waiter->request, EAGAIN, &reply, sizeof(reply));
        return true;
    }
    reply_read(waiter, bytes, (size_t)size, clear, &sent);
    if (!sent) {
        pty->line.input.head = head;
        pty->line.input.committed = committed;
    } else {
        broker->dirty |= BROKER_DIRTY_PTYS;
    }
    return true;
}

static int control(darwin_broker *broker, pty *pty, process *process, const darwin_pty_control *control) {
    bool leader = process->id == process->session;
    switch (control->action) {
    case DARWIN_PTY_SET_TERMIOS: {
        struct termios termios = control->termios;
        // Only TIOCEXT changes this one.
        termios.c_lflag = (termios.c_lflag & ~(tcflag_t)EXTPROC) | (pty->line.termios.c_lflag & EXTPROC);
        termios.c_ispeed = termios.c_ispeed ?: termios.c_ospeed;
        set_termios(pty, &termios, control->argument == TCSAFLUSH);
        return 0;
    }
    case DARWIN_PTY_SET_WINDOW:
        set_window(broker, pty, &control->window);
        return 0;
    case DARWIN_PTY_SET_FOREGROUND: {
        if (process->pty != pty->id) {
            return ENOTTY;
        }
        struct process *item;
        TAILQ_FOREACH(item, &broker->processes, entry) {
            if (item->group == control->group && item->session == process->session) {
                set_foreground(pty, control->group);
                return 0;
            }
        }
        return EPERM;
    }
    case DARWIN_PTY_SET_CONTROLLING:
        if (process->pty == pty->id && leader) {
            return 0;
        }
        if (!leader || process->pty || pty->session) {
            return EPERM;
        }
        pty_attach(broker, pty, process);
        return 0;
    case DARWIN_PTY_DROP_CONTROLLING:
        if (process->pty != pty->id) {
            return ENOTTY;
        }
        if (leader) {
            drop_session(broker, pty);
        } else {
            process->pty = 0;
        }
        return 0;
    case DARWIN_PTY_DRAIN:
        return 0;
    case DARWIN_PTY_FLUSH:
        flush(pty, control->argument != TCOFLUSH, control->argument != TCIFLUSH);
        return 0;
    case DARWIN_PTY_FLOW:
        if (control->argument == TCOOFF || control->argument == TCOON) {
            line_set_stopped(&pty->line, control->argument == TCOOFF);
        } else {
            uint8_t character = pty->line.termios.c_cc[control->argument == TCIOFF ? VSTOP : VSTART];
            if (character != _POSIX_VDISABLE) {
                output_push(&pty->line.output, &character, 1);
            }
        }
        return 0;
    case DARWIN_PTY_TYPE:
        type(broker, pty, &(uint8_t){(uint8_t)control->argument}, 1);
        broker->dirty |= BROKER_DIRTY_WAITERS;
        return 0;
    case DARWIN_PTY_SIGNAL:
        if (!(pty->line.termios.c_lflag & NOFLSH)) {
            flush(pty, true, true);
        }
        if (pty->foreground) {
            group_signal(broker, pty->foreground, control->argument, 0);
        }
        return 0;
    case DARWIN_PTY_SET_EXCLUSIVE:
        pty->exclusive = control->argument;
        return 0;
    case DARWIN_PTY_SET_PACKET:
    case DARWIN_PTY_SET_USER_CONTROL: {
        bool packet = control->action == DARWIN_PTY_SET_PACKET;
        if (control->argument && (packet ? pty->user_control : pty->packet)) {
            return EINVAL;
        }
        *(packet ? &pty->packet : &pty->user_control) = control->argument;
        return 0;
    }
    case DARWIN_PTY_SET_EXTERNAL:
        if (pty->packet && (control->argument || (pty->line.termios.c_lflag & EXTPROC))) {
            pty->line.notices |= TIOCPKT_IOCTL;
        }
        pty->line.termios.c_lflag &= ~(tcflag_t)EXTPROC;
        pty->line.termios.c_lflag |= control->argument ? EXTPROC : 0;
        store_attributes(pty);
        return 0;
    case DARWIN_PTY_SET_DRAIN_WAIT:
        store(pty->page->drain_wait, (uint32_t)control->argument);
        return 0;
    case DARWIN_PTY_USER_COMMAND:
        if (!pty->user_control) {
            return ENOTTY;
        }
        if (control->argument) {
            pty->user_command = (uint8_t)control->argument;
        }
        return 0;
    }
    return EINVAL;
}

// Whether a process in the background gets SIGTTOU for it.
static bool needs_foreground(darwin_pty_action action) {
    switch (action) {
    case DARWIN_PTY_SET_CONTROLLING:
    case DARWIN_PTY_DROP_CONTROLLING:
    case DARWIN_PTY_SIGNAL:
    case DARWIN_PTY_SET_EXCLUSIVE:
    case DARWIN_PTY_SET_PACKET:
    case DARWIN_PTY_SET_USER_CONTROL:
    case DARWIN_PTY_SET_EXTERNAL:
    case DARWIN_PTY_SET_DRAIN_WAIT:
    case DARWIN_PTY_USER_COMMAND:
        return false;
    default:
        return true;
    }
}

static bool run_control(darwin_broker *broker, waiter *waiter) {
    const broker_pty_control *options = &waiter->control;
    pty *pty = pty_find(broker, options->endpoint.pty);
    int error = 0;
    if (!pty || !find_endpoint(broker, pty, options->endpoint.endpoint)) {
        error = EIO;
    } else {
        darwin_pty_action action = options->control.action;
        if (!options->endpoint.master && needs_foreground(action)) {
            switch (check_job(broker, pty, waiter, SIGTTOU, options->blocked)) {
            case JOB_ALLOWED:
                break;
            case JOB_PARKED:
                return false;
            case JOB_REFUSED:
                error = EIO;
            }
        }
        bool drains =
            action == DARWIN_PTY_DRAIN || (action == DARWIN_PTY_SET_TERMIOS && options->control.argument != TCSANOW);
        if (options->endpoint.master && action == DARWIN_PTY_SET_TERMIOS) {
            // Nobody else reads what it would wait for.
            pty->line.output.head = pty->line.output.tail = 0;
        }
        if (!error && drains && output_size(pty) > 0 && !pty->master_closed) {
            uint64_t limit = atomic_load_explicit(&pty->page->drain_wait, memory_order_relaxed) * NSEC_PER_SEC;
            if (limit && !waiter->deadline) {
                waiter->deadline = broker_now() + limit;
            }
            if (!limit || broker_now() < waiter->deadline) {
                return false;
            }
            error = EIO;
        }
        if (!error) {
            error = control(broker, pty, waiter->process, &options->control);
            publish(pty);
            broker->dirty |= BROKER_DIRTY_PTYS;
        }
    }
    broker_reply(&waiter->request, error, nullptr, 0);
    return true;
}

static bool run_write(darwin_broker *broker, waiter *waiter) {
    pty *pty = pty_find(broker, waiter->control.endpoint.pty);
    int error = 0;
    if (!pty || pty->master_closed || !find_endpoint(broker, pty, waiter->control.endpoint.endpoint)) {
        error = EIO;
    } else if (pty->line.termios.c_lflag & TOSTOP) {
        switch (check_job(broker, pty, waiter, SIGTTOU, waiter->control.blocked)) {
        case JOB_ALLOWED:
            break;
        case JOB_PARKED:
            return false;
        case JOB_REFUSED:
            error = EIO;
        }
    }
    broker_reply(&waiter->request, error, nullptr, 0);
    return true;
}

bool pty_waiter_run(darwin_broker *broker, waiter *waiter) {
    switch (waiter->kind) {
    case WAITER_READ:
        return run_read(broker, waiter);
    case WAITER_CONTROL:
        return run_control(broker, waiter);
    default:
        return run_write(broker, waiter);
    }
}

static void reply_endpoint(request *request, const pty *pty, const endpoint *endpoint, int fd) {
    darwin_pty_endpoint reply = {
        .pty = pty->id, .endpoint = endpoint->id, .revoked_gen = endpoint->revoked_gen, .master = endpoint->master};
    mach_port_t ports[] = {pty->page_entry, MACH_PORT_NULL};
    if (fd >= 0) {
        if (fileport_makeport(fd, &ports[1]) < 0) {
            broker_reply(request, errno, nullptr, 0);
            return;
        }
    }
    broker_message message = {.data = &reply, .size = sizeof(reply), .ports = ports, .port_count = fd >= 0 ? 2 : 1};
    broker_reply_message(request, message, MACH_MSG_TYPE_COPY_SEND);
    broker_right_release(&ports[1]);
}

static void message_open_master(darwin_broker *broker, const broker_pty_open_master *options, request *request) {
    pty *pty;
    int fd;
    endpoint *endpoint;
    int error = create(broker, options->has_termios ? &options->termios : nullptr,
                       options->has_window ? &options->window : nullptr, false, &pty);
    if (!error && (error = create_endpoint(broker, pty, true, &fd, &endpoint))) {
        destroy(broker, pty);
    }
    if (error) {
        broker_reply(request, error, nullptr, 0);
        return;
    }
    reply_endpoint(request, pty, endpoint, fd);
    close(fd);
}

static void message_open_slave(darwin_broker *broker, process *process, const broker_pty_open_slave *options,
                               request *request) {
    pty *pty = pty_find(broker, options->pty ? options->pty : process->pty);
    int fd;
    endpoint *endpoint;
    int error = !pty ? ENXIO : pty->exclusive && !options->privileged ? EBUSY : open_slave(broker, pty, &fd, &endpoint);
    if (error) {
        broker_reply(request, error, nullptr, 0);
        return;
    }
    if (!options->no_controlling && process->id == process->session && !process->pty && !pty->session) {
        pty_attach(broker, pty, process);
        process_send_group(process);
    }
    reply_endpoint(request, pty, endpoint, fd);
    close(fd);
}

static void message_identify(darwin_broker *broker, const broker_pty_identify *options, request *request) {
    endpoint *item = find_endpoint_by_stat(broker, options->device, options->inode);
    if (item) {
        reply_endpoint(request, item->owner, item, -1);
        return;
    }
    broker_reply(request, ENOTTY, nullptr, 0);
}

static void message_find_master(darwin_broker *broker, const uint32_t *id, request *request) {
    const pty *pty = pty_find(broker, *id);
    if (pty && pty->master) {
        broker_reply(request, 0, &pty->master->id, sizeof(pty->master->id));
    } else {
        broker_reply(request, ENXIO, nullptr, 0);
    }
}

bool pty_message(darwin_broker *broker, process *process, broker_message *message) {
    request request = {message->reply, message->request};
    message->reply = MACH_PORT_NULL;
    switch (message->kind) {
    case BROKER_PTY_OPEN_MASTER:
        message_open_master(broker, message->data, &request);
        return true;
    case BROKER_PTY_OPEN_SLAVE:
        message_open_slave(broker, process, message->data, &request);
        return true;
    case BROKER_PTY_IDENTIFY:
        message_identify(broker, message->data, &request);
        return true;
    case BROKER_PTY_FIND_MASTER:
        message_find_master(broker, message->data, &request);
        return true;
    case BROKER_PTY_READ:
        memcpy(&waiter_add(broker, process, WAITER_READ, request)->read, message->data, sizeof(broker_pty_read));
        return true;
    case BROKER_PTY_CONTROL: {
        waiter *waiter = waiter_add(broker, process, WAITER_CONTROL, request);
        memcpy(&waiter->control, message->data, sizeof(waiter->control));
        // What was written before is processed with the attributes of that time.
        pty *pty = pty_find(broker, waiter->control.endpoint.pty);
        if (pty) {
            collect(pty, false);
        }
        return true;
    }
    case BROKER_PTY_CHECK_TOSTOP: {
        const broker_pty_control *options = message->data;
        waiter *waiter = waiter_add(broker, process, WAITER_WRITE, request);
        waiter->control.endpoint = options->endpoint;
        waiter->control.blocked = options->blocked;
        return true;
    }
    case BROKER_PTY_AVAILABLE: {
        const darwin_pty_endpoint *options = message->data;
        pty *pty = pty_find(broker, options->pty);
        uint32_t size = 0;
        if (pty && find_endpoint(broker, pty, options->endpoint)) {
            settle(broker, pty);
            publish(pty);
            size = (uint32_t)line_available(&pty->line);
        }
        broker_reply(&request, 0, &size, sizeof(size));
        return true;
    }
    case BROKER_PTY_REARM_MARKER: {
        const darwin_pty_endpoint *options = message->data;
        pty *pty = pty_find(broker, options->pty);
        endpoint *endpoint = pty ? find_endpoint(broker, pty, options->endpoint) : nullptr;
        if (endpoint) {
            mark(endpoint);
        }
        return true;
    }
    case BROKER_PTY_MODE: {
        const broker_pty_mode *options = message->data;
        pty *pty = pty_find(broker, options->pty);
        if (!pty) {
            broker_reply(&request, ENOENT, nullptr, 0);
            return true;
        }
        if (options->set) {
            store(pty->page->mode, options->mode);
        }
        uint32_t mode = atomic_load_explicit(&pty->page->mode, memory_order_relaxed);
        broker_reply(&request, 0, &mode, sizeof(mode));
        return true;
    }
    default:
        message->reply = request.reply;
        return false;
    }
}

int darwin_pty_create(darwin_broker *broker, const struct termios *termios, const struct winsize *size,
                      uint32_t *pty_out) {
    pthread_mutex_lock(&broker->lock);
    pty *pty;
    int error = create(broker, termios, size, true, &pty);
    if (!error) {
        *pty_out = pty->id;
    }
    pthread_mutex_unlock(&broker->lock);
    return error;
}

static pty *lock_pty(darwin_broker *broker, uint32_t id) {
    pthread_mutex_lock(&broker->lock);
    pty *pty = pty_find(broker, id);
    if (!pty || pty->master_closed) {
        pthread_mutex_unlock(&broker->lock);
        return nullptr;
    }
    return pty;
}

static void unlock_pty(darwin_broker *broker, pty *pty) {
    publish(pty);
    broker->dirty |= BROKER_DIRTY_WAITERS | BROKER_DIRTY_PTYS;
    broker_wake(broker);
    pthread_mutex_unlock(&broker->lock);
}

void darwin_pty_close(darwin_broker *broker, uint32_t id) {
    pty *pty = lock_pty(broker, id);
    if (pty) {
        close_master(broker, pty);
        unlock_pty(broker, pty);
    }
}

int darwin_pty_open_slave(darwin_broker *broker, uint32_t id, int *fd_out) {
    pty *pty = lock_pty(broker, id);
    if (!pty) {
        return ENXIO;
    }
    endpoint *endpoint;
    int error = open_slave(broker, pty, fd_out, &endpoint);
    unlock_pty(broker, pty);
    return error;
}

uint32_t darwin_pty_of_slave(darwin_broker *broker, int fd) {
    struct stat status;
    if (fstat(fd, &status) != 0) {
        return 0;
    }
    uint32_t found = 0;
    pthread_mutex_lock(&broker->lock);
    endpoint *item = find_endpoint_by_stat(broker, (uint64_t)status.st_dev, status.st_ino);
    if (item && !item->master) {
        found = item->owner->id;
    }
    pthread_mutex_unlock(&broker->lock);
    return found;
}

ssize_t darwin_pty_read(darwin_broker *broker, uint32_t id, void *buffer, size_t size) {
    pty *pty = lock_pty(broker, id);
    if (!pty) {
        return 0;
    }
    if (!pty->line.stopped && output_size(pty) == 0) {
        endpoint *item, *next;
        TAILQ_FOREACH_SAFE(item, &pty->slaves, entry, next) {
            pty_event(broker, item->id, false);
        }
    }
    ssize_t result = pty->master_eof ? 0 : -EAGAIN;
    size_t available = pty->line.stopped ? 0 : output_size(pty);
    if (available > 0) {
        size = MIN(size, available);
        memcpy(buffer, pty->line.output.bytes + pty->line.output.head, size);
        pty->line.output.head += size;
        if (pty->line.output.head == pty->line.output.tail) {
            pty->line.output.head = pty->line.output.tail = 0;
        }
        result = (ssize_t)size;
    }
    unlock_pty(broker, pty);
    return result;
}

ssize_t darwin_pty_write(darwin_broker *broker, uint32_t id, const void *buffer, size_t size) {
    pty *pty = lock_pty(broker, id);
    if (!pty) {
        return -EIO;
    }
    size_t accepted = 0;
    while (accepted < size && line_has_room(&pty->line)) {
        size_t count = MIN(size - accepted, (size_t)256);
        type(broker, pty, (const uint8_t *)buffer + accepted, count);
        accepted += count;
    }
    pty->write_blocked = accepted < size;
    unlock_pty(broker, pty);
    return accepted || !size ? (ssize_t)accepted : -EAGAIN;
}

int darwin_pty_set_size(darwin_broker *broker, uint32_t id, const struct winsize *size) {
    pty *pty = lock_pty(broker, id);
    if (!pty) {
        return ENXIO;
    }
    set_window(broker, pty, size);
    unlock_pty(broker, pty);
    return 0;
}

int darwin_pty_get_termios(darwin_broker *broker, uint32_t id, struct termios *termios) {
    pty *pty = lock_pty(broker, id);
    if (!pty) {
        return ENXIO;
    }
    *termios = pty->line.termios;
    unlock_pty(broker, pty);
    return 0;
}

int darwin_pty_set_termios(darwin_broker *broker, uint32_t id, const struct termios *termios) {
    pty *pty = lock_pty(broker, id);
    if (!pty) {
        return ENXIO;
    }
    collect(pty, false);
    set_termios(pty, termios, false);
    unlock_pty(broker, pty);
    return 0;
}
