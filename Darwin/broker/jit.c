#include "broker/state.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// To attach a debugger takes far longer than anything else about JIT, so one waits in an idle worker for the programs
// that need it. Which ones do is learned from what each build of a program did before.

enum : uint64_t {
    // Node and Bun generate code within 50 ms (iPad17,1). The rest is for programs that wait for input first.
    STARTUP_NS = 10ULL * NSEC_PER_SEC,
};

enum {
    MISSES = 2,
};

// Records with the default for a build only exist to replace earlier ones.
typedef struct {
    uuid_t build;
    bool preferred;
    // How often in a row a program that is preferred did not generate code during its startup.
    uint8_t misses;
    uint8_t reserved[6];
} jit_record;

// MARK: - History

static uint64_t key_of(const uuid_t build) {
    uint64_t halves[2];
    memcpy(halves, build, sizeof(halves));
    return halves[0] ^ halves[1];
}

static void keep_record(darwin_broker *broker, const jit_record *record) {
    jit_record *known = broker_map_get(&broker->jit_records, key_of(record->build));
    if (!known) {
        known = malloc(sizeof(*known));
        broker_map_put(&broker->jit_records, key_of(record->build), known);
    }
    *known = *record;
}

void jit_records_load(darwin_broker *broker) {
    const char *path = broker->options.jit_history;
    // Not used later, as the caller may free it.
    broker->options.jit_history = nullptr;
    broker->jit_history = path ? open(path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0600) : -1;
    FILE *file = path ? fopen(path, "re") : nullptr;
    if (file) {
        jit_record record;
        while (fread(&record, sizeof(record), 1, file) == 1) {
            keep_record(broker, &record);
        }
        fclose(file);
    }
}

void jit_records_free(darwin_broker *broker) {
    for (size_t index = 0; index < broker->jit_records.capacity; ++index) {
        free(broker->jit_records.entries[index].value);
    }
    broker_map_free(&broker->jit_records);
    if (broker->jit_history >= 0) {
        close(broker->jit_history);
    }
}

static jit_record record_of(darwin_broker *broker, const darwin_jit_traits *traits) {
    const jit_record *known = broker_map_get(&broker->jit_records, key_of(traits->build));
    if (known && uuid_compare(known->build, traits->build) == 0) {
        return *known;
    }
    jit_record record = {.preferred = traits->expects_jit};
    uuid_copy(record.build, traits->build);
    return record;
}

static void learn(darwin_broker *broker, const darwin_jit_traits *traits, bool used) {
    if (uuid_is_null(traits->build)) {
        return;
    }
    jit_record record = record_of(broker, traits), previous = record;
    if (used) {
        record.preferred = true;
        record.misses = 0;
    } else if (record.preferred && ++record.misses == MISSES) {
        record.preferred = false;
        record.misses = 0;
    }
    if (memcmp(&record, &previous, sizeof(record)) != 0) {
        keep_record(broker, &record);
        if (broker->jit_history >= 0) {
            write(broker->jit_history, &record, sizeof(record));
        }
    }
}

bool jit_prefers(darwin_broker *broker, const darwin_jit_traits *traits) {
    return !traits->denies_jit &&
           (uuid_is_null(traits->build) ? traits->expects_jit : record_of(broker, traits).preferred);
}

// MARK: - Debuggers

bool jit_available(const darwin_broker *broker) {
    const darwin_broker_options *options = &broker->options;
    if (__builtin_available(iOS 26, macOS 15, *)) {
        return options->callbacks.worker_debug && options->jit_available && options->jit_available(options->context);
    }
    return false;
}

static bool prepare_pages_available(const darwin_broker *broker) {
    const darwin_broker_options *options = &broker->options;
    return options->callbacks.worker_prepare_pages != nullptr;
}

static void attach(darwin_broker *broker, worker *worker, darwin_debug_reason reason) {
    worker->debugger = DEBUGGER_ATTACHING;
    worker->debugger_reason = reason;
    broker_callback(broker, CALLBACK_DEBUG, worker->id, (int)reason)->pid = worker->identity.pid;
}

void jit_attach_idle(darwin_broker *broker) {
    if (broker->debugger_paused || !broker->idle_target) {
        return;
    }
    worker *item, *candidate = nullptr;
    TAILQ_FOREACH(item, &broker->workers, entry) {
        bool idle = item->state == WORKER_IDLE;
        if (item->killed || (!idle && !item->recycling)) {
            continue;
        }
        if (item->debugger != DEBUGGER_NONE) {
            return;
        }
        // The last one is the last that other programs get.
        candidate = idle ? item : candidate;
    }
    if (candidate && jit_available(broker)) {
        attach(broker, candidate, DARWIN_DEBUG_AHEAD);
    }
}

bool jit_finds_better(darwin_broker *broker, const worker *current, const darwin_jit_traits *traits) {
    if (current->debugger != DEBUGGER_NONE || !jit_prefers(broker, traits)) {
        return false;
    }
    worker *item;
    TAILQ_FOREACH(item, &broker->workers, entry) {
        if (item->state == WORKER_IDLE && !item->killed && item->debugger == DEBUGGER_ATTACHED) {
            return true;
        }
    }
    return false;
}

void darwin_broker_worker_debugged(darwin_broker *broker, uint64_t id, bool attached, const char *error_message) {
    pthread_mutex_lock(&broker->lock);
    worker *worker = worker_find(broker, id);
    if (worker && attached) {
        worker->debugger = DEBUGGER_ATTACHED;
        broker_reply(&worker->jit_request, 0, nullptr, 0);
    } else if (worker && worker->debugger == DEBUGGER_ATTACHED && error_message) {
        worker_kill(broker, worker);
    } else if (worker) {
        bool was_attached = worker->debugger == DEBUGGER_ATTACHED;
        worker->debugger = DEBUGGER_NONE;
        if (worker->jit_request.reply && (was_attached || worker->debugger_reason == DARWIN_DEBUG_AHEAD)) {
            attach(broker, worker, DARWIN_DEBUG_REQUIRED);
        } else if (worker->jit_request.reply) {
            broker_message answer = {.error = EPERM};
            broker_message_add_text(&answer, error_message);
            broker_reply_message(&worker->jit_request, answer, 0);
        } else if (!was_attached) {
            broker->debugger_paused |= worker->debugger_reason == DARWIN_DEBUG_AHEAD;
        }
    }
    broker->dirty |= BROKER_DIRTY_WORKERS;
    broker_wake(broker);
    pthread_mutex_unlock(&broker->lock);
}

void jit_prepare_pages(darwin_broker *broker, worker *worker, const uint64_t *pages, size_t page_count,
                       request request) {
    if (!prepare_pages_available(broker)) {
        broker_reply(&request, ENOTSUP, nullptr, 0);
        return;
    }
    uint64_t *copy = malloc(page_count * sizeof(*copy));
    if (!copy) {
        broker_reply(&request, ENOMEM, nullptr, 0);
        return;
    }
    memcpy(copy, pages, page_count * sizeof(*copy));
    broker_right_release(&worker->prepare_request.reply);
    worker->prepare_request = request;
    callback *item = broker_callback(broker, CALLBACK_PREPARE_PAGES, worker->id, 0);
    item->pid = worker->identity.pid;
    item->pages = copy;
    item->page_count = page_count;
}

void darwin_broker_worker_pages_prepared(darwin_broker *broker, uint64_t id, int error, const char *error_message) {
    pthread_mutex_lock(&broker->lock);
    worker *worker = worker_find(broker, id);
    if (worker && worker->prepare_request.reply) {
        if (error) {
            broker_message answer = {.error = error};
            broker_message_add_text(&answer, error_message);
            broker_reply_message(&worker->prepare_request, answer, 0);
        } else {
            broker_reply(&worker->prepare_request, 0, nullptr, 0);
        }
    }
    pthread_mutex_unlock(&broker->lock);
}

// MARK: - Programs

void jit_started(darwin_broker *broker, worker *worker, const darwin_jit_traits *traits) {
    // A forked child got the code of its parent before this.
    if (worker->jit_used) {
        return;
    }
    worker->jit = traits ? *traits : (darwin_jit_traits){};
    worker->jit_started = broker_now();
    worker->jit_missed = false;
    worker->jit_deadline =
        worker->debugger != DEBUGGER_NONE || jit_prefers(broker, &worker->jit) ? worker->jit_started + STARTUP_NS : 0;
}

void jit_ended(worker *worker) {
    broker_right_release(&worker->jit_request.reply);
    worker->jit = (darwin_jit_traits){};
    worker->jit_started = worker->jit_deadline = 0;
    worker->jit_used = worker->jit_missed = false;
}

void jit_use(darwin_broker *broker, worker *worker, bool traced, request request) {
    if (!worker->jit_used) {
        worker->jit_used = true;
        worker->jit_deadline = 0;
        if (worker->jit_started && broker_now() - worker->jit_started < STARTUP_NS) {
            learn(broker, &worker->jit, true);
        }
    }
    if (traced) {
        broker_reply(&request, 0, nullptr, 0);
    } else if (!jit_available(broker)) {
        broker_reply(&request, ENOTSUP, nullptr, 0);
    } else {
        broker_right_release(&worker->jit_request.reply);
        worker->jit_request = request;
        // The end of the last session is about to be reported when this still says that it is attached.
        if (worker->debugger == DEBUGGER_NONE) {
            attach(broker, worker, DARWIN_DEBUG_REQUIRED);
        }
    }
}

uint64_t jit_run(darwin_broker *broker, uint64_t now) {
    uint64_t next = UINT64_MAX;
    worker *item;
    TAILQ_FOREACH(item, &broker->workers, entry) {
        if (!item->jit_deadline || item->killed) {
            continue;
        }
        if (item->jit_deadline <= now) {
            if (!item->jit_missed && jit_available(broker)) {
                learn(broker, &item->jit, false);
            }
            item->jit_missed = true;
            if (item->debugger == DEBUGGER_ATTACHED && item->events) {
                worker_send_event(item, &(darwin_event){.kind = DARWIN_EVENT_DETACH_DEBUGGER});
            }
            // The worker cannot always detach right away.
            item->jit_deadline = item->debugger != DEBUGGER_NONE ? now + STARTUP_NS : 0;
        }
        if (item->jit_deadline && item->jit_deadline < next) {
            next = item->jit_deadline;
        }
    }
    return next;
}
