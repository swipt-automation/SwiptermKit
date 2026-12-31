#include "control/launchd.h"

#include "control/files.h"
#include "shared/container.h"
#include "shared/identity.h"
#include "shared/log.h"
#include "shared/plist.h"

#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <sysexits.h>
#include <time.h>

// MARK: - Definitions

int64_t launch_job_exit_timeout(const launch_job *job) {
    return xpc_dictionary_get_value(job->plist, "ExitTimeOut") ? xpc_dictionary_get_int64(job->plist, "ExitTimeOut")
                                                               : 5;
}

int64_t launch_job_throttle(const launch_job *job) {
    int64_t interval = xpc_dictionary_get_int64(job->plist, "ThrottleInterval");
    return xpc_dictionary_get_value(job->plist, "ThrottleInterval") ? MAX(interval, 1) : 10;
}

static bool condition(xpc_object_t dictionary, const char *key, bool *wanted) {
    xpc_object_t value = dictionary ? xpc_dictionary_get_value(dictionary, key) : nullptr;
    if (!value || xpc_get_type(value) != XPC_TYPE_BOOL) {
        return false;
    }
    *wanted = xpc_bool_get_value(value);
    return true;
}

static bool starts_at_load(const launch_job *job) {
    xpc_object_t conditions = xpc_dictionary_get_dictionary(job->plist, "KeepAlive");
    bool wanted;
    return xpc_dictionary_get_bool(job->plist, "RunAtLoad") ||
           (conditions && !xpc_dictionary_get_bool(conditions, "AfterInitialDemand") &&
            (condition(conditions, "SuccessfulExit", &wanted) || condition(conditions, "Crashed", &wanted)));
}

static bool crashed(int status) {
    if (!WIFSIGNALED(status)) {
        return false;
    }
    switch (WTERMSIG(status)) {
    case SIGILL:
    case SIGTRAP:
    case SIGABRT:
    case SIGFPE:
    case SIGBUS:
    case SIGSEGV:
    case SIGSYS:
        return true;
    default:
        return false;
    }
}

launch_job *launch_job_find(const launch_domain *domain, const char *label) {
    for (launch_job *job = domain->jobs; job; job = job->next) {
        if (!strcmp(job->label, label)) {
            return job;
        }
    }
    return nullptr;
}

static bool any_state(xpc_object_t states, bool (^holds)(const char *name)) {
    return states && !xpc_dictionary_apply(states, ^bool(const char *name, xpc_object_t wanted) {
               return holds(name) != xpc_bool_get_value(wanted);
           });
}

static bool keeps_alive(launch_job *job) {
    bool wanted;
    if (condition(job->plist, "OnDemand", &wanted) && !wanted) {
        return true;
    }
    if (condition(job->plist, "KeepAlive", &wanted)) {
        return wanted;
    }
    xpc_object_t conditions = xpc_dictionary_get_dictionary(job->plist, "KeepAlive");
    if (!conditions) {
        return false;
    }
    if (any_state(xpc_dictionary_get_dictionary(conditions, "PathState"),
                  ^bool(const char *path) { return launch_path_exists(job, path); })) {
        return true;
    }
    if (xpc_dictionary_get_bool(conditions, "AfterInitialDemand") && !job->runs) {
        return false;
    }
    if (job->exited && condition(conditions, "SuccessfulExit", &wanted) && (job->status == 0) == wanted) {
        return true;
    }
    if (job->exited && condition(conditions, "Crashed", &wanted) && crashed(job->status) == wanted) {
        return true;
    }
    return any_state(xpc_dictionary_get_dictionary(conditions, "OtherJobEnabled"),
                     ^bool(const char *label) { return launch_job_find(job->domain, label) != nullptr; });
}

// MARK: - Starting and ending

static void delay_cancel(launch_job *job) {
    if (job->delay) {
        dispatch_source_cancel(job->delay);
        dispatch_release(job->delay);
        job->delay = nullptr;
    }
}

static void waiters_answer(launch_job *job) {
    while (job->waiters) {
        launch_waiter *waiter = job->waiters;
        job->waiters = waiter->next;
        if (job->process) {
            xpc_dictionary_set_int64(waiter->reply, "pid", job->process->pid);
        }
        xpc_connection_send_message(waiter->connection, waiter->reply);
        xpc_release(waiter->reply);
        xpc_release(waiter->connection);
        free(waiter);
    }
}

static xpc_object_t apply_debug(xpc_object_t base, xpc_object_t overrides) {
    if (!overrides) {
        return xpc_retain(base);
    }
    xpc_object_t merged = xpc_dictionary_create_empty();
    xpc_dictionary_apply(base, ^bool(const char *key, xpc_object_t value) {
        xpc_dictionary_set_value(merged, key, value);
        return true;
    });
    static const char *const keys[] = {"Program",        "ProgramArguments", "WaitForDebugger",
                                       "StandardInPath", "StandardOutPath",  "StandardErrorPath"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); ++i) {
        xpc_object_t value = xpc_dictionary_get_value(overrides, keys[i]);
        if (value) {
            xpc_dictionary_set_value(merged, keys[i], value);
        }
    }
    xpc_object_t extra = xpc_dictionary_get_dictionary(overrides, "EnvironmentVariables");
    if (extra) {
        xpc_object_t env = xpc_dictionary_create_empty();
        xpc_object_t existing = xpc_dictionary_get_dictionary(base, "EnvironmentVariables");
        if (existing) {
            xpc_dictionary_apply(existing, ^bool(const char *key, xpc_object_t value) {
                xpc_dictionary_set_value(env, key, value);
                return true;
            });
        }
        xpc_dictionary_apply(extra, ^bool(const char *key, xpc_object_t value) {
            xpc_dictionary_set_value(env, key, value);
            return true;
        });
        xpc_dictionary_set_value(merged, "EnvironmentVariables", env);
        xpc_release(env);
    }
    return merged;
}

static service_process *start(launch_job *job, const char *instance, int socket) {
    darwin_services *server = job->domain->server;
    xpc_object_t plist = !instance && job->debug ? apply_debug(job->plist, job->debug) : xpc_retain(job->plist);
    if (!instance && job->debug) {
        xpc_release(job->debug);
        job->debug = nullptr;
    }
    service_process *process = darwin_service_start(
        server, &(service_options){
                    .label = job->label,
                    .instance = instance,
                    .uid = job->domain->uid,
                    .plist = plist,
                    .environment = job->domain->environment,
                    .config = job->domain->uid == LAUNCH_SYSTEM ? server->system_config : server->user_config,
                    .limits = server->limits,
                    .limits_set = server->limits_set,
                    .job = job,
                    .socket = socket,
                    .suspended = !instance && job->suspended,
                });
    xpc_release(plist);
    return process;
}

void launch_job_start(launch_job *job, const char *reason) {
    delay_cancel(job);
    if (job->process) {
        return;
    }
    launch_sockets_suspend(job);
    xpc_object_t inetd = xpc_dictionary_get_dictionary(job->plist, "inetdCompatibility");
    bool listener = inetd && xpc_dictionary_get_bool(inetd, "Wait") && job->sockets;
    ++job->runs;
    job->started = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    job->reason = reason;
    job->process = start(job, nullptr, listener ? job->sockets->fd : -1);
    job->suspended = false;
    if (!job->process) {
        job->exited = true;
        job->status = W_EXITCODE(EX_CONFIG, 0);
        launch_job_settle(job);
    } else if (listener) {
        job->sockets->activated = true;
    }
}

static bool spent(const launch_job *job) {
    return job->runs && xpc_dictionary_get_bool(job->plist, "LaunchOnlyOnce");
}

void launch_job_schedule(launch_job *job, const char *reason) {
    if (job->process || job->delay || job->removed || spent(job)) {
        return;
    }
    uint64_t interval = (uint64_t)launch_job_throttle(job) * NSEC_PER_SEC;
    uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - job->started;
    if (!job->runs || elapsed >= interval) {
        launch_job_start(job, reason);
        return;
    }
    launch_sockets_suspend(job);
    job->delay = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, job->domain->server->queue);
    dispatch_source_set_timer(job->delay, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(interval - elapsed)),
                              DISPATCH_TIME_FOREVER, 0);
    dispatch_source_set_event_handler(job->delay, ^{ launch_job_start(job, reason); });
    dispatch_activate(job->delay);
}

void launch_job_settle(launch_job *job) {
    if (!job->active || job->process || job->removed) {
        return;
    }
    if (keeps_alive(job)) {
        launch_job_schedule(job, "keepalive");
    } else if (launch_queue_pending(job)) {
        launch_job_schedule(job, "queue directory");
    } else if (launch_events_pending(job)) {
        launch_job_schedule(job, "launch event");
    }
    if (!job->process && !job->delay && !spent(job)) {
        launch_sockets_resume(job);
    }
}

// Jobs may depend on whether others are loaded.
static void domain_settle(launch_domain *domain) {
    for (launch_job *job = domain->jobs; job; job = job->next) {
        launch_job_settle(job);
    }
}

static void job_free(launch_job *job) {
    delay_cancel(job);
    launch_triggers_stop(job);
    launch_events_stop(job);
    launch_sockets_close(job);
    waiters_answer(job);
    xpc_release(job->plist);
    if (job->debug) {
        xpc_release(job->debug);
    }
    free(job->label);
    free(job->manager);
    free(job->path);
    free(job);
}

static void job_unlink(launch_job *job) {
    launch_domain *domain = job->domain;
    launch_job **link = &domain->jobs;
    while (*link != job) {
        link = &(*link)->next;
    }
    *link = job->next;
    job_free(job);
    domain_settle(domain);
}

static bool job_running(const launch_job *job) {
    for (service_process *process = job->domain->server->processes; process; process = process->next) {
        if (process->job == job) {
            return true;
        }
    }
    return false;
}

void launch_job_remove(launch_job *job) {
    job->removed = true;
    delay_cancel(job);
    launch_triggers_stop(job);
    launch_events_stop(job);
    launch_sockets_close(job);
    if (!job_running(job)) {
        job_unlink(job);
        return;
    }
    for (service_process *process = job->domain->server->processes; process; process = process->next) {
        if (process->job == job) {
            darwin_service_stop(process, launch_job_exit_timeout(job));
        }
    }
}

void darwin_launch_ended(launch_job *job, bool main, int status) {
    if (main) {
        job->exited = true;
        job->status = status;
        launch_events_unsubscribe(job);
        for (launch_socket *socket = job->sockets; socket; socket = socket->next) {
            socket->activated = false;
        }
    }
    if (job->removed) {
        if (!job_running(job)) {
            job_unlink(job);
        }
        return;
    }
    if (!main) {
        return;
    }
    if (job->relaunch) {
        job->relaunch = false;
        launch_job_start(job, "non-ipc demand");
    } else {
        launch_job_settle(job);
    }
    waiters_answer(job);
}

void launch_job_activate(launch_job *job) {
    if (job->active) {
        return;
    }
    job->active = true;
    launch_sockets_open(job);
    launch_triggers_start(job);
    launch_events_start(job);
    if (starts_at_load(job)) {
        launch_job_schedule(job, "speculative");
    } else {
        launch_job_settle(job);
    }
}

service_process *darwin_launch_demand(launch_job *job, const char *instance) {
    if (instance) {
        return start(job, instance, -1);
    }
    launch_job_start(job, "ipc (mach)");
    return job->process;
}

launch_job *darwin_launch_providing(darwin_services *server, uid_t uid, bool privileged, const char *name) {
    launch_domain *domains[] = {nullptr, nullptr, nullptr};
    for (launch_domain *domain = server->domains; domain; domain = domain->next) {
        if (domain->uid == LAUNCH_SYSTEM) {
            domains[2] = domain;
        } else if (!privileged && domain->uid == uid) {
            domains[0] = domain;
        } else if (!privileged && domain->uid == server->login) {
            domains[1] = domain;
        }
    }
    for (size_t i = 0; i < sizeof(domains) / sizeof(*domains); ++i) {
        for (launch_job *job = domains[i] ? domains[i]->jobs : nullptr; job; job = job->next) {
            xpc_object_t names = xpc_dictionary_get_dictionary(job->plist, "MachServices");
            if (!job->removed && names && xpc_dictionary_get_value(names, name)) {
                return job;
            }
        }
    }
    return nullptr;
}

// MARK: - Domains

static void state_path(const char *stem, uid_t uid, char path[DARWIN_PATH_MAX]) {
    if (uid == LAUNCH_SYSTEM) {
        snprintf(path, DARWIN_PATH_MAX, LAUNCH_STATE_PATH "/%s.plist", stem);
    } else {
        snprintf(path, DARWIN_PATH_MAX, LAUNCH_STATE_PATH "/%s.%u.plist", stem, uid);
    }
}

static CFTypeRef cf_from_xpc(xpc_object_t object) {
    xpc_type_t type = xpc_get_type(object);
    if (type == XPC_TYPE_BOOL) {
        return CFRetain(xpc_bool_get_value(object) ? kCFBooleanTrue : kCFBooleanFalse);
    }
    if (type == XPC_TYPE_INT64) {
        int64_t value = xpc_int64_get_value(object);
        return CFNumberCreate(nullptr, kCFNumberSInt64Type, &value);
    }
    if (type == XPC_TYPE_UINT64) {
        int64_t value = (int64_t)xpc_uint64_get_value(object);
        return CFNumberCreate(nullptr, kCFNumberSInt64Type, &value);
    }
    if (type == XPC_TYPE_DOUBLE) {
        double value = xpc_double_get_value(object);
        return CFNumberCreate(nullptr, kCFNumberDoubleType, &value);
    }
    if (type == XPC_TYPE_STRING) {
        return CFStringCreateWithCString(nullptr, xpc_string_get_string_ptr(object), kCFStringEncodingUTF8);
    }
    if (type == XPC_TYPE_DATA) {
        return CFDataCreate(nullptr, xpc_data_get_bytes_ptr(object), (CFIndex)xpc_data_get_length(object));
    }
    if (type == XPC_TYPE_ARRAY) {
        CFMutableArrayRef array = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
        for (size_t i = 0; i < xpc_array_get_count(object); ++i) {
            CFTypeRef item = cf_from_xpc(xpc_array_get_value(object, i));
            if (item) {
                CFArrayAppendValue(array, item);
                CFRelease(item);
            }
        }
        return array;
    }
    if (type == XPC_TYPE_DICTIONARY) {
        CFMutableDictionaryRef dict =
            CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        xpc_dictionary_apply(object, ^bool(const char *name, xpc_object_t value) {
            CFTypeRef item = cf_from_xpc(value);
            if (item) {
                CFStringRef key = CFStringCreateWithCString(nullptr, name, kCFStringEncodingUTF8);
                CFDictionarySetValue(dict, key, item);
                CFRelease(key);
                CFRelease(item);
            }
            return true;
        });
        return dict;
    }
    return nullptr;
}

static int plist_write(darwin_container *container, const char *directory, const char *path, xpc_object_t object) {
    CFTypeRef plist = cf_from_xpc(object);
    if (!plist) {
        return EINVAL;
    }
    CFDataRef data = CFPropertyListCreateData(nullptr, plist, kCFPropertyListXMLFormat_v1_0, 0, nullptr);
    CFRelease(plist);
    if (!data) {
        return EINVAL;
    }
    int error =
        swipterm_darwin_make_directory(container, directory, 0755, true)
            ?: swipterm_darwin_write_file(container, path, CFDataGetBytePtr(data), (size_t)CFDataGetLength(data), 0644);
    CFRelease(data);
    return error;
}

static xpc_object_t plist_read(darwin_container *container, const char *path) {
    DARWIN_NODE(node);
    return darwin_namespace_resolve(container, path, true, &node) ? darwin_plist_load(&node) : nullptr;
}

launch_domain *launch_domain_find(const darwin_services *server, uid_t uid) {
    for (launch_domain *domain = server->domains; domain; domain = domain->next) {
        if (domain->uid == uid) {
            return domain;
        }
    }
    return nullptr;
}

launch_domain *launch_domain_open(darwin_services *server, uid_t uid) {
    launch_domain *domain = launch_domain_find(server, uid);
    if (domain) {
        return domain;
    }
    char path[DARWIN_PATH_MAX], reg_path[DARWIN_PATH_MAX];
    state_path("disabled", uid, path);
    state_path("registrations", uid, reg_path);
    domain = calloc(1, sizeof(*domain));
    domain->server = server;
    domain->uid = uid;
    domain->disabled = plist_read(server->container, path) ?: xpc_dictionary_create_empty();
    domain->registrations = plist_read(server->container, reg_path) ?: xpc_dictionary_create_empty();
    domain->environment = xpc_dictionary_create_empty();
    domain->next = server->domains;
    server->domains = domain;
    return domain;
}

int launch_domain_disable(launch_domain *domain, const char *label, bool disabled) {
    xpc_dictionary_set_bool(domain->disabled, label, disabled);
    char path[DARWIN_PATH_MAX];
    state_path("disabled", domain->uid, path);
    return plist_write(domain->server->container, LAUNCH_STATE_PATH, path, domain->disabled);
}

bool launch_domain_registered(const launch_domain *domain, const char *label) {
    return xpc_dictionary_get_value(domain->registrations, label) != nullptr;
}

int launch_domain_register(launch_domain *domain, const char *label, const char *bundle, const char *path,
                           xpc_object_t plist, bool deferred) {
    xpc_object_t entry = xpc_dictionary_create_empty();
    xpc_dictionary_set_string(entry, "bundle", bundle);
    if (path) {
        xpc_dictionary_set_string(entry, "path", path);
    }
    xpc_dictionary_set_value(entry, "definition", plist);
    xpc_dictionary_set_bool(entry, "deferred", deferred);
    xpc_dictionary_set_value(domain->registrations, label, entry);
    xpc_release(entry);
    char reg_path[DARWIN_PATH_MAX];
    state_path("registrations", domain->uid, reg_path);
    return plist_write(domain->server->container, LAUNCH_STATE_PATH, reg_path, domain->registrations);
}

int launch_domain_unregister(launch_domain *domain, const char *label) {
    xpc_dictionary_set_value(domain->registrations, label, nullptr);
    char reg_path[DARWIN_PATH_MAX];
    state_path("registrations", domain->uid, reg_path);
    return plist_write(domain->server->container, LAUNCH_STATE_PATH, reg_path, domain->registrations);
}

static const struct {
    const char *name;
    int resource;
} launch_limits[] = {
    {"cpu", RLIMIT_CPU},         {"filesize", RLIMIT_FSIZE}, {"data", RLIMIT_DATA},
    {"stack", RLIMIT_STACK},     {"core", RLIMIT_CORE},      {"rss", RLIMIT_RSS},
    {"memlock", RLIMIT_MEMLOCK}, {"maxproc", RLIMIT_NPROC},  {"maxfiles", RLIMIT_NOFILE},
};

void launch_limits_describe(const darwin_services *server, xpc_object_t reply) {
    xpc_object_t limits = xpc_dictionary_create_empty();
    for (size_t i = 0; i < sizeof(launch_limits) / sizeof(*launch_limits); ++i) {
        const struct rlimit *limit = &server->limits[launch_limits[i].resource];
        xpc_object_t pair = xpc_array_create_empty();
        xpc_array_set_int64(pair, XPC_ARRAY_APPEND, (int64_t)limit->rlim_cur);
        xpc_array_set_int64(pair, XPC_ARRAY_APPEND, (int64_t)limit->rlim_max);
        xpc_dictionary_set_value(limits, launch_limits[i].name, pair);
        xpc_release(pair);
    }
    xpc_dictionary_set_value(reply, "limits", limits);
    xpc_release(limits);
}

static int limit_resource(const char *name) {
    for (size_t i = 0; i < sizeof(launch_limits) / sizeof(*launch_limits); ++i) {
        if (!strcmp(launch_limits[i].name, name)) {
            return launch_limits[i].resource;
        }
    }
    return -1;
}

int launch_limits_set(darwin_services *server, xpc_object_t limits) {
    if (!limits || xpc_get_type(limits) != XPC_TYPE_DICTIONARY) {
        return EINVAL;
    }
    struct rlimit pending[RLIM_NLIMITS];
    struct rlimit *target = pending;
    memcpy(pending, server->limits, sizeof(pending));
    __block uint32_t mask = 0;
    __block int error = 0;
    xpc_dictionary_apply(limits, ^bool(const char *name, xpc_object_t value) {
        int resource = limit_resource(name);
        if (resource < 0 || xpc_get_type(value) != XPC_TYPE_ARRAY || xpc_array_get_count(value) != 2 ||
            xpc_get_type(xpc_array_get_value(value, 0)) != XPC_TYPE_INT64 ||
            xpc_get_type(xpc_array_get_value(value, 1)) != XPC_TYPE_INT64) {
            error = EINVAL;
            return false;
        }
        int64_t soft = xpc_array_get_int64(value, 0);
        int64_t hard = xpc_array_get_int64(value, 1);
        if (soft < 0 || hard < 0 || (rlim_t)soft > (rlim_t)hard) {
            error = EINVAL;
            return false;
        }
        target[resource] = (struct rlimit){(rlim_t)soft, (rlim_t)hard};
        mask |= 1u << resource;
        return true;
    });
    if (error) {
        return error;
    }
    memcpy(server->limits, pending, sizeof(pending));
    server->limits_set |= mask;
    return 0;
}

int launch_config_set(darwin_services *server, bool system, const char *parameter, const char *value) {
    if (!parameter || !value) {
        return EINVAL;
    }
    xpc_object_t config = system ? server->system_config : server->user_config;
    if (!strcmp(parameter, "umask")) {
        char *end;
        unsigned long mask = strtoul(value, &end, 8);
        if (end == value || *end || mask > ACCESSPERMS) {
            return EINVAL;
        }
        xpc_dictionary_set_int64(config, "Umask", (int64_t)mask);
    } else if (!strcmp(parameter, "path")) {
        if (*value) {
            xpc_dictionary_set_string(config, "PathEnvironmentVariable", value);
        } else {
            xpc_dictionary_set_value(config, "PathEnvironmentVariable", nullptr);
        }
    } else {
        return EINVAL;
    }
    const char *path = system ? LAUNCH_STATE_PATH "/config/system.plist" : LAUNCH_STATE_PATH "/config/user.plist";
    return plist_write(server->container, LAUNCH_STATE_PATH "/config", path, config);
}

static bool loads_in_session(xpc_object_t plist) {
    xpc_object_t types = xpc_dictionary_get_value(plist, "LimitLoadToSessionType");
    if (!types) {
        return true;
    }
    static const char *const sessions[] = {"Aqua", "Background"};
    bool list = xpc_get_type(types) == XPC_TYPE_ARRAY;
    for (size_t i = 0; i < (list ? xpc_array_get_count(types) : 1); ++i) {
        const char *type = list ? xpc_array_get_string(types, i) : xpc_string_get_string_ptr(types);
        for (size_t j = 0; type && j < sizeof(sessions) / sizeof(*sessions); ++j) {
            if (!strcmp(type, sessions[j])) {
                return true;
            }
        }
    }
    return false;
}

static bool hardware_is(const char *key, xpc_object_t wanted) {
    if (xpc_get_type(wanted) == XPC_TYPE_STRING) {
        const char *string = xpc_string_get_string_ptr(wanted);
        const darwin_identity *identity = darwin_identity_current();
        return !strcmp(key, "model") ? !strcmp(string, identity->model)
                                     : !strcmp(key, "machine") && !strcmp(string, identity->machine);
    }
    char name[128];
    int64_t value = 0;
    size_t size = sizeof(value);
    snprintf(name, sizeof(name), "hw.%s", key);
    return xpc_get_type(wanted) == XPC_TYPE_INT64 && sysctlbyname(name, &value, &size, nullptr, 0) == 0 &&
           value == xpc_int64_get_value(wanted);
}

static bool hardware_listed(const char *key, xpc_object_t values) {
    if (xpc_get_type(values) != XPC_TYPE_ARRAY) {
        return hardware_is(key, values);
    }
    return !xpc_array_apply(values, ^bool(size_t, xpc_object_t value) { return !hardware_is(key, value); });
}

static bool loads_on_hardware(xpc_object_t plist) {
    xpc_object_t only = xpc_dictionary_get_dictionary(plist, "LimitLoadToHardware");
    xpc_object_t except = xpc_dictionary_get_dictionary(plist, "LimitLoadFromHardware");
    return (!only || xpc_dictionary_apply(
                         only, ^bool(const char *key, xpc_object_t values) { return hardware_listed(key, values); })) &&
           (!except || xpc_dictionary_apply(except, ^bool(const char *key, xpc_object_t values) {
               return !hardware_listed(key, values);
           }));
}

int launch_job_load(launch_domain *domain, const char *path, xpc_object_t plist, bool force, launch_job **out) {
    const char *label = xpc_dictionary_get_string(plist, "Label");
    xpc_object_t arguments = xpc_dictionary_get_array(plist, "ProgramArguments");
    if (!label || !*label ||
        (!xpc_dictionary_get_string(plist, "Program") && (!arguments || !xpc_array_get_count(arguments)))) {
        return EINVAL;
    }
    if (domain->uid != LAUNCH_SYSTEM && !loads_in_session(plist)) {
        return LAUNCH_ERROR_SESSION;
    }
    if (!loads_on_hardware(plist)) {
        return LAUNCH_ERROR_HARDWARE;
    }
    bool disabled = xpc_dictionary_get_bool(plist, "Disabled");
    condition(domain->disabled, label, &disabled);
    if (disabled && !force) {
        return LAUNCH_ERROR_DISABLED;
    }
    if (launch_job_find(domain, label)) {
        return EEXIST;
    }
    launch_job *job = calloc(1, sizeof(*job));
    job->domain = domain;
    job->label = strdup(label);
    job->path = path ? strdup(path) : nullptr;
    job->plist = xpc_retain(plist);
    job->next = domain->jobs;
    domain->jobs = job;
    *out = job;
    domain_settle(domain);
    return 0;
}

static void directory_load_file(launch_domain *domain, const char *directory, const char *name) {
    static const char suffix[] = ".plist";
    size_t length = strlen(name);
    if (*name == '.' || length < sizeof(suffix) || strcmp(name + length - strlen(suffix), suffix)) {
        return;
    }
    char path[DARWIN_PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", directory, name);
    xpc_object_t plist = plist_read(domain->server->container, path);
    launch_job *job;
    int error = plist ? launch_job_load(domain, path, plist, false, &job) : EINVAL;
    if (error && error != LAUNCH_ERROR_DISABLED && error != LAUNCH_ERROR_SESSION && error != LAUNCH_ERROR_HARDWARE) {
        darwin_log("launchd: %s: %s\n", path, strerror(error));
    }
    if (plist) {
        xpc_release(plist);
    }
}

static void directory_load(launch_domain *domain, const char *directory) {
    DARWIN_NODE(node);
    char **names;
    size_t count;
    if (!darwin_namespace_resolve(domain->server->container, directory, true, &node) || !node.exists ||
        !S_ISDIR(node.host.st_mode) || darwin_node_names(&node, &names, &count) != 0) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        directory_load_file(domain, directory, names[i]);
    }
    darwin_names_free(names, count);
}

static void registrations_load(launch_domain *domain) {
    xpc_dictionary_apply(domain->registrations, ^bool(const char *label, xpc_object_t entry) {
        if (xpc_get_type(entry) != XPC_TYPE_DICTIONARY) {
            return true;
        }
        const char *bundle = xpc_dictionary_get_string(entry, "bundle");
        xpc_object_t plist = xpc_dictionary_get_dictionary(entry, "definition");
        if (!bundle || !plist) {
            return true;
        }
        DARWIN_NODE(node);
        if (!darwin_namespace_resolve(domain->server->container, bundle, true, &node) || !node.exists) {
            return true;
        }
        launch_job *job;
        int error = launch_job_load(domain, xpc_dictionary_get_string(entry, "path"), plist, false, &job);
        if (error && error != LAUNCH_ERROR_DISABLED && error != LAUNCH_ERROR_SESSION &&
            error != LAUNCH_ERROR_HARDWARE && error != EEXIST) {
            darwin_log("launchd: %s: %s\n", label, strerror(error));
        }
        return true;
    });
}

static void domain_activate(launch_domain *domain) {
    for (launch_job *job = domain->jobs; job; job = job->next) {
        launch_job_activate(job);
    }
}

void swipterm_darwin_start_services(darwin_container *container, const char *user) {
    darwin_services *server = container->services;
    darwin_cred cred;
    uid_t uid = darwin_users_login(container, user, &cred) == 0 ? cred.uid : LAUNCH_SYSTEM;
    dispatch_async(server->queue, ^{
        if (!server->broker || server->login != LAUNCH_SYSTEM) {
            return;
        }
        server->login = uid;
        domain_activate(launch_domain_open(server, LAUNCH_SYSTEM));
        if (uid == LAUNCH_SYSTEM) {
            return;
        }
        launch_domain *domain = launch_domain_open(server, uid);
        char home[DARWIN_PATH_MAX], agents[DARWIN_PATH_MAX];
        if (darwin_users_home(container, uid, home, nullptr) == 0) {
            snprintf(agents, sizeof(agents), "%s/Library/LaunchAgents", home);
            directory_load(domain, agents);
        }
        directory_load(domain, "/Library/LaunchAgents");
        directory_load(domain, "/System/Library/LaunchAgents");
        directory_load(domain, "/Library/Apple/System/Library/LaunchAgents");
        registrations_load(domain);
        domain_activate(domain);
    });
}

void darwin_launch_mounted(darwin_container *container) {
    darwin_services *server = container->services;
    if (!server) {
        return;
    }
    dispatch_async(server->queue, ^{
        for (launch_domain *domain = server->domains; domain; domain = domain->next) {
            for (launch_job *job = domain->jobs; job; job = job->next) {
                if (job->active && xpc_dictionary_get_bool(job->plist, "StartOnMount")) {
                    launch_job_schedule(job, "mount");
                }
            }
        }
    });
}

void darwin_launchd_start(darwin_services *server) {
    server->login = LAUNCH_SYSTEM;
    for (size_t i = 0; i < sizeof(launch_limits) / sizeof(*launch_limits); ++i) {
        int resource = launch_limits[i].resource;
        if (getrlimit(resource, &server->limits[resource]) != 0) {
            server->limits[resource] = (struct rlimit){RLIM_INFINITY, RLIM_INFINITY};
        }
    }
    rlim_t max_files = (rlim_t)server->container->registry->max_files;
    server->limits[RLIMIT_NOFILE].rlim_max = MIN(server->limits[RLIMIT_NOFILE].rlim_max, max_files);
    server->limits[RLIMIT_NOFILE].rlim_cur =
        MIN(server->limits[RLIMIT_NOFILE].rlim_cur, server->limits[RLIMIT_NOFILE].rlim_max);
    server->system_config =
        plist_read(server->container, LAUNCH_STATE_PATH "/config/system.plist") ?: xpc_dictionary_create_empty();
    server->user_config =
        plist_read(server->container, LAUNCH_STATE_PATH "/config/user.plist") ?: xpc_dictionary_create_empty();
    launch_domain *domain = launch_domain_open(server, LAUNCH_SYSTEM);
    directory_load(domain, "/Library/LaunchDaemons");
    directory_load(domain, "/System/Library/LaunchDaemons");
    directory_load(domain, "/Library/Apple/System/Library/LaunchDaemons");
    registrations_load(domain);
}

void darwin_launchd_stop(darwin_services *server) {
    darwin_services_kill(server);
    launch_events_shutdown(server);
    if (server->system_config) {
        xpc_release(server->system_config);
        server->system_config = nullptr;
    }
    if (server->user_config) {
        xpc_release(server->user_config);
        server->user_config = nullptr;
    }
    while (server->domains) {
        launch_domain *domain = server->domains;
        server->domains = domain->next;
        while (domain->jobs) {
            launch_job *job = domain->jobs;
            domain->jobs = job->next;
            job_free(job);
        }
        xpc_release(domain->disabled);
        xpc_release(domain->registrations);
        xpc_release(domain->environment);
        free(domain);
    }
}
