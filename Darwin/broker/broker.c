#include "broker/state.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <time.h>
#include <unistd.h>

uint64_t broker_now(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void map_grow(broker_map *map) {
    size_t capacity = map->capacity ? map->capacity * 2 : 32;
    broker_map_entry *entries = calloc(capacity, sizeof(*entries));
    size_t mask = capacity - 1;
    for (size_t index = 0; index < map->capacity; ++index) {
        if (!map->entries[index].value) {
            continue;
        }
        size_t slot = broker_hash_u64(map->entries[index].key) & mask;
        while (entries[slot].value) {
            slot = (slot + 1) & mask;
        }
        entries[slot] = map->entries[index];
    }
    free(map->entries);
    map->entries = entries;
    map->capacity = capacity;
}

void broker_map_put(broker_map *map, uint64_t key, void *value) {
    if ((map->count + 1) * 2 > map->capacity) {
        map_grow(map);
    }
    size_t mask = map->capacity - 1;
    size_t index = broker_hash_u64(key) & mask;
    while (map->entries[index].value) {
        if (map->entries[index].key == key) {
            map->entries[index].value = value;
            return;
        }
        index = (index + 1) & mask;
    }
    map->entries[index] = (broker_map_entry){.key = key, .value = value};
    ++map->count;
}

void broker_map_remove(broker_map *map, uint64_t key) {
    if (!map->capacity) {
        return;
    }
    size_t mask = map->capacity - 1;
    size_t index = broker_hash_u64(key) & mask;
    while (map->entries[index].value) {
        if (map->entries[index].key == key) {
            size_t hole = index;
            for (size_t next = (hole + 1) & mask; map->entries[next].value; next = (next + 1) & mask) {
                size_t ideal = broker_hash_u64(map->entries[next].key) & mask;
                if (((next - ideal) & mask) >= ((next - hole) & mask)) {
                    map->entries[hole] = map->entries[next];
                    hole = next;
                }
            }
            map->entries[hole] = (broker_map_entry){};
            --map->count;
            return;
        }
        index = (index + 1) & mask;
    }
}

void broker_map_free(broker_map *map) {
    free(map->entries);
    *map = (broker_map){};
}

void broker_wake(darwin_broker *broker) {
    struct kevent change;
    EV_SET(&change, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    kevent(broker->queue, &change, 1, nullptr, 0, nullptr);
}

callback *broker_callback(darwin_broker *broker, callback_kind kind, uint64_t id, int value) {
    callback *item = calloc(1, sizeof(*item));
    item->kind = kind;
    item->id = id;
    if (kind == CALLBACK_PROCESS_ENDED) {
        process *ended = process_find(broker, (pid_t)id);
        value = ended && ended->registry_slot ? (int)(ended->registry_slot - 1) : -1;
    }
    item->value = value;
    STAILQ_INSERT_TAIL(&broker->callbacks, item, entry);
    return item;
}

static void callback_free(callback *item) {
    free(item->message);
    free(item->pages);
    free(item);
}

bool broker_reply_message(request *request, broker_message message, mach_msg_type_name_t port_type) {
    if (!request->reply) {
        return false;
    }
    message.kind = BROKER_REPLY;
    message.request = request->id;
    broker_destination destination = {
        .port = request->reply, .type = MACH_MSG_TYPE_MOVE_SEND_ONCE, .port_type = port_type};
    request->reply = MACH_PORT_NULL;
    return broker_send(destination, &message) == KERN_SUCCESS;
}

void broker_reply(request *request, int error, const void *data, size_t size) {
    broker_reply_message(request, (broker_message){.error = error, .data = data, .size = size}, 0);
}

mach_port_t broker_port_create(darwin_broker *broker) {
    mach_port_t port;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) != KERN_SUCCESS) {
        return MACH_PORT_NULL;
    }
    mach_port_limits_t limits = {.mpl_qlimit = MACH_PORT_QLIMIT_LARGE};
    mach_port_set_attributes(mach_task_self(), port, MACH_PORT_LIMITS_INFO, (mach_port_info_t)&limits,
                             MACH_PORT_LIMITS_INFO_COUNT);
    mach_port_insert_member(mach_task_self(), port, broker->set);
    return port;
}

void broker_port_destroy(mach_port_t *port) {
    if (*port) {
        mach_port_mod_refs(mach_task_self(), *port, MACH_PORT_RIGHT_RECEIVE, -1);
        *port = MACH_PORT_NULL;
    }
}

void broker_right_release(mach_port_t *port) {
    if (MACH_PORT_VALID(*port)) {
        mach_port_deallocate(mach_task_self(), *port);
    }
    *port = MACH_PORT_NULL;
}

void broker_watch_death(darwin_broker *broker, mach_port_t port) {
    mach_port_t previous = MACH_PORT_NULL;
    mach_port_request_notification(mach_task_self(), port, MACH_NOTIFY_DEAD_NAME, 1, broker->notifications,
                                   MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous);
    broker_right_release(&previous);
}

static void port_died(darwin_broker *broker, mach_port_t port) {
    watches_drop(broker, nullptr, port);
    worker *item = broker_map_get(&broker->workers_by_port, port);
    if (!item) {
        return;
    }
    if (item->control == port) {
        worker_ended(broker, item, nullptr);
    } else if (item->events == port) {
        worker_kill(broker, item);
        worker_ended(broker, item, nullptr);
    }
}

// What a worker needs while it puts the image of a process in place.
static bool allowed_early(mach_msg_id_t kind) {
    return kind == BROKER_FS_ATTACH || kind == BROKER_SIGN_PREPARE || kind == BROKER_JIT_AVAILABLE ||
           kind == BROKER_USE_JIT || kind == BROKER_SET_GROUP || kind == BROKER_SET_SESSION ||
           kind == BROKER_PROCESS_INFO || kind == BROKER_PTY_IDENTIFY || kind == BROKER_PTY_MODE;
}

static void receive(darwin_broker *broker, broker_packet *packet) {
    broker_message *message = &packet->message;
    if (message->local == broker->notifications) {
        if (message->kind == MACH_NOTIFY_DEAD_NAME) {
            port_died(broker, message->reply);
        }
        broker_right_release(&message->reply);
        return;
    }
    worker *item = broker_map_get(&broker->workers_by_port, message->local);
    if (item) {
        if (item->channel == message->local) {
            worker_message(broker, item, message);
        } else if (item->port == message->local) {
            if (message->kind == BROKER_BEGIN) {
                item->begun = true;
            } else if (item->claim && (message->kind == BROKER_READY || message->kind == BROKER_FAIL)) {
                claim_ready(broker, item, message);
            } else if (item->claim && allowed_early(message->kind)) {
                process_message(broker, item, item->claim->process, message);
            } else if (item->process && item->process->worker == item) {
                if (message->kind == BROKER_EXIT && message->size >= sizeof(broker_exit) &&
                    !((const broker_exit *)message->data)->clean) {
                    item->process->registry_slot = 0;
                }
                process_message(broker, item, item->process, message);
            }
        }
    }
    broker_right_release(&message->reply);
    for (size_t index = 0; index < message->port_count; ++index) {
        broker_right_release(&message->ports[index]);
    }
}

static void update(darwin_broker *broker) {
    while (broker->dirty) {
        uint32_t dirty = broker->dirty;
        broker->dirty = 0;
        if (dirty & BROKER_DIRTY_WAITERS) {
            waiters_run(broker);
        }
        if ((dirty | broker->dirty) & BROKER_DIRTY_PTYS) {
            broker->dirty &= ~BROKER_DIRTY_PTYS;
            ptys_update(broker);
        }
        if ((dirty | broker->dirty) & BROKER_DIRTY_WORKERS) {
            broker->dirty &= ~BROKER_DIRTY_WORKERS;
            workers_replenish(broker);
        }
    }
}

static void run_callback(darwin_broker *broker, callback *item) {
    const darwin_broker_callbacks *callbacks = &broker->options.callbacks;
    void *context = broker->options.context;
    switch (item->kind) {
    case CALLBACK_LAUNCH:
        callbacks->worker_launch(context, item->id, item->port);
        break;
    case CALLBACK_KILL:
        callbacks->worker_kill(context, item->id);
        break;
    case CALLBACK_ENDED:
        callbacks->worker_ended(context, item->id);
        break;
    case CALLBACK_FS_WORKER_ENDED:
        broker->options.fs_worker_ended(context, item->id);
        break;
    case CALLBACK_STARTED:
        callbacks->process_started(context, (pid_t)item->id, item->value, item->message);
        break;
    case CALLBACK_PROCESS_ENDED:
        broker->ended_slot = item->value;
        callbacks->process_ended(context, (pid_t)item->id);
        broker->ended_slot = -1;
        break;
    case CALLBACK_EXITED:
        callbacks->process_exited(context, (pid_t)item->id, item->value);
        break;
    case CALLBACK_PTY:
        callbacks->pty_changed(context, (uint32_t)item->id, (darwin_pty_event)item->value);
        break;
    case CALLBACK_DEBUG:
        callbacks->worker_debug(context, item->id, item->pid, (darwin_debug_reason)item->value);
        break;
    case CALLBACK_PREPARE_PAGES:
        callbacks->worker_prepare_pages(context, item->id, item->pid, item->pages, item->page_count);
        break;
    }
}

static void *serve(void *context) {
    pthread_setname_np("darwin-broker");
    darwin_broker *broker = context;
    broker_packet *packet = malloc(sizeof(*packet));
    struct kevent events[64];
    int count = 0;
    pthread_mutex_lock(&broker->lock);
    for (;;) {
        bool has_machport = false;
        for (int index = 0; index < count; ++index) {
            if (events[index].filter == EVFILT_MACHPORT) {
                has_machport = true;
            }
        }
        if (has_machport) {
            for (int received = 0; received < 64; ++received) {
                if (broker_receive(broker->set, MACH_RCV_TIMEOUT, packet) != MACH_MSG_SUCCESS) {
                    break;
                }
                receive(broker, packet);
                broker_packet_dispose(packet);
            }
        }
        for (int index = 0; index < count; ++index) {
            if (events[index].filter != EVFILT_MACHPORT && events[index].filter != EVFILT_USER) {
                bool closed = events[index].filter == EVFILT_WRITE;
                if (!closed || (events[index].flags & EV_EOF)) {
                    pty_event(broker, (uint32_t)(uintptr_t)events[index].udata, closed);
                }
            }
        }
        if (count == 0 && !TAILQ_EMPTY(&broker->waiters)) {
            broker->dirty |= BROKER_DIRTY_WAITERS;
        }
        update(broker);
        uint64_t now = broker_now();
        uint64_t deadline = timers_run(broker, now);
        if (broker->dirty) {
            update(broker);
        }
        callback *item;
        while ((item = STAILQ_FIRST(&broker->callbacks))) {
            STAILQ_REMOVE_HEAD(&broker->callbacks, entry);
            pthread_mutex_unlock(&broker->lock);
            run_callback(broker, item);
            callback_free(item);
            pthread_mutex_lock(&broker->lock);
        }
        if (broker->stopping) {
            break;
        }
        now = broker_now();
        struct timespec timeout = {};
        if (deadline > now) {
            timeout.tv_sec = (time_t)((deadline - now) / NSEC_PER_SEC);
            timeout.tv_nsec = (long)((deadline - now) % NSEC_PER_SEC);
        }
        pthread_mutex_unlock(&broker->lock);
        count = kevent(broker->queue, nullptr, 0, events, sizeof(events) / sizeof(*events),
                       deadline == UINT64_MAX ? nullptr : &timeout);
        pthread_mutex_lock(&broker->lock);
    }
    pthread_mutex_unlock(&broker->lock);
    free(packet);
    return nullptr;
}

static void destroy(darwin_broker *broker) {
    broker_right_release(&broker->service_port);
    broker_map_free(&broker->workers_by_id);
    broker_map_free(&broker->workers_by_port);
    broker_map_free(&broker->processes_by_id);
    broker_map_free(&broker->slots_by_id);
    free(broker->slots_by_key);
    broker_map_free(&broker->ptys_by_id);
    broker_map_free(&broker->endpoints_by_id);
    jit_records_free(broker);
    free(broker->endpoints_by_stat);
    dispatch_release(broker->requests);
    pthread_mutex_destroy(&broker->lock);
    free((void *)broker->options.worker_data);
    free(broker);
}

int darwin_broker_create(const darwin_broker_options *options, darwin_broker **broker_out) {
    darwin_broker *broker = calloc(1, sizeof(*broker));
    broker->options = *options;
    void *worker_data = malloc(options->worker_data_size);
    if (options->worker_data_size) {
        memcpy(worker_data, options->worker_data, options->worker_data_size);
    }
    broker->options.worker_data = worker_data;
    broker->requests = dispatch_group_create();
    pthread_mutex_init(&broker->lock, nullptr);
    TAILQ_INIT(&broker->workers);
    TAILQ_INIT(&broker->image_slots);
    TAILQ_INIT(&broker->claims);
    TAILQ_INIT(&broker->processes);
    TAILQ_INIT(&broker->watches);
    TAILQ_INIT(&broker->waiters);
    TAILQ_INIT(&broker->ptys);
    STAILQ_INIT(&broker->callbacks);
    broker->dirty = BROKER_DIRTY_ALL;
    broker->last_process = 1;
    broker->idle_target = options->idle_workers;
    broker->ended_slot = -1;
    broker->queue = -1;
    jit_records_load(broker);
    int error = 0;
    if (MACH_PORT_VALID(options->service_port)) {
        if (mach_port_mod_refs(mach_task_self(), options->service_port, MACH_PORT_RIGHT_SEND, 1) != KERN_SUCCESS) {
            error = EINVAL;
            goto fail;
        }
        broker->service_port = options->service_port;
    }
    broker->queue = kqueue();
    if (broker->queue < 0) {
        error = errno;
        goto fail;
    }
    fcntl(broker->queue, F_SETFD, FD_CLOEXEC);
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &broker->set) != KERN_SUCCESS) {
        error = ENOMEM;
        goto fail;
    }
    broker->notifications = broker_port_create(broker);
    struct kevent changes[2];
    EV_SET(&changes[0], broker->set, EVFILT_MACHPORT, EV_ADD, 0, 0, nullptr);
    EV_SET(&changes[1], 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    if (!broker->notifications) {
        error = ENOMEM;
    } else if (kevent(broker->queue, changes, 2, nullptr, 0, nullptr) < 0) {
        error = errno;
    } else {
        error = pthread_create(&broker->thread, nullptr, serve, broker);
    }
    if (!error) {
        *broker_out = broker;
        return 0;
    }
fail:
    broker_port_destroy(&broker->notifications);
    if (broker->set) {
        mach_port_mod_refs(mach_task_self(), broker->set, MACH_PORT_RIGHT_PORT_SET, -1);
    }
    if (broker->queue >= 0) {
        close(broker->queue);
    }
    destroy(broker);
    return error;
}

void darwin_broker_destroy(darwin_broker *broker) {
    pthread_mutex_lock(&broker->lock);
    broker->stopping = true;
    broker_wake(broker);
    pthread_mutex_unlock(&broker->lock);
    pthread_join(broker->thread, nullptr);
    dispatch_group_wait(broker->requests, DISPATCH_TIME_FOREVER);
    worker *item;
    TAILQ_FOREACH(item, &broker->workers, entry) {
        worker_kill(broker, item);
    }
    callback *callback;
    while ((callback = STAILQ_FIRST(&broker->callbacks))) {
        STAILQ_REMOVE_HEAD(&broker->callbacks, entry);
        if (callback->kind == CALLBACK_KILL || callback->kind == CALLBACK_FS_WORKER_ENDED) {
            run_callback(broker, callback);
        } else {
            broker_right_release(&callback->port);
        }
        callback_free(callback);
    }
    while ((item = TAILQ_FIRST(&broker->workers))) {
        worker_ended(broker, item, nullptr);
    }
    claim *claim;
    while ((claim = TAILQ_FIRST(&broker->claims))) {
        claim_fail(broker, claim, ECANCELED, nullptr);
    }
    process *process;
    while ((process = TAILQ_FIRST(&broker->processes))) {
        process_remove(broker, process);
    }
    ptys_destroy(broker);
    slots_destroy(broker);
    while ((callback = STAILQ_FIRST(&broker->callbacks))) {
        STAILQ_REMOVE_HEAD(&broker->callbacks, entry);
        if (callback->kind == CALLBACK_FS_WORKER_ENDED) {
            run_callback(broker, callback);
        } else {
            broker_right_release(&callback->port);
        }
        callback_free(callback);
    }
    broker_port_destroy(&broker->notifications);
    mach_port_mod_refs(mach_task_self(), broker->set, MACH_PORT_RIGHT_PORT_SET, -1);
    close(broker->queue);
    destroy(broker);
}

int darwin_broker_ended_slot(darwin_broker *broker) {
    return broker->ended_slot;
}
