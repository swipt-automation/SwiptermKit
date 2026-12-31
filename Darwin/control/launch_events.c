#include "control/launchd.h"
#include "shared/ipc.h"
#include "shared/log.h"
#include "shared/plist.h"

#include <errno.h>
#include <fcntl.h>
#include <notify.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define NOTIFYD_STREAM "com.apple.notifyd.matching"
#define DISTNOTED_STREAM "com.apple.distnoted.matching"

// One of the descriptors in LaunchEvents.
struct launch_event {
    const char *stream;
    char *name;
    xpc_object_t descriptor;
    // Of notify(3), or NOTIFY_TOKEN_INVALID.
    int token;
    // What the job did not receive yet, or NULL.
    xpc_object_t pending;
    launch_event *next;
};

struct launch_subscriber {
    char *stream;
    xpc_connection_t connection;
    launch_subscriber *next;
};

static launch_subscriber *subscriber_find(const launch_job *job, const char *stream) {
    for (launch_subscriber *subscriber = job->subscribers; subscriber; subscriber = subscriber->next) {
        if (!strcmp(subscriber->stream, stream)) {
            return subscriber;
        }
    }
    return nullptr;
}

// Takes over `message`.
static void event_deliver(launch_job *job, launch_event *event, xpc_object_t message) {
    xpc_dictionary_set_string(message, "XPCEventName", event->name);
    const launch_subscriber *subscriber = subscriber_find(job, event->stream);
    if (subscriber) {
        xpc_connection_send_message(subscriber->connection, message);
        xpc_release(message);
        return;
    }
    if (event->pending) {
        xpc_release(event->pending);
    }
    event->pending = message;
    launch_job_schedule(job, "launch event");
}

bool launch_events_pending(const launch_job *job) {
    for (const launch_event *event = job->events; event; event = event->next) {
        if (event->pending) {
            return true;
        }
    }
    return false;
}

void launch_events_subscribe(launch_job *job, const char *stream, xpc_connection_t connection) {
    launch_subscriber *subscriber = subscriber_find(job, stream);
    if (subscriber) {
        xpc_release(subscriber->connection);
    } else {
        subscriber = calloc(1, sizeof(*subscriber));
        subscriber->stream = strdup(stream);
        subscriber->next = job->subscribers;
        job->subscribers = subscriber;
    }
    subscriber->connection = xpc_retain(connection);
    for (launch_event *event = job->events; event; event = event->next) {
        if (event->pending && !strcmp(event->stream, stream)) {
            xpc_connection_send_message(connection, event->pending);
            xpc_release(event->pending);
            event->pending = nullptr;
        }
    }
}

void launch_events_unsubscribe(launch_job *job) {
    while (job->subscribers) {
        launch_subscriber *subscriber = job->subscribers;
        job->subscribers = subscriber->next;
        xpc_release(subscriber->connection);
        free(subscriber->stream);
        free(subscriber);
    }
}

// MARK: - Notifications

static void notified(darwin_services *server, int token) {
    for (launch_domain *domain = server->domains; domain; domain = domain->next) {
        for (launch_job *job = domain->jobs; job; job = job->next) {
            for (launch_event *event = job->events; event; event = event->next) {
                if (event->token != token) {
                    continue;
                }
                uint64_t state = 0;
                notify_get_state(token, &state);
                xpc_object_t message = xpc_dictionary_create_empty();
                xpc_dictionary_set_string(message, "Notification",
                                          xpc_dictionary_get_string(event->descriptor, "Notification"));
                xpc_dictionary_set_uint64(message, "_State", state);
                event_deliver(job, event, message);
                return;
            }
        }
    }
}

static int watch_notification(launch_job *job, launch_event *event) {
    const char *notification = xpc_dictionary_get_string(event->descriptor, "Notification");
    if (!notification) {
        return EINVAL;
    }
    darwin_services *server = job->domain->server;
    char *name = darwin_notify_name(server->container, notification);
    // A block that is already on the queue still runs after notify_cancel.
    uint32_t status =
        notify_register_dispatch(name, &event->token, server->queue, ^(int token) { notified(server, token); });
    free(name);
    if (status != NOTIFY_STATUS_OK) {
        event->token = NOTIFY_TOKEN_INVALID;
        return EIO;
    }
    return 0;
}

// MARK: - Distributed notifications

static bool describes(xpc_object_t descriptor, const char *key, const char *value) {
    const char *wanted = xpc_dictionary_get_string(descriptor, key);
    return !wanted || (value && !strcmp(wanted, value));
}

static void distributed(darwin_services *server, xpc_object_t notification) {
    const char *name = xpc_dictionary_get_string(notification, "name");
    const char *object = xpc_dictionary_get_string(notification, "object");
    xpc_object_t info = xpc_dictionary_get_dictionary(notification, "userInfo");
    for (launch_domain *domain = server->domains; name && domain; domain = domain->next) {
        for (launch_job *job = domain->jobs; job; job = job->next) {
            for (launch_event *event = job->events; event; event = event->next) {
                if (strcmp(event->stream, DISTNOTED_STREAM) || !describes(event->descriptor, "Name", name) ||
                    !describes(event->descriptor, "Object", object)) {
                    continue;
                }
                xpc_object_t message = xpc_dictionary_create_empty();
                xpc_dictionary_set_string(message, "Name", name);
                if (object) {
                    xpc_dictionary_set_string(message, "Object", object);
                }
                if (info) {
                    xpc_dictionary_set_value(message, "UserInfo", info);
                }
                event_deliver(job, event, message);
            }
        }
    }
}

static xpc_object_t distributed_read(int fd) {
    struct timeval timeout = {.tv_sec = 5};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    size_t length = 0, capacity = 4096;
    uint8_t *data = malloc(capacity);
    ssize_t count;
    while ((count = read(fd, data + length, capacity - length)) > 0) {
        length += (size_t)count;
        if (length == capacity) {
            capacity *= 2;
            data = realloc(data, capacity);
        }
    }
    xpc_object_t notification = count == 0 && length ? xpc_create_from_plist(data, length) : nullptr;
    free(data);
    if (notification && xpc_get_type(notification) != XPC_TYPE_DICTIONARY) {
        xpc_release(notification);
        notification = nullptr;
    }
    return notification;
}

static void distributed_accept(darwin_services *server, int listener) {
    int fd;
    while ((fd = ipc_accept(listener)) >= 0) {
        fcntl(fd, F_SETFL, 0);
        dispatch_group_enter(server->group);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            xpc_object_t notification = distributed_read(fd);
            close(fd);
            dispatch_async(server->queue, ^{
                if (notification) {
                    distributed(server, notification);
                    xpc_release(notification);
                }
                dispatch_group_leave(server->group);
            });
        });
    }
}

// Listens where Foundation in the container posts to, next to the sockets of the processes.
static int distributed_listen(darwin_services *server) {
    if (server->distributed) {
        return 0;
    }
    darwin_container *container = server->container;
    const char *directory = container->registry->socket_dir;
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/notify", *directory ? directory : container->run_path);
    if (mkdir(path, 0700) != 0 && errno != EEXIST) {
        return errno;
    }
    strlcat(path, "/launchd", sizeof(path));
    unlink(path);
    int fd = ipc_socket(container, "notify/launchd", true);
    if (fd < 0) {
        return errno;
    }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    dispatch_group_enter(server->group);
    server->distributed = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0, server->queue);
    dispatch_source_set_event_handler(server->distributed, ^{ distributed_accept(server, fd); });
    dispatch_source_set_cancel_handler(server->distributed, ^{
        close(fd);
        dispatch_group_leave(server->group);
    });
    dispatch_activate(server->distributed);
    return 0;
}

void launch_events_shutdown(darwin_services *server) {
    if (server->distributed) {
        dispatch_source_cancel(server->distributed);
        dispatch_release(server->distributed);
        server->distributed = nullptr;
    }
}

// MARK: - Jobs

static void event_add(launch_job *job, const char *stream, const char *name, xpc_object_t descriptor) {
    launch_event *event = calloc(1, sizeof(*event));
    event->stream = stream;
    event->name = strdup(name);
    event->descriptor = descriptor;
    event->token = NOTIFY_TOKEN_INVALID;
    event->next = job->events;
    job->events = event;
    int error =
        !strcmp(stream, NOTIFYD_STREAM) ? watch_notification(job, event) : distributed_listen(job->domain->server);
    if (error) {
        darwin_log("launchd: %s: event %s: %s\n", job->label, name, strerror(error));
    }
}

void launch_events_start(launch_job *job) {
    static const char *const streams[] = {NOTIFYD_STREAM, DISTNOTED_STREAM};
    xpc_object_t events = xpc_dictionary_get_dictionary(job->plist, "LaunchEvents");
    if (!events) {
        return;
    }
    xpc_dictionary_apply(events, ^bool(const char *name, xpc_object_t descriptors) {
        const char *stream = nullptr;
        for (size_t i = 0; i < sizeof(streams) / sizeof(*streams); ++i) {
            if (!strcmp(name, streams[i])) {
                stream = streams[i];
            }
        }
        if (!stream || xpc_get_type(descriptors) != XPC_TYPE_DICTIONARY) {
            darwin_log("launchd: %s: no events of %s\n", job->label, name);
            return true;
        }
        xpc_dictionary_apply(descriptors, ^bool(const char *event, xpc_object_t descriptor) {
            if (xpc_get_type(descriptor) == XPC_TYPE_DICTIONARY) {
                event_add(job, stream, event, descriptor);
            }
            return true;
        });
        return true;
    });
}

void launch_events_stop(launch_job *job) {
    launch_events_unsubscribe(job);
    while (job->events) {
        launch_event *event = job->events;
        job->events = event->next;
        if (event->token != NOTIFY_TOKEN_INVALID) {
            notify_cancel(event->token);
        }
        if (event->pending) {
            xpc_release(event->pending);
        }
        free(event->name);
        free(event);
    }
}
