#pragma once

#include "shared/fs_protocol.h"

#include <sys/event.h>

struct fs_client;

typedef enum {
    KEVENT_LEGACY,
    KEVENT_64,
    KEVENT_QOS,
} kevent_type;

typedef struct {
    int fd;
    kevent_type type;
    unsigned flags;
    void *data_out;
    size_t *data_available;
} kevent_call;

int darwin_kevent(const kevent_call *call, const uint8_t *changes, int change_count, uint8_t *events, int event_count,
                  const struct timespec *timeout);
int shim_kevent(int fd, const struct kevent *changes, int change_count, struct kevent *events, int event_count,
                const struct timespec *timeout);

int darwin_kqueue_created(int fd);
// Makes `fd`, which the kernel copied from `source`, a descriptor of the same queue.
void darwin_kqueue_copied(int source, int fd);
bool darwin_kqueue_contains(int fd);
// Drops what a descriptor that is about to be closed watches, or how it is watched.
void darwin_kqueue_forget(int fd);
// Tells that the program changed the offset in a file.
void darwin_kqueue_moved(const struct fs_client *client, apfs_ino_t ino);
#ifdef DARWIN_WORKER
// XNU gives no kqueue to the program that execve(2) starts, whatever the flags of its descriptors are.
void darwin_kqueue_close_all(void);
#else
void darwin_kqueue_fork_child(void);
#endif
