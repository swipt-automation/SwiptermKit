#pragma once

#include "control/server.h"
#include "shared/directory.h"
#include "shared/program.h"

typedef struct launch_domain launch_domain;
typedef struct launch_job launch_job;
typedef struct launch_socket launch_socket;
typedef struct launch_waiter launch_waiter;
typedef struct launch_watch launch_watch;

// The domain of the daemons. Every other domain belongs to the user with its identifier.
enum : uid_t { LAUNCH_SYSTEM = (uid_t)-1 };

#define LAUNCH_STATE_PATH "/private/var/db/com.apple.xpc.launchd"

// Error numbers of launchd that launchctl(1) describes.
enum {
    LAUNCH_ERROR_NO_DOMAIN = 112,
    LAUNCH_ERROR_NOT_FOUND = 113,
    LAUNCH_ERROR_DISABLED = 119,
};

// All of this belongs to the queue of the services.

struct service_process {
    darwin_services *server;
    // Identifies a service that a bundle declares. NULL for that of a job.
    char *key;
    char *label;
    char *version;
    char *instance;
    launch_job *job;
    uid_t uid;
    pid_t pid;
    pid_t owner_pid;
    bool published;
    dispatch_source_t exit;
    dispatch_source_t owner;
    dispatch_source_t deadline;
    service_process *next;
};

typedef struct {
    const char *key;
    const char *label;
    const char *version;
    const char *instance;
    uid_t uid;
    xpc_object_t plist;
    xpc_object_t environment;
    launch_job *job;
    pid_t owner_pid;
    // The standard descriptors of an inetd service, or -1.
    int socket;
} service_options;

service_process *darwin_service_start(darwin_services *server, const service_options *options);
int darwin_service_kill(const service_process *process, int signal);
// Ends the process with SIGTERM, and with SIGKILL after `timeout` seconds unless that is 0.
void darwin_service_stop(service_process *process, int64_t timeout);
void darwin_services_kill(darwin_services *server);

struct launch_domain {
    darwin_services *server;
    uid_t uid;
    // The settings of launchctl(1) enable and disable, which replace those of the jobs.
    xpc_object_t disabled;
    xpc_object_t environment;
    launch_job *jobs;
    launch_domain *next;
};

// A request that is answered once the process of the job ended.
struct launch_waiter {
    xpc_connection_t connection;
    xpc_object_t reply;
    launch_waiter *next;
};

struct launch_job {
    launch_domain *domain;
    char *label;
    // NULL when a program submitted the job.
    char *path;
    // What the program that submitted the job calls itself as a manager of jobs, or NULL.
    char *manager;
    xpc_object_t plist;
    service_process *process;
    // Whether conditions other than a message may start it.
    bool active;
    bool removed;
    bool relaunch;
    bool exited;
    int status;
    unsigned runs;
    uint64_t started;
    const char *reason;
    dispatch_source_t delay;
    dispatch_source_t interval;
    dispatch_source_t calendar;
    launch_socket *sockets;
    launch_watch *watches;
    launch_waiter *waiters;
    launch_job *next;
};

struct launch_socket {
    launch_job *job;
    char *name;
    // The path that a socket of the file system has in the container.
    char *path;
    int fd;
    bool suspended;
    bool activated;
    dispatch_source_t source;
    // Fires when the host takes a listener away. NULL for a socket that does not listen.
    dispatch_source_t lost;
    launch_socket *next;
};

void darwin_launchd_start(darwin_services *server);
void darwin_launchd_stop(darwin_services *server);
void darwin_launch_mounted(darwin_container *container);
void darwin_launch_ended(launch_job *job, bool main, int status);
// Performs a request of launchctl(1) and its interfaces. Returns false when a process has to end before the answer.
bool darwin_launch_request(darwin_services *server, pid_t pid, const darwin_cred *cred, xpc_connection_t connection,
                           xpc_object_t message, xpc_object_t reply);
launch_job *darwin_launch_providing(darwin_services *server, uid_t uid, bool privileged, const char *name);
service_process *darwin_launch_demand(launch_job *job, const char *instance);

// Adds the variables of launchctl(1) setenv to those of a session. Returns NULL when there are none.
const char **darwin_launch_session(darwin_container *container, uid_t uid, const char *const *environment);
void darwin_strings_free(const char **strings);

launch_domain *launch_domain_find(const darwin_services *server, uid_t uid);
// Creates the domain unless it exists.
launch_domain *launch_domain_open(darwin_services *server, uid_t uid);
int launch_domain_disable(launch_domain *domain, const char *label, bool disabled);
launch_job *launch_job_find(const launch_domain *domain, const char *label);
// Refuses a disabled job unless `force` is set.
int launch_job_load(launch_domain *domain, const char *path, xpc_object_t plist, bool force, launch_job **out);
void launch_job_activate(launch_job *job);
void launch_job_start(launch_job *job, const char *reason);
// Starts the job once its last start is long enough ago, unless it runs.
void launch_job_schedule(launch_job *job, const char *reason);
// Decides what happens to a job that does not run.
void launch_job_settle(launch_job *job);
void launch_job_remove(launch_job *job);
int64_t launch_job_exit_timeout(const launch_job *job);
int64_t launch_job_throttle(const launch_job *job);

void launch_triggers_start(launch_job *job);
void launch_triggers_stop(launch_job *job);
bool launch_path_exists(launch_job *job, const char *path);
bool launch_queue_pending(launch_job *job);

void launch_sockets_open(launch_job *job);
void launch_sockets_close(launch_job *job);
void launch_sockets_resume(launch_job *job);
void launch_sockets_suspend(launch_job *job);
int launch_sockets_activate(launch_job *job, const char *name, xpc_object_t descriptors);
// Adds an array with the descriptors of each name to `sockets`.
int launch_sockets_activate_all(launch_job *job, xpc_object_t sockets);
