#include "control/launchd.h"
#include "shared/container.h"
#include "shared/namespace.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// MARK: - Times

static dispatch_source_t timer_create(launch_job *job) {
    return dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, job->domain->server->queue);
}

static void source_cancel(dispatch_source_t *source) {
    if (*source) {
        dispatch_source_cancel(*source);
        dispatch_release(*source);
        *source = nullptr;
    }
}

typedef struct {
    int64_t minute;
    int64_t hour;
    int64_t day;
    int64_t weekday;
    int64_t month;
} calendar_entry;

static int64_t calendar_field(xpc_object_t entry, const char *key) {
    return xpc_dictionary_get_value(entry, key) ? xpc_dictionary_get_int64(entry, key) : -1;
}

static bool day_matches(const calendar_entry *entry, const struct tm *time) {
    bool day = entry->day == time->tm_mday;
    bool weekday = entry->weekday >= 0 && entry->weekday % 7 == time->tm_wday;
    if (entry->day >= 0 && entry->weekday >= 0) {
        return day || weekday;
    }
    return (entry->day < 0 || day) && (entry->weekday < 0 || weekday);
}

// Finds the first minute after `now` that matches, or 0.
static time_t calendar_next(xpc_object_t dictionary, time_t now) {
    calendar_entry entry = {
        .minute = calendar_field(dictionary, "Minute"),
        .hour = calendar_field(dictionary, "Hour"),
        .day = calendar_field(dictionary, "Day"),
        .weekday = calendar_field(dictionary, "Weekday"),
        .month = calendar_field(dictionary, "Month"),
    };
    struct tm time;
    localtime_r(&now, &time);
    time.tm_sec = 0;
    ++time.tm_min;
    // Leap days are up to eight years apart.
    for (int limit = time.tm_year + 8; time.tm_year <= limit;) {
        time.tm_isdst = -1;
        time_t candidate = mktime(&time);
        if (candidate == -1) {
            return 0;
        }
        if (entry.month >= 0 && entry.month != time.tm_mon + 1) {
            ++time.tm_mon;
            time.tm_mday = 1;
            time.tm_hour = time.tm_min = 0;
        } else if (!day_matches(&entry, &time)) {
            ++time.tm_mday;
            time.tm_hour = time.tm_min = 0;
        } else if (entry.hour >= 0 && entry.hour != time.tm_hour) {
            ++time.tm_hour;
            time.tm_min = 0;
        } else if (entry.minute >= 0 && entry.minute != time.tm_min) {
            ++time.tm_min;
        } else {
            return candidate;
        }
    }
    return 0;
}

static void calendar_schedule(launch_job *job) {
    xpc_object_t entries = xpc_dictionary_get_value(job->plist, "StartCalendarInterval");
    time_t now = time(nullptr);
    __block time_t next = 0;
    void (^add)(xpc_object_t) = ^(xpc_object_t entry) {
        time_t candidate = xpc_get_type(entry) == XPC_TYPE_DICTIONARY ? calendar_next(entry, now) : 0;
        if (candidate && (!next || candidate < next)) {
            next = candidate;
        }
    };
    if (xpc_get_type(entries) == XPC_TYPE_ARRAY) {
        for (size_t i = 0; i < xpc_array_get_count(entries); ++i) {
            add(xpc_array_get_value(entries, i));
        }
    } else {
        add(entries);
    }
    dispatch_time_t when =
        next ? dispatch_walltime(&(struct timespec){.tv_sec = next}, 0) : (dispatch_time_t)DISPATCH_TIME_FOREVER;
    dispatch_source_set_timer(job->calendar, when, DISPATCH_TIME_FOREVER, 0);
}

// MARK: - Paths

typedef enum {
    WATCH_PATH,
    // A path that decides whether the job shall run.
    WATCH_STATE,
} watch_kind;

struct launch_watch {
    launch_job *job;
    char *path;
    watch_kind kind;
    bool exists;
    dispatch_source_t source;
    launch_watch *next;
};

bool launch_path_exists(launch_job *job, const char *path) {
    DARWIN_NODE(node);
    return darwin_namespace_resolve(job->domain->server->container, path, true, &node) && node.exists;
}

static bool directory_filled(launch_job *job, const char *path) {
    int fd = darwin_namespace_open(job->domain->server->container, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *listing = fd < 0 ? nullptr : fdopendir(fd);
    if (!listing) {
        return false;
    }
    bool filled = false;
    for (struct dirent *entry; !filled && (entry = readdir(listing));) {
        filled = strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..");
    }
    closedir(listing);
    return filled;
}

bool launch_queue_pending(launch_job *job) {
    xpc_object_t paths = xpc_dictionary_get_array(job->plist, "QueueDirectories");
    for (size_t i = 0; paths && i < xpc_array_get_count(paths); ++i) {
        const char *path = xpc_array_get_string(paths, i);
        if (path && directory_filled(job, path)) {
            return true;
        }
    }
    return false;
}

static void watch_event(launch_watch *watch);

// Watches the closest directory that exists until the path does.
static void watch_arm(launch_watch *watch) {
    source_cancel(&watch->source);
    char path[DARWIN_PATH_MAX];
    strlcpy(path, watch->path, sizeof(path));
    darwin_services *server = watch->job->domain->server;
    int fd = darwin_namespace_open(server->container, path, O_EVTONLY | O_CLOEXEC);
    watch->exists = fd >= 0;
    while (fd < 0) {
        char *slash = strrchr(path, '/');
        if (!slash || !slash[1]) {
            return;
        }
        slash[slash == path] = '\0';
        fd = darwin_namespace_open(server->container, path, O_EVTONLY | O_CLOEXEC);
    }
    unsigned long mask = DISPATCH_VNODE_DELETE | DISPATCH_VNODE_WRITE | DISPATCH_VNODE_EXTEND | DISPATCH_VNODE_ATTRIB |
                         DISPATCH_VNODE_RENAME | DISPATCH_VNODE_REVOKE;
    watch->source = dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE, (uintptr_t)fd, mask, server->queue);
    dispatch_source_set_event_handler(watch->source, ^{ watch_event(watch); });
    dispatch_source_set_cancel_handler(watch->source, ^{ close(fd); });
    dispatch_activate(watch->source);
}

static void watch_event(launch_watch *watch) {
    launch_job *job = watch->job;
    bool existed = watch->exists;
    if (!existed || dispatch_source_get_data(watch->source) &
                        (DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME | DISPATCH_VNODE_REVOKE)) {
        watch_arm(watch);
    }
    if (watch->kind == WATCH_STATE) {
        launch_job_settle(job);
    } else if (existed || watch->exists) {
        launch_job_schedule(job, "path");
    }
}

static void watch_add(launch_job *job, const char *path, watch_kind kind) {
    if (!path || *path != '/') {
        return;
    }
    launch_watch *watch = calloc(1, sizeof(*watch));
    watch->job = job;
    watch->path = strdup(path);
    watch->kind = kind;
    watch->next = job->watches;
    job->watches = watch;
    watch_arm(watch);
}

static void watch_paths(launch_job *job, const char *key, watch_kind kind) {
    xpc_object_t paths = xpc_dictionary_get_array(job->plist, key);
    for (size_t i = 0; paths && i < xpc_array_get_count(paths); ++i) {
        watch_add(job, xpc_array_get_string(paths, i), kind);
    }
}

// MARK: - Jobs

void launch_triggers_start(launch_job *job) {
    int64_t interval = xpc_dictionary_get_int64(job->plist, "StartInterval");
    if (interval > 0) {
        uint64_t period = (uint64_t)interval * NSEC_PER_SEC;
        job->interval = timer_create(job);
        dispatch_source_set_timer(job->interval, dispatch_time(DISPATCH_TIME_NOW, (int64_t)period), period, 0);
        dispatch_source_set_event_handler(job->interval, ^{ launch_job_schedule(job, "interval"); });
        dispatch_activate(job->interval);
    }
    if (xpc_dictionary_get_value(job->plist, "StartCalendarInterval")) {
        job->calendar = timer_create(job);
        calendar_schedule(job);
        dispatch_source_set_event_handler(job->calendar, ^{
            calendar_schedule(job);
            launch_job_schedule(job, "calendar interval");
        });
        dispatch_activate(job->calendar);
    }
    watch_paths(job, "WatchPaths", WATCH_PATH);
    watch_paths(job, "QueueDirectories", WATCH_STATE);
    xpc_object_t conditions = xpc_dictionary_get_dictionary(job->plist, "KeepAlive");
    xpc_object_t states = conditions ? xpc_dictionary_get_dictionary(conditions, "PathState") : nullptr;
    if (states) {
        xpc_dictionary_apply(states, ^bool(const char *path, xpc_object_t) {
            watch_add(job, path, WATCH_STATE);
            return true;
        });
    }
}

void launch_triggers_stop(launch_job *job) {
    source_cancel(&job->interval);
    source_cancel(&job->calendar);
    while (job->watches) {
        launch_watch *watch = job->watches;
        job->watches = watch->next;
        source_cancel(&watch->source);
        free(watch->path);
        free(watch);
    }
}
