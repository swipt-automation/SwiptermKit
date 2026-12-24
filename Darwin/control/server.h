#pragma once

#include "shared/container.h"
#include "shared/ipc.h"

#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <pthread.h>
#include <xpc/xpc.h>

typedef struct darwin_services darwin_services;
typedef struct client client;
typedef struct service_job service_job;
typedef struct broker_peer broker_peer;
typedef struct command command;

struct darwin_services {
    darwin_container *container;
    dispatch_queue_t queue;
    dispatch_group_t group;
    dispatch_source_t listener;
    client *clients;
    xpc_connection_t broker;
    mach_port_t broker_port;
    broker_peer *peers;
    service_job *jobs;
    xpc_object_t submitted;
    pthread_mutex_t command_lock;
    command *commands;
};

struct client {
    darwin_services *server;
    int fd;
    pid_t pid;
    dispatch_source_t reader;
    swipterm_darwin_invocation *invocation;
    client *next;
};

struct utmpx;

int darwin_services_start(darwin_container *container, char **error_message);
void darwin_services_shutdown(darwin_container *container);
void darwin_services_free(darwin_container *container);
void darwin_services_stop(darwin_container *container);

int darwin_spawn_service(darwin_container *container, const swipterm_darwin_spawn_options *options, pid_t *pid_out,
                         char **error_message);

bool darwin_command_receive(client *peer, ipc_packet *packet);
void darwin_command_disconnect(client *peer);
int darwin_commands_publish(darwin_services *server);
void darwin_commands_free(darwin_services *server);

int darwin_broker_start(darwin_services *server);
void darwin_broker_stop(darwin_services *server);
void darwin_broker_process_ended(darwin_services *server, pid_t process);

typedef struct darwin_login darwin_login;

// Records a login that lasts until darwin_login_end.
int darwin_login_begin(darwin_container *container, const char *user, const char *line, pid_t pid, darwin_login **out);
void darwin_login_end(darwin_login *login);
int darwin_login_start(darwin_container *container, const swipterm_darwin_spawn_options *options, pid_t pid);
int darwin_utmpx_boot(darwin_container *container, char **error_message);
int darwin_utmpx_write(darwin_container *container, struct utmpx *record);
