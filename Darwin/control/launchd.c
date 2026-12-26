#include "control/launchd.h"

#include "shared/container.h"
#include "shared/log.h"
#include "shared/namespace.h"
#include "shared/plist.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/wait.h>
#include <sysexits.h>
#include <time.h>
#include <unistd.h>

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

static service_process *start(launch_job *job, const char *instance, int socket) {
    return darwin_service_start(job->domain->server, &(service_options){
                                                         .label = job->label,
                                                         .instance = instance,
                                                         .uid = job->domain->uid,
                                                         .plist = job->plist,
                                                         .environment = job->domain->environment,
                                                         .job = job,
                                                         .socket = socket,
                                                     });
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
    launch_sockets_close(job);
    waiters_answer(job);
    xpc_release(job->plist);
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

static void disabled_path(uid_t uid, char path[DARWIN_PATH_MAX]) {
    if (uid == LAUNCH_SYSTEM) {
        strlcpy(path, LAUNCH_STATE_PATH "/disabled.plist", DARWIN_PATH_MAX);
    } else {
        snprintf(path, DARWIN_PATH_MAX, LAUNCH_STATE_PATH "/disabled.%u.plist", uid);
    }
}

static xpc_object_t plist_read(darwin_container *container, const char *path) {
    return darwin_plist_read(darwin_namespace_open(container, path, O_RDONLY | O_CLOEXEC));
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
    char path[DARWIN_PATH_MAX];
    disabled_path(uid, path);
    domain = calloc(1, sizeof(*domain));
    domain->server = server;
    domain->uid = uid;
    domain->disabled = plist_read(server->container, path) ?: xpc_dictionary_create_empty();
    domain->environment = xpc_dictionary_create_empty();
    domain->next = server->domains;
    server->domains = domain;
    return domain;
}

int launch_domain_disable(launch_domain *domain, const char *label, bool disabled) {
    xpc_dictionary_set_bool(domain->disabled, label, disabled);
    CFMutableDictionaryRef settings =
        CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    xpc_dictionary_apply(domain->disabled, ^bool(const char *name, xpc_object_t value) {
        CFStringRef key = CFStringCreateWithCString(nullptr, name, kCFStringEncodingUTF8);
        CFDictionarySetValue(settings, key, xpc_bool_get_value(value) ? kCFBooleanTrue : kCFBooleanFalse);
        CFRelease(key);
        return true;
    });
    CFDataRef data = CFPropertyListCreateData(nullptr, settings, kCFPropertyListXMLFormat_v1_0, 0, nullptr);
    CFRelease(settings);
    char path[DARWIN_PATH_MAX];
    disabled_path(domain->uid, path);
    darwin_container *container = domain->server->container;
    int error =
        swipterm_darwin_make_directory(container, LAUNCH_STATE_PATH, 0755, true)
            ?: swipterm_darwin_write_file(container, path, CFDataGetBytePtr(data), (size_t)CFDataGetLength(data), 0644);
    CFRelease(data);
    return error;
}

int launch_job_load(launch_domain *domain, const char *path, xpc_object_t plist, bool force, launch_job **out) {
    const char *label = xpc_dictionary_get_string(plist, "Label");
    xpc_object_t arguments = xpc_dictionary_get_array(plist, "ProgramArguments");
    if (!label || !*label ||
        (!xpc_dictionary_get_string(plist, "Program") && (!arguments || !xpc_array_get_count(arguments)))) {
        return EINVAL;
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

static void directory_load(launch_domain *domain, const char *directory) {
    darwin_container *container = domain->server->container;
    int fd = darwin_namespace_open(container, directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *listing = fd < 0 ? nullptr : fdopendir(fd);
    if (!listing) {
        return;
    }
    static const char suffix[] = ".plist";
    for (struct dirent *entry; (entry = readdir(listing));) {
        size_t length = strlen(entry->d_name);
        if (*entry->d_name == '.' || length < sizeof(suffix) ||
            strcmp(entry->d_name + length - strlen(suffix), suffix)) {
            continue;
        }
        char path[DARWIN_PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name);
        xpc_object_t plist = plist_read(container, path);
        launch_job *job;
        int error = !plist ? EINVAL : loads_in_session(plist) ? launch_job_load(domain, path, plist, false, &job) : 0;
        if (error && error != LAUNCH_ERROR_DISABLED) {
            darwin_log("launchd: %s: %s\n", path, strerror(error));
        }
        if (plist) {
            xpc_release(plist);
        }
    }
    closedir(listing);
}

static void domain_activate(launch_domain *domain) {
    for (launch_job *job = domain->jobs; job; job = job->next) {
        launch_job_activate(job);
    }
}

void swipterm_darwin_start_services(darwin_container *container, const char *user) {
    darwin_services *server = container->services;
    darwin_cred cred;
    uid_t uid = darwin_users_login(container, user, &cred) ? cred.uid : LAUNCH_SYSTEM;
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
        if (darwin_users_home(container, uid, home, nullptr)) {
            snprintf(agents, sizeof(agents), "%s/Library/LaunchAgents", home);
            directory_load(domain, agents);
        }
        directory_load(domain, "/Library/LaunchAgents");
        directory_load(domain, "/System/Library/LaunchAgents");
        directory_load(domain, "/Library/Apple/System/Library/LaunchAgents");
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
    launch_domain *domain = launch_domain_open(server, LAUNCH_SYSTEM);
    directory_load(domain, "/Library/LaunchDaemons");
    directory_load(domain, "/System/Library/LaunchDaemons");
    directory_load(domain, "/Library/Apple/System/Library/LaunchDaemons");
}

void darwin_launchd_stop(darwin_services *server) {
    darwin_services_kill(server);
    while (server->domains) {
        launch_domain *domain = server->domains;
        server->domains = domain->next;
        while (domain->jobs) {
            launch_job *job = domain->jobs;
            domain->jobs = job->next;
            job_free(job);
        }
        xpc_release(domain->disabled);
        xpc_release(domain->environment);
        free(domain);
    }
}
