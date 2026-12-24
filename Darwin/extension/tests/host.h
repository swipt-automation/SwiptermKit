#pragma once

#include "LibSwiptermDarwinExtension.h"

#include <pthread.h>

// Runs containers whose workers are child processes of this one.

enum { HOST_WORKERS = 4096 };

typedef struct {
    pthread_mutex_t lock;
    pthread_mutex_t signing;
    pthread_cond_t changed;
    swipterm_darwin_container *container;
    char worker_path[PATH_MAX];
    pid_t workers[HOST_WORKERS];
    size_t launches;
    useconds_t launch_delay;
    pid_t exited[HOST_WORKERS];
    int statuses[HOST_WORKERS];
    size_t exit_count;
    // Terminal events that nobody waited for yet.
    uint32_t events;

    struct {
        dev_t device;
        ino_t file;
        off_t offset;
        int fd;
        char path[PATH_MAX];
        uint8_t digest[32];
    } signatures[64];

    size_t signature_count;
    _Atomic bool refuses;
} host;

void host_open(host *host, const char *worker, const char *system, const char *data, bool sign);
void host_close(host *host);
pid_t host_spawn(host *host, const char *const *argv, const int stdio[3], bool session);
// Returns -1 when the process does not end in time.
int host_wait(host *host, pid_t process);
void host_wait_terminal(host *host, uint32_t events);
