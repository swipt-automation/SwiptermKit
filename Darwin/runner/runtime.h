#pragma once

#include "shared/container.h"
#include "shared/program.h"

#include <pthread.h>

extern darwin_container darwin_runtime;
extern darwin_slot *darwin_self;
extern darwin_program darwin_guest;
extern char **darwin_host_env;

extern struct darwin_locks {
    pthread_mutex_t host_library;
    pthread_mutex_t route;
    pthread_mutex_t images;
    pthread_mutex_t missing;
    pthread_mutex_t xpc;
    pthread_mutex_t bundles;
    pthread_mutex_t command;
    pthread_mutex_t exec;
    pthread_mutex_t popen;
    pthread_mutex_t fd;
    pthread_mutex_t ports;
} darwin_locks;
