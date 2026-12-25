#include "broker/state.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

enum {
    PROCESS_ID_MAX = 99999,
    PROCESS_INIT = 1,
};

process *process_find(darwin_broker *broker, pid_t id) {
    return id > 0 ? broker_map_get(&broker->processes_by_id, (uint64_t)(uint32_t)id) : nullptr;
}

static pid_t allocate_id(darwin_broker *broker) {
    for (;;) {
        pid_t id = broker->last_process = broker->last_process % (PROCESS_ID_MAX - 1) + 1;
        if (id == PROCESS_INIT || process_find(broker, id)) {
            continue;
        }
        bool used = false;
        process *item;
        TAILQ_FOREACH(item, &broker->processes, entry) {
            if (item->group == id || item->session == id) {
                used = true;
                break;
            }
        }
        if (!used) {
            return id;
        }
    }
}

process *process_create(darwin_broker *broker, const process *parent) {
    process *item = calloc(1, sizeof(*item));
    item->id = allocate_id(broker);
    if (parent) {
        item->parent = parent->id;
        item->group = parent->group;
        item->session = parent->session;
        item->pty = parent->pty;
        item->signals = parent->signals;
    } else {
        item->parent = PROCESS_INIT;
        item->group = item->session = item->id;
        item->hosted = true;
    }
    TAILQ_INSERT_TAIL(&broker->processes, item, entry);
    broker_map_put(&broker->processes_by_id, (uint64_t)(uint32_t)item->id, item);
    return item;
}

void process_remove(darwin_broker *broker, process *process) {
    watch *item, *next;
    TAILQ_FOREACH_SAFE(item, &broker->watches, entry, next) {
        if (item->target == process->id) {
            TAILQ_REMOVE(&broker->watches, item, entry);
            broker_right_release(&item->port);
            free(item);
        }
    }
    if (process->state == PROCESS_STOPPED) {
        --broker->stopped_processes;
    }
    broker_map_remove(&broker->processes_by_id, (uint64_t)(uint32_t)process->id);
    TAILQ_REMOVE(&broker->processes, process, entry);
    broker->dirty |= BROKER_DIRTY_WORKERS;
    free(process);
}

static bool send_event(mach_port_t port, const darwin_event *event) {
    broker_message message = {.kind = BROKER_EVENT, .data = event, .size = sizeof(*event)};
    broker_destination destination = {.port = port, .type = MACH_MSG_TYPE_COPY_SEND};
    return broker_send(destination, &message) == KERN_SUCCESS;
}

void process_send_group(process *process) {
    if (process->worker && process->worker->events) {
        darwin_event event = {
            .kind = DARWIN_EVENT_GROUP,
            .group = {.parent = process->parent,
                      .group = process->group,
                      .session = process->session,
                      .pty = process->pty},
        };
        send_event(process->worker->events, &event);
    }
}

static bool is_stop_signal(int signal) {
    return signal == SIGSTOP || signal == SIGTSTP || signal == SIGTTIN || signal == SIGTTOU;
}

static void notify_parent(darwin_broker *broker, process *child, int code, int status);

static void mark_stopped(darwin_broker *broker, process *process, int signal) {
    if (process->state != PROCESS_STOPPED) {
        process->state = PROCESS_STOPPED;
        ++broker->stopped_processes;
    }
    process->status = W_STOPCODE(signal);
    process->stop_pending = true;
    process->continue_pending = false;
    broker->dirty |= BROKER_DIRTY_WAITERS;
    notify_parent(broker, process, CLD_STOPPED, signal);
}

static void deliver(darwin_broker *broker, process *process, const darwin_event *event) {
    int signal = event->signal.number;
    if (process->state == PROCESS_ZOMBIE) {
        return;
    }
    if (signal == SIGCONT) {
        process->held &= ~(sigmask(SIGSTOP) | sigmask(SIGTSTP) | sigmask(SIGTTIN) | sigmask(SIGTTOU));
    } else if (is_stop_signal(signal)) {
        process->held &= ~sigmask(SIGCONT);
    }
    if (signal == SIGKILL && process->worker) {
        worker_kill(broker, process->worker);
        return;
    }
    if (process->holding || !process->worker) {
        process->held |= sigmask(signal);
        process->held_events[signal] = *event;
        return;
    }
    if (signal == SIGCONT) {
        process->continue_sequence = event->signal.sequence;
        if (process->state == PROCESS_STOPPED) {
            process->state = PROCESS_RUNNING;
            --broker->stopped_processes;
            process->stop_pending = false;
            process->continue_pending = true;
            broker->dirty |= BROKER_DIRTY_WAITERS;
            notify_parent(broker, process, CLD_CONTINUED, SIGCONT);
        }
        waiter *item;
        TAILQ_FOREACH(item, &broker->waiters, entry) {
            if (item->process == process) {
                item->parked = false;
                broker->dirty |= BROKER_DIRTY_WAITERS;
            }
        }
    } else if (signal == SIGSTOP) {
        if (process->state == PROCESS_RUNNING) {
            mark_stopped(broker, process, signal);
        }
    } else if (is_stop_signal(signal) && !((process->signals.caught | process->signals.ignored) & sigmask(signal)) &&
               group_orphaned(broker, process->group)) {
        return;
    }
    send_event(process->worker->events, event);
}

void process_signal(darwin_broker *broker, process *process, int signal, pid_t sender) {
    darwin_event event = {
        .kind = DARWIN_EVENT_SIGNAL,
        .signal = {.sequence = ++broker->sequence, .number = signal, .code = SI_USER, .sender = sender},
    };
    deliver(broker, process, &event);
}

static void notify_parent(darwin_broker *broker, process *child, int code, int status) {
    process *parent = process_find(broker, child->parent);
    if (!parent || (parent->signals.no_child_stop && (code == CLD_STOPPED || code == CLD_CONTINUED))) {
        return;
    }
    darwin_event event = {
        .kind = DARWIN_EVENT_SIGNAL,
        .signal =
            {.sequence = ++broker->sequence, .number = SIGCHLD, .code = code, .sender = child->id, .status = status},
    };
    deliver(broker, parent, &event);
}

void process_release_signals(darwin_broker *broker, process *process) {
    uint32_t held = process->held;
    process->held = 0;
    for (int signal = 1; signal < NSIG; ++signal) {
        if (held & sigmask(signal)) {
            darwin_event event = process->held_events[signal];
            deliver(broker, process, &event);
        }
    }
}

bool group_signal(darwin_broker *broker, pid_t group, int signal, pid_t sender) {
    bool found = false;
    process *item;
    TAILQ_FOREACH(item, &broker->processes, entry) {
        if (item->group == group && item->state != PROCESS_ZOMBIE) {
            found = true;
            if (signal) {
                process_signal(broker, item, signal, sender);
            }
        }
    }
    return found;
}

bool group_orphaned(darwin_broker *broker, pid_t group) {
    process *item;
    TAILQ_FOREACH(item, &broker->processes, entry) {
        if (item->group != group || item->state == PROCESS_ZOMBIE) {
            continue;
        }
        process *parent = process_find(broker, item->parent);
        if (parent && parent->state != PROCESS_ZOMBIE && parent->session == item->session && parent->group != group) {
            return false;
        }
    }
    return true;
}

void watches_drop(darwin_broker *broker, const process *owner, mach_port_t port) {
    watch *item, *next;
    TAILQ_FOREACH_SAFE(item, &broker->watches, entry, next) {
        if (owner ? item->owner == owner : item->port == port) {
            TAILQ_REMOVE(&broker->watches, item, entry);
            broker_right_release(&item->port);
            free(item);
        }
    }
}

static bool watch_fire(const watch *watch, uint32_t flags, int64_t data) {
    uint32_t triggered = watch->flags & flags;
    if (!triggered) {
        return false;
    }
    darwin_event event = {
        .kind = DARWIN_EVENT_WATCH,
        .watch = {.id = watch->id,
                  .process = watch->target,
                  .flags = triggered,
                  .data = triggered & NOTE_EXITSTATUS ? data : 0},
    };
    send_event(watch->port, &event);
    return true;
}

void watches_fire(darwin_broker *broker, process *process, uint32_t flags, int64_t data) {
    watch *item;
    TAILQ_FOREACH(item, &broker->watches, entry) {
        if (item->target == process->id) {
            watch_fire(item, flags, data);
        }
    }
}

static void add_watch(darwin_broker *broker, process *owner, broker_message *message, request *request) {
    const broker_watch *options = message->data;
    process *target = process_find(broker, options->process);
    if (!target) {
        broker_reply(request, ESRCH, nullptr, 0);
        return;
    }
    watch *item;
    TAILQ_FOREACH(item, &broker->watches, entry) {
        if (item->owner == owner && item->id == options->id) {
            break;
        }
    }
    if (!item) {
        item = calloc(1, sizeof(*item));
        TAILQ_INSERT_TAIL(&broker->watches, item, entry);
    }
    broker_right_release(&item->port);
    item->owner = owner;
    item->id = options->id;
    item->target = options->process;
    item->flags = options->flags;
    item->port = message->ports[0];
    message->ports[0] = MACH_PORT_NULL;
    broker_watch_death(broker, item->port);
    broker_reply(request, 0, nullptr, 0);
    if (target->state == PROCESS_ZOMBIE) {
        watch_fire(item, NOTE_EXIT | NOTE_EXITSTATUS, target->status);
    }
}

static int remove_watch(darwin_broker *broker, const process *owner, uint64_t id) {
    watch *item;
    TAILQ_FOREACH(item, &broker->watches, entry) {
        if (item->owner == owner && item->id == id) {
            TAILQ_REMOVE(&broker->watches, item, entry);
            broker_right_release(&item->port);
            free(item);
            return 0;
        }
    }
    return ENOENT;
}

void process_exit(darwin_broker *broker, process *process, int status) {
    struct process *item, *next;
    pid_t *groups = nullptr;
    size_t group_count = 0;
    if (broker->stopped_processes > 0) {
        groups = calloc(broker->stopped_processes, sizeof(pid_t));
        TAILQ_FOREACH(item, &broker->processes, entry) {
            if (item->state == PROCESS_STOPPED && item != process &&
                (item->group == process->group || item->parent == process->id) &&
                !group_orphaned(broker, item->group)) {
                groups[group_count++] = item->group;
            }
        }
    }
    waiters_drop(broker, process);
    claims_cancel(broker, process);
    watches_drop(broker, process, MACH_PORT_NULL);
    if (process->state == PROCESS_STOPPED) {
        --broker->stopped_processes;
    }
    process->state = PROCESS_ZOMBIE;
    broker->dirty |= BROKER_DIRTY_WAITERS | BROKER_DIRTY_PTYS | BROKER_DIRTY_WORKERS;
    broker_callback(broker, CALLBACK_PROCESS_ENDED, (uint64_t)process->id, 0);
    process->status = status;
    process->stop_pending = process->continue_pending = false;
    process->timer_deadline = 0;
    pty *terminal = process->id == process->session ? pty_find(broker, process->pty) : nullptr;
    if (terminal && terminal->session == process->id) {
        pty_revoke(broker, terminal);
    }
    TAILQ_FOREACH_SAFE(item, &broker->processes, entry, next) {
        if (item->parent == process->id) {
            item->parent = PROCESS_INIT;
            if (item->state == PROCESS_ZOMBIE) {
                process_remove(broker, item);
            } else {
                process_send_group(item);
            }
        }
    }
    for (size_t index = 0; index < group_count; ++index) {
        bool repeated = false;
        for (size_t other = 0; other < index; ++other) {
            repeated |= groups[other] == groups[index];
        }
        if (!repeated && group_orphaned(broker, groups[index])) {
            group_signal(broker, groups[index], SIGHUP, 0);
            group_signal(broker, groups[index], SIGCONT, 0);
        }
    }
    free(groups);
    watches_fire(broker, process, NOTE_EXIT | NOTE_EXITSTATUS, status);
    struct process *parent = process_find(broker, process->parent);
    if (parent) {
        bool exited = WIFEXITED(status);
        bool discard = parent->signals.no_child_wait || sigismember(&parent->signals.ignored, SIGCHLD);
        notify_parent(broker, process, exited ? CLD_EXITED : (WCOREDUMP(status) ? CLD_DUMPED : CLD_KILLED),
                      exited ? WEXITSTATUS(status) : WTERMSIG(status));
        if (!discard) {
            return;
        }
    } else if (process->hosted) {
        broker_callback(broker, CALLBACK_EXITED, (uint64_t)process->id, status);
    }
    process_remove(broker, process);
}

waiter *waiter_add(darwin_broker *broker, process *process, waiter_kind kind, request request) {
    waiter *item = calloc(1, sizeof(*item));
    item->kind = kind;
    item->process = process;
    item->request = request;
    TAILQ_INSERT_TAIL(&broker->waiters, item, entry);
    broker->dirty |= BROKER_DIRTY_WAITERS;
    return item;
}

void waiters_drop(darwin_broker *broker, const process *process) {
    waiter *item, *next;
    TAILQ_FOREACH_SAFE(item, &broker->waiters, entry, next) {
        if (item->process == process) {
            TAILQ_REMOVE(&broker->waiters, item, entry);
            broker_right_release(&item->request.reply);
            free(item);
        }
    }
}

void waiters_run(darwin_broker *broker) {
    bool changed;
    do {
        changed = false;
        waiter *item, *next;
        TAILQ_FOREACH_SAFE(item, &broker->waiters, entry, next) {
            if (item->process->state == PROCESS_STOPPED) {
                continue;
            }
            if (item->kind == WAITER_CHILD ? child_waiter_run(broker, item) : pty_waiter_run(broker, item)) {
                TAILQ_REMOVE(&broker->waiters, item, entry);
                broker_right_release(&item->request.reply);
                free(item);
                changed = true;
            }
        }
    } while (changed);
}

bool child_waiter_run(darwin_broker *broker, waiter *waiter) {
    pid_t id = waiter->child.process;
    int options = waiter->child.value;
    bool found = false;
    process *item;
    TAILQ_FOREACH(item, &broker->processes, entry) {
        if (item->parent != waiter->process->id || (id > 0 && item->id != id) ||
            (id == 0 && item->group != waiter->process->group) || (id < -1 && item->group != -id)) {
            continue;
        }
        found = true;
        broker_process_value value = {.process = item->id, .value = item->status};
        if (item->state == PROCESS_ZOMBIE) {
            broker_reply(&waiter->request, 0, &value, sizeof(value));
            process_remove(broker, item);
            return true;
        }
        if (item->stop_pending && (options & WUNTRACED)) {
            item->stop_pending = false;
            broker_reply(&waiter->request, 0, &value, sizeof(value));
            return true;
        }
        if (item->continue_pending && (options & WCONTINUED)) {
            item->continue_pending = false;
            value.value = W_STOPCODE(SIGCONT);
            broker_reply(&waiter->request, 0, &value, sizeof(value));
            return true;
        }
    }
    if (!found || (options & WNOHANG)) {
        broker_process_value value = {};
        broker_reply(&waiter->request, found ? 0 : ECHILD, &value, sizeof(value));
        return true;
    }
    return false;
}

static int send_signal(darwin_broker *broker, const process *sender, pid_t id, int signal) {
    if (signal < 0 || signal >= NSIG) {
        return EINVAL;
    }
    pid_t from = sender ? sender->id : 0;
    if (id > 0) {
        process *target = process_find(broker, id);
        if (!target) {
            return id == PROCESS_INIT ? EPERM : ESRCH;
        }
        if (signal) {
            process_signal(broker, target, signal, from);
        }
        return 0;
    }
    if (id != -1) {
        return group_signal(broker, id ? -id : (sender ? sender->group : 0), signal, from) ? 0 : ESRCH;
    }
    bool found = false;
    process *item;
    TAILQ_FOREACH(item, &broker->processes, entry) {
        if (item != sender && item->state != PROCESS_ZOMBIE) {
            found = true;
            if (signal) {
                process_signal(broker, item, signal, from);
            }
        }
    }
    return found ? 0 : ESRCH;
}

static int set_group(darwin_broker *broker, process *process, pid_t id, pid_t group) {
    struct process *target = id && id != process->id ? process_find(broker, id) : process;
    if (group < 0) {
        return EINVAL;
    }
    if (!target || target->state == PROCESS_ZOMBIE || (target != process && target->parent != process->id)) {
        return ESRCH;
    }
    if (target != process && target->session != process->session) {
        return EPERM;
    }
    if (target != process && target->executed) {
        return EACCES;
    }
    if (target->id == target->session) {
        return EPERM;
    }
    if (group && group != target->id) {
        struct process *item;
        TAILQ_FOREACH(item, &broker->processes, entry) {
            if (item->group == group && item->session == target->session) {
                break;
            }
        }
        if (!item) {
            return EPERM;
        }
    }
    target->group = group ? group : target->id;
    if (target != process) {
        process_send_group(target);
    }
    return 0;
}

static int set_session(darwin_broker *broker, process *process) {
    struct process *item;
    TAILQ_FOREACH(item, &broker->processes, entry) {
        if (item->group == process->id) {
            return EPERM;
        }
    }
    process->group = process->session = process->id;
    process->pty = 0;
    return 0;
}

static void set_timer(process *process, const broker_timer *timer, request *request) {
    uint64_t now = broker_now();
    broker_timer old = {
        .value = process->timer_deadline > now ? (process->timer_deadline - now + NSEC_PER_USEC - 1) / NSEC_PER_USEC
                                               : (process->timer_deadline != 0),
        .interval = process->timer_interval / NSEC_PER_USEC,
    };
    process->timer_deadline = timer->value ? now + timer->value * NSEC_PER_USEC : 0;
    process->timer_interval = timer->interval * NSEC_PER_USEC;
    broker_reply(request, 0, &old, sizeof(old));
}

uint64_t timers_run(darwin_broker *broker, uint64_t now) {
    uint64_t next = UINT64_MAX;
    process *item;
    TAILQ_FOREACH(item, &broker->processes, entry) {
        if (item->timer_deadline && item->timer_deadline <= now) {
            process_signal(broker, item, SIGALRM, 0);
            uint64_t interval = item->timer_interval;
            item->timer_deadline =
                interval ? item->timer_deadline + ((now - item->timer_deadline) / interval + 1) * interval : 0;
        }
        if (item->timer_deadline && item->timer_deadline < next) {
            next = item->timer_deadline;
        }
    }
    waiter *waiter;
    TAILQ_FOREACH(waiter, &broker->waiters, entry) {
        if (waiter->deadline && !waiter->parked && waiter->process->state != PROCESS_STOPPED &&
            waiter->deadline < next) {
            next = waiter->deadline;
        }
    }
    uint64_t trim_next = workers_trim(broker, now);
    if (trim_next < next) {
        next = trim_next;
    }
    return next;
}

static void begin_claim(darwin_broker *broker, process *process, broker_message *message, request request) {
    darwin_assignment_kind kind = message->kind == BROKER_FORK    ? DARWIN_ASSIGNMENT_FORK
                                  : message->kind == BROKER_SPAWN ? DARWIN_ASSIGNMENT_SPAWN
                                                                  : DARWIN_ASSIGNMENT_EXEC;
    struct process *target = process;
    if (kind == DARWIN_ASSIGNMENT_EXEC) {
        process->holding = true;
    } else {
        target = process_create(broker, process);
    }
    claim_create(broker, kind, process, target, request, message->data, message->size, message->ports,
                 message->port_count);
    message->port_count = 0;
}

static void sign(darwin_broker *broker, worker *requester, const broker_message *message, request request) {
    if (message->size < sizeof(broker_sign_prepare) || message->port_count < 1) {
        broker_reply(&request, EINVAL, nullptr, 0);
        return;
    }
    broker_sign_prepare options;
    memcpy(&options, message->data, sizeof(options));
    if (!broker->options.sign) {
        image_key key = {
            .kind = IMAGE_KEY_STAT,
            .stat =
                {
                    .dev = options.dev,
                    .ino = options.ino,
                    .file_size = options.file_size,
                    .mtime_sec = options.mtime_sec,
                    .mtime_nsec = options.mtime_nsec,
                    .ctime_sec = options.ctime_sec,
                    .ctime_nsec = options.ctime_nsec,
                    .slice_offset = options.offset,
                    .slice_size = options.size,
                },
        };
        broker_sign_reply reply_data = {};
        if (options.vmsize) {
            slots_acquire(broker, requester, &key, options.vmsize, &reply_data.image_id, &reply_data.slot_base,
                          &reply_data.slot_size);
        }
        broker_reply(&request, 0, &reply_data, sizeof(reply_data));
        return;
    }
    int source = fileport_makefd(message->ports[0]);
    if (source < 0) {
        broker_reply(&request, errno, nullptr, 0);
        return;
    }
    typeof(broker->options.sign) prepare = broker->options.sign;
    void *context = broker->options.context;
    uint64_t worker_id = requester->id;
    dispatch_group_async(broker->requests, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        struct request reply = request;
        int fd = -1;
        uint8_t digest[32] = {};
        char *text = nullptr;
        int error = prepare(context, source, options.offset, options.size, &fd, digest, &text);
        close(source);
        mach_port_t port = MACH_PORT_NULL;
        broker_sign_reply reply_data = {};
        if (!error) {
            image_key key = {.kind = IMAGE_KEY_SHA256};
            memcpy(key.sha256, digest, sizeof(digest));
            uint64_t signed_vmsize = 0;
            bool cached = false;
            pthread_mutex_lock(&broker->lock);
            worker *item = broker->stopping ? nullptr : worker_find(broker, worker_id);
            if (!item) {
                error = ECANCELED;
            } else {
                cached = slots_cached_vmsize(broker, &key, &signed_vmsize);
                if (cached) {
                    uint64_t required = options.vmsize > signed_vmsize ? options.vmsize : signed_vmsize;
                    if (required) {
                        slots_acquire(broker, item, &key, required, &reply_data.image_id, &reply_data.slot_base,
                                      &reply_data.slot_size);
                        if (reply_data.image_id) {
                            slots_set_signed_vmsize(broker, reply_data.image_id, signed_vmsize);
                        }
                    }
                }
            }
            pthread_mutex_unlock(&broker->lock);
            if (!error && !cached) {
                signed_vmsize = slots_macho_vmsize(fd);
                uint64_t required = options.vmsize > signed_vmsize ? options.vmsize : signed_vmsize;
                pthread_mutex_lock(&broker->lock);
                item = broker->stopping ? nullptr : worker_find(broker, worker_id);
                if (!item) {
                    error = ECANCELED;
                } else if (required) {
                    slots_acquire(broker, item, &key, required, &reply_data.image_id, &reply_data.slot_base,
                                  &reply_data.slot_size);
                    if (reply_data.image_id) {
                        slots_set_signed_vmsize(broker, reply_data.image_id, signed_vmsize);
                    }
                }
                pthread_mutex_unlock(&broker->lock);
            }
            if (!error) {
                error = fileport_makeport(fd, &port) < 0 ? errno : 0;
            }
            close(fd);
        }
        if (!error) {
            broker_message answer = {
                .error = 0,
                .data = &reply_data,
                .size = sizeof(reply_data),
                .ports = &port,
                .port_count = 1,
            };
            if (!reply.reply) {
                broker_right_release(&port);
            } else {
                broker_reply_message(&reply, answer, MACH_MSG_TYPE_MOVE_SEND);
            }
        } else {
            broker_right_release(&port);
            broker_message answer = {.error = error};
            broker_message_add_text(&answer, text);
            broker_reply_message(&reply, answer, 0);
        }
        free(text);
    });
}

static void enable_jit(darwin_broker *broker, const worker *requester, const broker_message *message, request request) {
    typeof(broker->options.enable_jit) enable = broker->options.enable_jit;
    if (!enable) {
        broker_reply(&request, ENOTSUP, nullptr, 0);
        return;
    }
    void *context = broker->options.context;
    pid_t pid = requester->identity.pid;
    size_t count = message->size / sizeof(struct mach_vm_range);
    struct mach_vm_range *memory = calloc(count, sizeof(*memory));
    memcpy(memory, message->data, count * sizeof(*memory));
    dispatch_group_async(broker->requests, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        struct request reply = request;
        char *text = nullptr;
        broker_message answer = {.error = enable(context, pid, memory, count, &text)};
        broker_message_add_text(&answer, text);
        broker_reply_message(&reply, answer, 0);
        free(text);
        free(memory);
    });
}

void process_message(darwin_broker *broker, worker *requester, process *process, broker_message *message) {
    request request = {message->reply, message->request};
    message->reply = MACH_PORT_NULL;
    const broker_process_value *value = message->data;
    switch (message->kind) {
    case BROKER_FORK:
    case BROKER_SPAWN:
    case BROKER_EXEC_PREPARE:
        begin_claim(broker, process, message, request);
        return;
    case BROKER_EXEC_COMMIT:
        claim_commit(broker, process, &request);
        return;
    case BROKER_EXECUTED: {
        char *name = broker_message_copy_text(message, sizeof(process->signals));
        worker_count_usage(broker, process->worker);
        strlcpy(process->name, name ?: "", sizeof(process->name));
        free(name);
        process->executed = true;
        if (message->size >= sizeof(process->signals)) {
            memcpy(&process->signals, message->data, sizeof(process->signals));
        } else {
            process->signals.caught = 0;
        }
        broker_reply(&request, 0, nullptr, 0);
        watches_fire(broker, process, NOTE_EXEC, 0);
        return;
    }
    case BROKER_EXIT: {
        const broker_exit *exited = message->data;
        worker *worker = process->worker;
        worker_count_usage(broker, worker);
        process->worker = nullptr;
        process_exit(broker, process, exited->status);
        worker_leave(broker, worker, &request, exited->clean);
        return;
    }
    case BROKER_CANCEL: {
        waiter *item;
        TAILQ_FOREACH(item, &broker->waiters, entry) {
            if (item->process == process && item->request.id == message->request) {
                broker_reply(&item->request, EINTR, nullptr, 0);
                TAILQ_REMOVE(&broker->waiters, item, entry);
                free(item);
                return;
            }
        }
        return;
    }
    case BROKER_WAIT:
        waiter_add(broker, process, WAITER_CHILD, request)->child = *value;
        return;
    case BROKER_KILL:
        broker_reply(&request, send_signal(broker, process, value->process, value->value), nullptr, 0);
        return;
    case BROKER_SET_GROUP:
        broker_reply(&request, set_group(broker, process, value->process, value->value), nullptr, 0);
        return;
    case BROKER_SET_SESSION: {
        int error = set_session(broker, process);
        broker_reply(&request, error, &process->id, sizeof(process->id));
        return;
    }
    case BROKER_PROCESS_INFO: {
        struct process *item = value->process ? process_find(broker, value->process) : process;
        darwin_process_info info = {};
        if (item) {
            struct pty *terminal = item->pty ? pty_find(broker, item->pty) : nullptr;
            info = (darwin_process_info){
                .process = item->id,
                .parent = item->parent,
                .group = item->group,
                .session = item->session,
                .pty = item->pty,
                .foreground = terminal ? terminal->foreground : 0,
                .stopped = item->state == PROCESS_STOPPED,
                .zombie = item->state == PROCESS_ZOMBIE,
            };
        }
        broker_reply(&request, item ? 0 : ESRCH, &info, sizeof(info));
        return;
    }
    case BROKER_SIGNAL_STATE:
        memcpy(&process->signals, message->data, sizeof(process->signals));
        broker_reply(&request, 0, nullptr, 0);
        return;
    case BROKER_STOPPED: {
        const broker_stopped *stopped = message->data;
        if (process->state == PROCESS_RUNNING && stopped->sequence > process->continue_sequence) {
            if (stopped->signal != SIGSTOP && group_orphaned(broker, process->group)) {
                process_signal(broker, process, SIGCONT, 0);
            } else {
                mark_stopped(broker, process, stopped->signal);
            }
        }
        return;
    }
    case BROKER_SET_TIMER:
        set_timer(process, message->data, &request);
        return;
    case BROKER_WATCH_PROC:
        add_watch(broker, process, message, &request);
        return;
    case BROKER_UNWATCH_PROC: {
        const broker_watch *options = message->data;
        broker_reply(&request, remove_watch(broker, process, options->id), nullptr, 0);
        return;
    }
    case BROKER_SIGN_PREPARE:
        sign(broker, requester, message, request);
        return;
    case BROKER_JIT_AVAILABLE: {
        bool available = broker->options.jit_available && broker->options.jit_available(broker->options.context);
        broker_reply(&request, 0, &available, sizeof(available));
        return;
    }
    case BROKER_ENABLE_JIT:
        enable_jit(broker, requester, message, request);
        return;
    default:
        message->reply = request.reply;
        pty_message(broker, process, message);
    }
}

int darwin_broker_spawn(darwin_broker *broker, const darwin_payload *payload, uint32_t pty, pid_t *process_out) {
    pthread_mutex_lock(&broker->lock);
    struct pty *terminal = pty ? pty_find(broker, pty) : nullptr;
    int error = pty && !terminal ? ENXIO : terminal && terminal->session ? EPERM : 0;
    if (!error) {
        process *process = process_create(broker, nullptr);
        if (terminal) {
            pty_attach(broker, terminal, process);
        }
        for (size_t index = 0; index < payload->port_count; ++index) {
            mach_port_mod_refs(mach_task_self(), payload->ports[index], MACH_PORT_RIGHT_SEND, 1);
        }
        claim_create(broker, DARWIN_ASSIGNMENT_SPAWN, nullptr, process, (request){}, payload->data, payload->size,
                     payload->ports, payload->port_count);
        *process_out = process->id;
        broker_wake(broker);
    }
    pthread_mutex_unlock(&broker->lock);
    return error;
}

pid_t darwin_broker_process_of_worker(darwin_broker *broker, pid_t pid) {
    pthread_mutex_lock(&broker->lock);
    pid_t found = 0;
    process *item;
    TAILQ_FOREACH(item, &broker->processes, entry) {
        if (item->worker && item->worker->identity.pid == pid) {
            found = item->id;
            break;
        }
    }
    pthread_mutex_unlock(&broker->lock);
    return found;
}

int darwin_broker_kill(darwin_broker *broker, pid_t process, int signal) {
    pthread_mutex_lock(&broker->lock);
    int error = send_signal(broker, nullptr, process, signal);
    broker->dirty |= BROKER_DIRTY_WAITERS | BROKER_DIRTY_WORKERS;
    broker_wake(broker);
    pthread_mutex_unlock(&broker->lock);
    return error;
}

void darwin_broker_worker_ended(darwin_broker *broker, uint64_t id, const char *reason) {
    pthread_mutex_lock(&broker->lock);
    worker *worker = worker_find(broker, id);
    if (worker) {
        worker_ended(broker, worker, reason);
        broker_wake(broker);
    }
    pthread_mutex_unlock(&broker->lock);
}
