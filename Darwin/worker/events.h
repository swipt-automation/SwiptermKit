#pragma once

#include "shared/common.h"

#include <mach/port.h>
#include <poll.h>
#include <sys/event.h>

int guest_poll(struct pollfd *files, nfds_t count, int timeout);
int guest_kevent(int queue, const struct kevent *changes, int change_count, struct kevent *events, int event_count,
                 const struct timespec *timeout);
int events_watch_process(pid_t process, uint32_t flags, mach_port_t port, uint64_t *watch_id);

// Drops the process watches of a queue that is about to be closed.
void events_forget(int fd);
void events_reset(void);
void events_lock(void);
void events_unlock(void);
