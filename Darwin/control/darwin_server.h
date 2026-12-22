#pragma once

#include "darwin_ipc.h"

#include <dispatch/dispatch.h>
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
    broker_peer *peers;
    service_job *jobs;
    xpc_object_t submitted;
    pthread_mutex_t command_lock;
    command *commands;
    void *images;
    void *transfers;
    bool stopping;
};

struct client {
    darwin_services *server;
    int fd;
    pid_t pid;
    dispatch_source_t reader;
    swipterm_darwin_invocation *invocation;
    client *next;
};

int darwin_unmount_device(darwin_container *container, dev_t device, uid_t uid, bool force, pid_t *busy);
void darwin_transfers_stop(darwin_services *server);
void darwin_storage_start(darwin_services *server);
void darwin_storage_stop(darwin_services *server);
int darwin_storage_mount(darwin_container *container);
void darwin_storage_receive(client *peer, ipc_packet *packet);
bool command_receive(client *peer, ipc_packet *packet);
void command_disconnect(client *peer);
int commands_publish(darwin_services *server);
void commands_free(darwin_services *server);
int broker_start(darwin_services *server);
void broker_stop(darwin_services *server);
