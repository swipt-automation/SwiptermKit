#include "broker/state.h"

#include "worker/launch.h"

#include <errno.h>
#include <mach/mach_time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

enum : uint64_t {
    WORKER_IDLE_TIMEOUT_NS = 25ULL * NSEC_PER_SEC,
};

enum {
    MAX_LAYOUT_LAUNCHES = 2,
    MAX_LOST_WORKERS = 3,
};

static void worker_account(darwin_broker *broker, const worker *item, int delta) {
    if (item->killed) {
        return;
    }
    if (item->state == WORKER_IDLE) {
        broker->idle_workers_count = (size_t)((ptrdiff_t)broker->idle_workers_count + delta);
    } else if (item->state == WORKER_LAUNCHING) {
        broker->launching_workers_count = (size_t)((ptrdiff_t)broker->launching_workers_count + delta);
    } else if (item->state == WORKER_LEAVING && item->recycling) {
        broker->recycling_workers_count = (size_t)((ptrdiff_t)broker->recycling_workers_count + delta);
    }
}

worker *worker_find(darwin_broker *broker, uint64_t id) {
    return broker_map_get(&broker->workers_by_id, id);
}

static mach_port_t make_send_right(mach_port_t port) {
    mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND);
    return port;
}

static bool launch(darwin_broker *broker) {
    mach_port_t channel = broker_port_create(broker);
    if (!channel) {
        return false;
    }
    worker *item = calloc(1, sizeof(*item));
    item->id = ++broker->next_worker;
    item->state = WORKER_LAUNCHING;
    item->channel = channel;
    TAILQ_INSERT_TAIL(&broker->workers, item, entry);
    broker_map_put(&broker->workers_by_id, item->id, item);
    broker_map_put(&broker->workers_by_port, channel, item);
    worker_account(broker, item, +1);
    broker_callback(broker, CALLBACK_LAUNCH, item->id, 0)->port = make_send_right(channel);
    return true;
}

static void end_assignment(darwin_broker *broker, worker *worker) {
    worker_account(broker, worker, -1);
    worker->state = WORKER_LEAVING;
    worker->recycling = false;
    worker->idle_since = 0;
    worker_account(broker, worker, +1);
    worker->process = nullptr;
    worker->claim = nullptr;
    worker->begun = false;
    if (worker->port) {
        broker_map_remove(&broker->workers_by_port, worker->port);
    }
    if (worker->events) {
        broker_map_remove(&broker->workers_by_port, worker->events);
    }
    broker_port_destroy(&worker->port);
    broker_right_release(&worker->events);
    jit_ended(worker);
}

static struct timeval time_of(uint64_t ticks) {
    static mach_timebase_info_data_t base;
    if (!base.denom) {
        mach_timebase_info(&base);
    }
    uint64_t microseconds = ticks * base.numer / base.denom / NSEC_PER_USEC;
    return (struct timeval){.tv_sec = (time_t)(microseconds / USEC_PER_SEC),
                            .tv_usec = (suseconds_t)(microseconds % USEC_PER_SEC)};
}

static void measure_usage(const worker *worker, const task_power_info_v2_data_t *power, struct rusage *usage) {
    mach_task_basic_info_data_t memory = {};
    task_events_info_data_t events = {};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    task_info(worker->task, MACH_TASK_BASIC_INFO, (task_info_t)&memory, &count);
    count = TASK_EVENTS_INFO_COUNT;
    task_info(worker->task, TASK_EVENTS_INFO, (task_info_t)&events, &count);
    *usage = (struct rusage){
        .ru_utime = time_of(power->cpu_energy.total_user),
        .ru_stime = time_of(power->cpu_energy.total_system),
        .ru_maxrss = (long)memory.resident_size_max,
        .ru_minflt = events.faults - events.pageins,
        .ru_majflt = events.pageins,
        .ru_nvcsw = events.csw,
    };
}

// Gives the process what its worker used since the last call.
static void share_usage(worker *worker, const task_power_info_v2_data_t *power) {
    struct rusage now, *counted = &worker->counted_usage, *usage = &worker->process->usage;
    measure_usage(worker, power, &now);
    struct timeval used;
    timersub(&now.ru_utime, &counted->ru_utime, &used);
    timeradd(&usage->ru_utime, &used, &usage->ru_utime);
    timersub(&now.ru_stime, &counted->ru_stime, &used);
    timeradd(&usage->ru_stime, &used, &usage->ru_stime);
    usage->ru_maxrss = MAX(usage->ru_maxrss, now.ru_maxrss);
    // XNU counts these with 32 bits.
    usage->ru_minflt += (int32_t)(now.ru_minflt - counted->ru_minflt);
    usage->ru_majflt += (int32_t)(now.ru_majflt - counted->ru_majflt);
    usage->ru_nvcsw += (int32_t)(now.ru_nvcsw - counted->ru_nvcsw);
    *counted = now;
}

static bool measure_power(const worker *worker, task_power_info_v2_data_t *power) {
    mach_msg_type_number_t count = TASK_POWER_INFO_V2_COUNT;
    return task_info(worker->task, TASK_POWER_INFO_V2, (task_info_t)power, &count) == KERN_SUCCESS;
}

void worker_count_usage(darwin_broker *broker, worker *worker) {
    task_power_info_v2_data_t info;
    if (!worker->process || !measure_power(worker, &info)) {
        return;
    }
    uint64_t ticks = info.cpu_energy.total_user + info.cpu_energy.total_system;
    broker->options.process_used(broker->options.context, worker->process->name, ticks - worker->counted_ticks,
                                 info.task_energy - worker->counted_energy);
    worker->counted_ticks = ticks;
    worker->counted_energy = info.task_energy;
    share_usage(worker, &info);
}

void darwin_broker_count_usage(darwin_broker *broker) {
    pthread_mutex_lock(&broker->lock);
    worker *item;
    TAILQ_FOREACH(item, &broker->workers, entry) {
        worker_count_usage(broker, item);
    }
    pthread_mutex_unlock(&broker->lock);
}

void worker_kill(darwin_broker *broker, worker *worker) {
    if (!worker->killed) {
        worker_count_usage(broker, worker);
        worker_account(broker, worker, -1);
        worker->killed = true;
        worker_account(broker, worker, +1);
        broker_callback(broker, CALLBACK_KILL, worker->id, 0);
        broker->dirty |= BROKER_DIRTY_WORKERS;
    }
}

void worker_leave(darwin_broker *broker, worker *worker, request *request, bool clean) {
    size_t recycle_cap =
        broker->idle_target < broker->options.idle_workers ? broker->idle_target : broker->options.idle_workers * 3;
    if (broker->idle_target >= broker->options.idle_workers && recycle_cap < 16) {
        recycle_cap = 16;
    }
    bool recycle =
        clean && !worker->killed && broker->idle_workers_count + broker->recycling_workers_count < recycle_cap;
    end_assignment(broker, worker);
    if (recycle) {
        worker_account(broker, worker, -1);
        worker->recycling = true;
        worker_account(broker, worker, +1);
    }
    broker->dirty |= BROKER_DIRTY_WORKERS;
    broker_reply(request, 0, &worker->recycling, sizeof(worker->recycling));
}

static bool same_layout(const worker *left, const worker *right) {
    return left->identity.cache_base == right->identity.cache_base &&
           left->identity.arena_base == right->identity.arena_base &&
           left->identity.arena_size == right->identity.arena_size &&
           left->identity.file_base == right->identity.file_base &&
           uuid_compare(left->identity.cache_uuid, right->identity.cache_uuid) == 0;
}

// Lower is better. A program that does not generate code runs without a debugger, which every signal goes through.
static unsigned rank(const worker *worker, const claim *claim) {
    static const unsigned with_jit[] = {[DEBUGGER_ATTACHED] = 0, [DEBUGGER_ATTACHING] = 1, [DEBUGGER_NONE] = 2};
    static const unsigned without_jit[] = {[DEBUGGER_NONE] = 0, [DEBUGGER_ATTACHED] = 1, [DEBUGGER_ATTACHING] = 5};
    bool conflict = worker->identity.host_fd_mask & claim->fd_mask;
    return conflict * 3 + (claim->wants_jit ? with_jit : without_jit)[worker->debugger];
}

// Whether the worker is idle or going to be.
static bool is_pooled(const worker *worker) {
    return !worker->killed && (worker->state == WORKER_IDLE || worker->state == WORKER_LAUNCHING || worker->recycling);
}

// A fork restores pointers into the shared cache, which moves when the system replaces it. The layout of a worker is
// unknown until its hello.
static bool has_other_layout(const worker *worker, const claim *claim) {
    return claim->kind == DARWIN_ASSIGNMENT_FORK && worker->control && !same_layout(worker, claim->requester->worker);
}

static bool can_supply(const worker *worker, const claim *claim) {
    return is_pooled(worker) && !(claim->needs_new_worker && (worker->recycled || worker->recycling)) &&
           !has_other_layout(worker, claim);
}

static worker *find_idle(const darwin_broker *broker, const claim *claim) {
    worker *item, *candidate = nullptr;
    TAILQ_FOREACH(item, &broker->workers, entry) {
        if (item->state == WORKER_IDLE && can_supply(item, claim) &&
            (!candidate || rank(item, claim) < rank(candidate, claim))) {
            candidate = item;
        }
    }
    return candidate;
}

static bool expects_worker(const darwin_broker *broker, const claim *claim) {
    const worker *item;
    TAILQ_FOREACH(item, &broker->workers, entry) {
        if (item->state != WORKER_IDLE && can_supply(item, claim)) {
            return true;
        }
    }
    return false;
}

static bool meets_other_layout(const darwin_broker *broker, const claim *claim) {
    const worker *item;
    TAILQ_FOREACH(item, &broker->workers, entry) {
        if (is_pooled(item) && has_other_layout(item, claim)) {
            return true;
        }
    }
    return false;
}

static size_t count_attaching(const darwin_broker *broker) {
    size_t count = 0;
    const worker *item;
    TAILQ_FOREACH(item, &broker->workers, entry) {
        count += item->state == WORKER_IDLE && !item->killed && item->debugger == DEBUGGER_ATTACHING;
    }
    return count;
}

// Lower is better. Keeps the workers that suit more claims for the others.
static unsigned reserve_rank(const worker *worker) {
    return !worker->control ? 2 : !(worker->recycled || worker->recycling);
}

// Sets aside a worker of its own for each queued claim that one can supply. Forks choose first, as they are particular.
static void reserve_workers(darwin_broker *broker, bool attaching) {
    worker *item;
    TAILQ_FOREACH(item, &broker->workers, entry) {
        item->reserved = false;
    }
    for (int others = 0; others <= 1; ++others) {
        claim *queued;
        TAILQ_FOREACH(queued, &broker->claims, entry) {
            if (queued->state != CLAIM_QUEUED || (queued->kind != DARWIN_ASSIGNMENT_FORK) != others) {
                continue;
            }
            worker *chosen = nullptr;
            TAILQ_FOREACH(item, &broker->workers, entry) {
                if (item->reserved || !can_supply(item, queued) ||
                    (!attaching && item->state == WORKER_IDLE && item->debugger == DEBUGGER_ATTACHING)) {
                    continue;
                }
                if (!chosen || reserve_rank(item) < reserve_rank(chosen)) {
                    chosen = item;
                }
            }
            queued->supplied = chosen;
            if (chosen) {
                chosen->reserved = true;
            }
        }
    }
}

// Each failure ends one claim that no worker is left for, so that as many launches as there are claims show whether
// others succeed.
static void launch_failed(darwin_broker *broker, int error, const char *message) {
    broker->launch_paused = true;
    broker->dirty |= BROKER_DIRTY_WORKERS;
    reserve_workers(broker, true);
    claim *queued;
    TAILQ_FOREACH(queued, &broker->claims, entry) {
        if (queued->state == CLAIM_QUEUED && !queued->supplied) {
            claim_fail(broker, queued, error, message);
            break;
        }
    }
}

// The end of a worker can arrive before what it sent.
static bool has_begun(const worker *worker) {
    if (worker->begun) {
        return true;
    }
    for (mach_port_seqno_t sequence = 0;; ++sequence) {
        mach_msg_size_t size;
        mach_msg_id_t kind;
        mach_msg_max_trailer_t trailer;
        mach_msg_type_number_t trailer_size = sizeof(trailer);
        if (mach_port_peek(mach_task_self(), worker->port, MACH_MSG_TRAILER_FORMAT_0, &sequence, &size, &kind,
                           (mach_msg_trailer_info_t)&trailer, &trailer_size) != KERN_SUCCESS) {
            return false;
        }
        if (kind == BROKER_BEGIN) {
            return true;
        }
    }
}

static void worker_lost(darwin_broker *broker, claim *claim, bool begun, const char *message) {
    claim->worker = nullptr;
    if (begun || claim->lost_workers == MAX_LOST_WORKERS) {
        claim_fail(broker, claim, EAGAIN, message);
        return;
    }
    ++claim->lost_workers;
    claim->state = CLAIM_QUEUED;
    broker->dirty |= BROKER_DIRTY_WORKERS;
}

void worker_ended(darwin_broker *broker, worker *worker, const char *reason) {
    TAILQ_REMOVE(&broker->workers, worker, entry);
    broker_map_remove(&broker->workers_by_id, worker->id);
    slots_worker_drop(broker, worker);
    bool launching = worker->state == WORKER_LAUNCHING;
    claim *assigned = worker->claim;
    bool begun = assigned && has_begun(worker);
    process *running = assigned ? nullptr : worker->process;
    end_assignment(broker, worker);
    if (worker->channel) {
        broker_map_remove(&broker->workers_by_port, worker->channel);
    }
    if (worker->control) {
        broker_map_remove(&broker->workers_by_port, worker->control);
    }
    broker_port_destroy(&worker->channel);
    broker_right_release(&worker->control);
    broker_right_release(&worker->task);
    broker_right_release(&worker->prepare_request.reply);
    if (worker->fs_attached) {
        broker_callback(broker, CALLBACK_FS_WORKER_ENDED, worker->id, 0);
    }
    broker_callback(broker, CALLBACK_ENDED, worker->id, 0);
    broker->dirty |= BROKER_DIRTY_WORKERS;
    if (assigned) {
        worker_lost(broker, assigned, begun, reason ?: "the worker ended before the process started");
    } else if (running) {
        running->worker = nullptr;
        running->registry_slot = 0;
        process_exit(broker, running, SIGKILL);
    } else if (launching) {
        launch_failed(broker, EAGAIN, reason ?: "the worker ended before it was ready");
    }
    free(worker);
}

void worker_message(darwin_broker *broker, worker *worker, broker_message *message) {
    bool launching = worker->state == WORKER_LAUNCHING;
    if (message->kind == BROKER_WORKER_HELLO && launching && !worker->control) {
        memcpy(&worker->identity, message->data, sizeof(worker->identity));
        worker->control = message->ports[0];
        worker->task = message->ports[1];
        message->ports[0] = message->ports[1] = MACH_PORT_NULL;
        broker_map_put(&broker->workers_by_port, worker->control, worker);
        request request = {message->reply, message->request};
        message->reply = MACH_PORT_NULL;
        broker_reply_message(&request,
                             (broker_message){.data = broker->options.worker_data,
                                              .size = broker->options.worker_data_size,
                                              .ports = &broker->service_port,
                                              .port_count = MACH_PORT_VALID(broker->service_port) ? 1 : 0},
                             MACH_MSG_TYPE_COPY_SEND);
        broker_watch_death(broker, worker->control);
    } else if (message->kind == BROKER_WORKER_PREPARE_PAGES && launching && worker->control) {
        request request = {message->reply, message->request};
        message->reply = MACH_PORT_NULL;
        if (message->size == 0 || message->size % sizeof(uint64_t) != 0) {
            broker_reply(&request, EINVAL, nullptr, 0);
        } else {
            jit_prepare_pages(broker, worker, message->data, message->size / sizeof(uint64_t), request);
        }
    } else if (message->kind == BROKER_WORKER_IDLE && launching && worker->control) {
        if (message->size >= sizeof(uint64_t)) {
            memcpy(&worker->identity.host_fd_mask, message->data, sizeof(uint64_t));
        }
        worker_account(broker, worker, -1);
        worker->state = WORKER_IDLE;
        worker->idle_since = broker_now();
        worker_account(broker, worker, +1);
        broker->launch_paused = false;
        broker->dirty |= BROKER_DIRTY_WORKERS;
    } else if (message->kind == BROKER_WORKER_FAIL && launching) {
        int error = *(const int32_t *)message->data;
        char *text = broker_message_copy_text(message, sizeof(int32_t));
        request request = {message->reply, message->request};
        message->reply = MACH_PORT_NULL;
        end_assignment(broker, worker);
        launch_failed(broker, error, text);
        free(text);
        broker_reply(&request, 0, nullptr, 0);
    } else if (message->kind == BROKER_WORKER_IDLE && worker->recycling) {
        if (message->size >= sizeof(uint64_t)) {
            memcpy(&worker->identity.host_fd_mask, message->data, sizeof(uint64_t));
        }
        worker_account(broker, worker, -1);
        worker->recycling = false;
        worker->recycled = true;
        worker->state = WORKER_IDLE;
        worker->idle_since = broker_now();
        worker_account(broker, worker, +1);
        TAILQ_REMOVE(&broker->workers, worker, entry);
        TAILQ_INSERT_HEAD(&broker->workers, worker, entry);
        broker->dirty |= BROKER_DIRTY_WORKERS;
    }
}

static void assign(darwin_broker *broker, claim *claim, worker *worker) {
    worker->port = broker_port_create(broker);
    if (!worker->port) {
        claim_fail(broker, claim, EAGAIN, nullptr);
        return;
    }
    broker_map_put(&broker->workers_by_port, worker->port, worker);
    process *process = claim->process;
    worker_account(broker, worker, -1);
    worker->state = WORKER_ASSIGNED;
    worker->idle_since = 0;
    worker_account(broker, worker, +1);
    worker->claim = claim;
    worker->process = process;
    // What the worker did for itself is not the usage of the process.
    task_power_info_v2_data_t power;
    if (measure_power(worker, &power)) {
        measure_usage(worker, &power, &worker->counted_usage);
    }
    claim->worker = worker;
    claim->state = CLAIM_ASSIGNED;
    claim->assigned_parent = process->parent;
    slots_transfer_claim(broker, claim, worker);
    broker_assign assignment = {
        .kind = claim->kind,
        .process = process->id,
        .parent = process->parent,
        .group = process->group,
        .session = process->session,
        .pty = process->pty,
    };
    claim->ports[0] = make_send_right(worker->port);
    broker_message message = {
        .kind = BROKER_ASSIGN,
        .data = &assignment,
        .size = sizeof(assignment),
        .tail = claim->data,
        .tail_size = claim->size,
        .ports = claim->ports,
        .port_count = claim->port_count,
    };
    broker_destination destination = {
        .port = worker->control, .type = MACH_MSG_TYPE_COPY_SEND, .port_type = MACH_MSG_TYPE_COPY_SEND};
    kern_return_t result = broker_send(destination, &message);
    broker_right_release(&claim->ports[0]);
    if (result != KERN_SUCCESS) {
        worker_kill(broker, worker);
        end_assignment(broker, worker);
        worker_lost(broker, claim, false, nullptr);
    }
}

void workers_replenish(darwin_broker *broker) {
    if (broker->stopping) {
        return;
    }
    claim *claim, *next;
    TAILQ_FOREACH_SAFE(claim, &broker->claims, entry, next) {
        worker *candidate = claim->state == CLAIM_QUEUED ? find_idle(broker, claim) : nullptr;
        if (candidate && (claim->wants_jit || candidate->debugger != DEBUGGER_ATTACHING || broker->launch_paused ||
                          !broker->idle_target || claim->layout_launches == MAX_LAYOUT_LAUNCHES ||
                          (meets_other_layout(broker, claim) && !expects_worker(broker, claim)))) {
            assign(broker, claim, candidate);
        }
    }
    jit_attach_idle(broker);
    reserve_workers(broker, false);
    static const char launch_error[] = "cannot create the port of a worker";
    size_t queued = 0;
    TAILQ_FOREACH_SAFE(claim, &broker->claims, entry, next) {
        if (claim->state != CLAIM_QUEUED) {
            continue;
        }
        if (!claim->supplied) {
            bool other_layout = meets_other_layout(broker, claim);
            if (other_layout && claim->layout_launches == MAX_LAYOUT_LAUNCHES) {
                claim_fail(broker, claim, EAGAIN, nullptr);
                continue;
            }
            if (!launch(broker)) {
                launch_failed(broker, EAGAIN, launch_error);
                return;
            }
            claim->layout_launches += other_layout;
        }
        ++queued;
    }
    size_t wanted = queued + (broker->launch_paused ? 0 : broker->idle_target);
    for (size_t have = broker->idle_workers_count - count_attaching(broker) + broker->launching_workers_count +
                       broker->recycling_workers_count;
         have < wanted; ++have) {
        if (!launch(broker)) {
            launch_failed(broker, EAGAIN, launch_error);
            return;
        }
    }
}

uint64_t workers_trim(darwin_broker *broker, uint64_t now) {
    size_t target = broker->idle_target ? broker->idle_target + count_attaching(broker) : 0;
    if (broker->idle_workers_count <= target) {
        return UINT64_MAX;
    }
    uint64_t next = UINT64_MAX;
    for (int attached = 0; attached <= 1; ++attached) {
        worker *item;
        TAILQ_FOREACH_REVERSE(item, &broker->workers, worker_list, entry) {
            if (broker->idle_workers_count <= target) {
                break;
            }
            if (item->state != WORKER_IDLE || item->killed || !item->idle_since ||
                (item->debugger != DEBUGGER_NONE) != attached) {
                continue;
            }
            uint64_t expiry = item->idle_since + WORKER_IDLE_TIMEOUT_NS;
            if (expiry <= now) {
                worker_kill(broker, item);
            } else if (expiry < next) {
                next = expiry;
            }
        }
    }
    return broker->idle_workers_count > target ? next : UINT64_MAX;
}

void darwin_broker_trim_idle(darwin_broker *broker, size_t keep) {
    if (!broker) {
        return;
    }
    pthread_mutex_lock(&broker->lock);
    if (!broker->stopping) {
        if (keep < broker->idle_target) {
            broker->idle_target = keep;
        }
        bool killed = false;
        for (int attached = 0; attached <= 1; ++attached) {
            worker *item;
            TAILQ_FOREACH_REVERSE(item, &broker->workers, worker_list, entry) {
                if (broker->idle_workers_count <= keep) {
                    break;
                }
                if (item->state != WORKER_IDLE || item->killed || (item->debugger != DEBUGGER_NONE) != attached) {
                    continue;
                }
                worker_kill(broker, item);
                killed = true;
            }
        }
        if (killed) {
            broker_wake(broker);
        }
    }
    pthread_mutex_unlock(&broker->lock);
}

static uint64_t parse_launch(darwin_assignment_kind kind, const void *data, size_t size, uint32_t *slot_out,
                             char name_out[DARWIN_PROCESS_NAME_SIZE], darwin_jit_traits *jit_out, bool *has_jit_out) {
    const launch_fd *fds = nullptr;
    uint32_t fd_count = 0;
    *slot_out = 0;
    if (kind == DARWIN_ASSIGNMENT_FORK) {
        if (size < sizeof(launch_fork)) {
            return 0;
        }
        launch_fork launch;
        memcpy(&launch, data, sizeof(launch));
        if (launch.magic != LAUNCH_FORK_MAGIC) {
            return 0;
        }
        size_t fds_size = 0, regions_size = 0, total = 0;
        if (__builtin_mul_overflow((size_t)launch.state.fd_count, sizeof(launch_fd), &fds_size) ||
            __builtin_mul_overflow((size_t)launch.region_count, sizeof(fork_region), &regions_size) ||
            __builtin_add_overflow(sizeof(launch), fds_size, &total) ||
            __builtin_add_overflow(total, regions_size, &total) || total != size) {
            return 0;
        }
        if (launch.state.slot < UINT32_MAX) {
            *slot_out = launch.state.slot + 1;
        }
        strlcpy(name_out, launch.state.name, DARWIN_PROCESS_NAME_SIZE);
        *has_jit_out = launch.jit;
        fds = (const launch_fd *)((const uint8_t *)data + sizeof(launch));
        fd_count = launch.state.fd_count;
    } else {
        if (size < sizeof(launch_program)) {
            return 0;
        }
        launch_program launch;
        memcpy(&launch, data, sizeof(launch));
        size_t fds_size = 0, total = 0;
        if (__builtin_mul_overflow((size_t)launch.state.fd_count, sizeof(launch_fd), &fds_size) ||
            __builtin_add_overflow(sizeof(launch), fds_size, &total) || total != size) {
            return 0;
        }
        if (launch.state.slot < UINT32_MAX) {
            *slot_out = launch.state.slot + 1;
        }
        strlcpy(name_out, launch.state.name, DARWIN_PROCESS_NAME_SIZE);
        *jit_out = launch.jit;
        fds = (const launch_fd *)((const uint8_t *)data + sizeof(launch));
        fd_count = launch.state.fd_count;
    }
    uint64_t mask = 0;
    for (uint32_t index = 0; index < fd_count; ++index) {
        launch_fd entry;
        memcpy(&entry, fds + index, sizeof(entry));
        if ((uint32_t)entry.fd < 64) {
            mask |= 1ULL << entry.fd;
        }
    }
    return mask;
}

void claim_create(darwin_broker *broker, darwin_assignment_kind kind, process *requester, process *process,
                  request request, const void *data, size_t size, const mach_port_t *ports, size_t port_count) {
    claim *item = calloc(1, sizeof(*item));
    item->kind = kind;
    item->requester = requester;
    item->process = process;
    item->request = request;
    item->data = malloc(size);
    item->size = size;
    if (size) {
        memcpy(item->data, data, size);
    }
    // The first is the port of the assignment.
    item->port_count = port_count + 1;
    item->ports = calloc(item->port_count, sizeof(mach_port_t));
    for (size_t index = 0; index < port_count; ++index) {
        item->ports[index + 1] = ports[index];
    }
    uint32_t registry_slot = 0;
    darwin_jit_traits jit = {};
    item->fd_mask = parse_launch(kind, data, size, &registry_slot, item->name, &jit, &item->wants_jit);
    item->wants_jit |= jit_prefers(broker, &jit);
    if (kind != DARWIN_ASSIGNMENT_EXEC) {
        memcpy(process->name, item->name, sizeof(process->name));
        if (registry_slot) {
            process->registry_slot = registry_slot;
        }
    }
    if (kind == DARWIN_ASSIGNMENT_FORK) {
        slots_claim_fork(broker, item, data, size);
    }
    TAILQ_INSERT_TAIL(&broker->claims, item, entry);
    broker->idle_target = broker->options.idle_workers;
    broker->launch_paused = false;
    broker->debugger_paused = false;
    broker->dirty |= BROKER_DIRTY_WORKERS;
}

static void claim_free(darwin_broker *broker, claim *claim) {
    TAILQ_REMOVE(&broker->claims, claim, entry);
    slots_claim_release(broker, claim);
    if (claim->worker) {
        claim->worker->claim = nullptr;
    }
    for (size_t index = 0; index < claim->port_count; ++index) {
        broker_right_release(&claim->ports[index]);
    }
    broker_right_release(&claim->request.reply);
    broker_right_release(&claim->ready.reply);
    free(claim->ports);
    free(claim->data);
    free(claim);
}

void claim_fail(darwin_broker *broker, claim *claim, int error, const char *message) {
    worker *worker = claim->worker;
    process *process = claim->process;
    bool exec = claim->kind == DARWIN_ASSIGNMENT_EXEC;
    broker_reply(&claim->ready, ECANCELED, nullptr, 0);
    broker_reply(&claim->request, error, nullptr, 0);
    claim_free(broker, claim);
    if (worker) {
        worker_kill(broker, worker);
        end_assignment(broker, worker);
    }
    broker->dirty |= BROKER_DIRTY_WORKERS;
    if (exec) {
        process->holding = false;
        process_release_signals(broker, process);
    } else {
        if (process->hosted) {
            broker_callback(broker, CALLBACK_STARTED, (uint64_t)process->id, error)->message =
                message ? strdup(message) : nullptr;
        }
        process_remove(broker, process);
    }
}

void claims_cancel(darwin_broker *broker, process *requester) {
    claim *claim, *next;
    TAILQ_FOREACH_SAFE(claim, &broker->claims, entry, next) {
        if (claim->requester == requester) {
            requester->registry_slot = 0;
            claim_fail(broker, claim, ECANCELED, nullptr);
        }
    }
}

void claim_ready(darwin_broker *broker, worker *worker, broker_message *message) {
    claim *claim = worker->claim;
    process *process = claim->process;
    request ready = {message->reply, message->request};
    message->reply = MACH_PORT_NULL;
    if (message->kind == BROKER_FAIL) {
        const broker_exit *failure = message->data;
        char *text = broker_message_copy_text(message, sizeof(*failure));
        bool take_file_emfile = failure->status == EMFILE && text && strstr(text, "receive descriptor") != nullptr;
        bool in_the_way = claim->kind == DARWIN_ASSIGNMENT_FORK && worker->recycled &&
                          (failure->status == EEXIST || (failure->status == EAGAIN && text &&
                                                         strstr(text, "code of this worker is in the way") != nullptr));
        if (in_the_way || (take_file_emfile && claim->emfile_retries < 2)) {
            claim->needs_new_worker |= in_the_way;
            claim->emfile_retries += !in_the_way;
            claim->worker = nullptr;
            claim->state = CLAIM_QUEUED;
            worker_kill(broker, worker);
            worker_leave(broker, worker, &ready, false);
            broker->dirty |= BROKER_DIRTY_WORKERS;
            free(text);
            return;
        }
        claim->worker = nullptr;
        worker_leave(broker, worker, &ready, failure->clean);
        claim_fail(broker, claim, failure->status, text);
        free(text);
        return;
    }
    worker->events = message->ports[0];
    message->ports[0] = MACH_PORT_NULL;
    broker_map_put(&broker->workers_by_port, worker->events, worker);
    broker_watch_death(broker, worker->events);
    jit_started(broker, worker, message->size ? message->data : nullptr);
    if (claim->kind == DARWIN_ASSIGNMENT_EXEC) {
        claim->state = CLAIM_PREPARED;
        claim->ready = ready;
        broker_reply(&claim->request, 0, nullptr, 0);
        return;
    }
    pid_t assigned_parent = claim->assigned_parent;
    process->worker = worker;
    process->state = PROCESS_RUNNING;
    process->executed = claim->kind == DARWIN_ASSIGNMENT_SPAWN;
    if (process->hosted) {
        broker_callback(broker, CALLBACK_STARTED, (uint64_t)process->id, 0);
    } else {
        watches_fire(broker, claim->requester, NOTE_FORK, 0);
    }
    broker_reply(&claim->request, 0, &process->id, sizeof(process->id));
    claim_free(broker, claim);
    broker_reply(&ready, 0, nullptr, 0);
    if (process->parent != assigned_parent) {
        process_send_group(process);
    }
    process_release_signals(broker, process);
}

void claim_commit(darwin_broker *broker, process *process, request *request) {
    claim *claim;
    TAILQ_FOREACH(claim, &broker->claims, entry) {
        if (claim->requester == process && claim->state == CLAIM_PREPARED) {
            break;
        }
    }
    if (!claim) {
        broker_reply(request, ECANCELED, nullptr, 0);
        return;
    }
    waiters_drop(broker, process);
    worker *previous = process->worker;
    pid_t assigned_parent = claim->assigned_parent;
    worker_count_usage(broker, previous);
    memcpy(process->name, claim->name, sizeof(process->name));
    process->worker = claim->worker;
    process->executed = true;
    process->signals.caught = 0;
    struct request ready = claim->ready;
    claim->ready.reply = MACH_PORT_NULL;
    claim_free(broker, claim);
    broker_reply(&ready, 0, nullptr, 0);
    broker_reply(request, 0, nullptr, 0);
    end_assignment(broker, previous);
    process->holding = false;
    if (process->parent != assigned_parent) {
        process_send_group(process);
    }
    process_release_signals(broker, process);
    watches_fire(broker, process, NOTE_EXEC, 0);
    broker->dirty |= BROKER_DIRTY_WORKERS;
}
