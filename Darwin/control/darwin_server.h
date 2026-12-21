#pragma once

#include "darwin_ipc.h"

#include <dispatch/dispatch.h>

typedef struct darwin_services darwin_services;
typedef struct client client;
typedef struct service_job service_job;
typedef struct command command;
typedef struct relayed_port relayed_port;

struct darwin_services {
    darwin_container *container;
    dispatch_queue_t queue;
    dispatch_group_t group;
    dispatch_source_t listener;
    mach_port_t port_relay;
    dispatch_source_t port_source;
    relayed_port *ports;
    client *clients;
    service_job *jobs;
    pthread_mutex_t command_lock;
    command *commands;
};

struct client {
    darwin_services *server;
    int fd;
    pid_t pid;
    dispatch_source_t reader;
    swipterm_darwin_invocation *invocation;
    service_job *job;
    char *name;
    char *endpoint;
    client *next;
};

void client_close(client *peer);
bool command_receive(client *peer, ipc_packet *packet);
void command_disconnect(client *peer);
int commands_publish(darwin_services *server);
void commands_free(darwin_services *server);
bool broker_receive(client *peer, ipc_packet *packet);
void broker_stop(darwin_services *server);
