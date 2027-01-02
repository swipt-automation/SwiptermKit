#include "worker/events.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/vfd.h"
#include "runner/process/process.h"
#include "shared/allocation.h"
#include "shared/copy.h"
#include "shared/wait.h"
#include "shared/wait_limit.h"
#include "worker/control.h"
#include "worker/process.h"
#include "worker/shim.h"
#include "worker/terminal.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/select.h>

// MARK: - Terminals

typedef enum : uint32_t {
    STATE_READABLE = 1 << 0,
    STATE_ENDED = 1 << 1,
} terminal_state;

static uint32_t state_of(const darwin_pty_handle *handle) {
    const darwin_pty_page *page = handle->page;
    bool ended = handle->endpoint.master ? page->master_eof != 0
                                         : page->master_closed || page->revoked_gen > handle->endpoint.revoked_gen;
    return (ended ? STATE_ENDED | STATE_READABLE : 0) |
           (darwin_client_pty_available(worker_process.broker, handle) ? STATE_READABLE : 0);
}

// Tells what a terminal has, or returns false for another descriptor.
static bool peek(int fd, uint32_t *state) {
    darwin_pty_handle handle;
    if (!terminal_enter(fd, &handle)) {
        return false;
    }
    *state = state_of(&handle);
    terminal_leave();
    return true;
}

// The same once the kernel reported that a wake byte is there.
static bool confirm(int fd, uint32_t *state) {
    darwin_pty_handle handle;
    if (!terminal_enter(fd, &handle)) {
        return false;
    }
    *state = darwin_client_pty_readable(worker_process.broker, &handle, fd) ? STATE_READABLE | state_of(&handle) : 0;
    terminal_leave();
    return true;
}

// MARK: - poll

enum : short { POLL_READ = POLLIN | POLLRDNORM };

static int poll_files(struct pollfd *files, nfds_t count, const struct timespec *timeout) {
    bool any_virtual = false;
    for (nfds_t index = 0; index < count; ++index) {
        if (files[index].fd >= 0 && darwin_vfd_is_virtual(files[index].fd)) {
            any_virtual = true;
            break;
        }
    }
    struct pollfd stack_host[64];
    struct pollfd *host = files;
    if (any_virtual) {
        host = count <= 64 ? stack_host : runtime_malloc(count * sizeof(*host));
        if (!host) {
            errno = ENOMEM;
            return -1;
        }
    }
    wait_limit limit = limit_after(timeout);
    int result_out = 0;
    for (;;) {
        bool ready = false;
        for (nfds_t index = 0; index < count; ++index) {
            if (any_virtual) {
                host[index] = files[index];
                if (files[index].fd >= 0 && darwin_vfd_is_virtual(files[index].fd)) {
                    host[index].fd = -1;
                    host[index].revents = 0;
                    if (darwin_vfd_poll_events(files[index].fd, files[index].events) != 0) {
                        ready = true;
                    }
                    continue;
                }
            }
            if (!ready) {
                uint32_t state;
                ready = (files[index].events & POLL_READ) && peek(files[index].fd, &state) && state;
            }
        }
        struct timespec storage;
        const struct timespec *remaining = limit_remaining(&limit, &storage);
        int milliseconds = -1;
        if (ready) {
            milliseconds = 0;
        } else if (remaining) {
            uint64_t left = (uint64_t)remaining->tv_sec * 1000 + (uint64_t)(remaining->tv_nsec + 999999) / 1000000;
            milliseconds = (int)MIN(left, (uint64_t)INT_MAX);
        }
        int result = wait_poll(host, count, milliseconds);
        if (wait_disturbed(result)) {
            continue;
        }
        if (result < 0) {
            result_out = -1;
            break;
        }
        int found = 0;
        for (nfds_t index = 0; index < count; ++index) {
            struct pollfd *file = &files[index];
            if (any_virtual && file->fd >= 0 && darwin_vfd_is_virtual(file->fd)) {
                file->revents = darwin_vfd_poll_events(file->fd, file->events);
                found += file->revents != 0;
                continue;
            }
            if (any_virtual) {
                file->revents = host[index].revents;
            }
            uint32_t state;
            bool terminal = file->revents & POLL_READ             ? confirm(file->fd, &state)
                            : ready && (file->events & POLL_READ) ? peek(file->fd, &state)
                                                                  : false;
            if (terminal) {
                file->revents &= ~POLL_READ;
                if (state & STATE_READABLE) {
                    file->revents |= file->events & POLL_READ;
                }
                if (state & STATE_ENDED) {
                    file->revents = (short)((file->revents & ~(POLLOUT | POLLWRBAND)) | POLLHUP);
                }
            }
            found += file->revents != 0;
        }
        if (found || (!ready && milliseconds == 0)) {
            result_out = found;
            break;
        }
    }
    if (host != files && host != stack_host) {
        runtime_free(host);
    }
    return result_out;
}

static int shim_poll(struct pollfd *files, nfds_t count, int timeout) {
    if (!darwin_fd_poll_permitted(count)) {
        return shim_fail(EINVAL);
    }
    const struct timespec time = {.tv_sec = timeout / 1000, .tv_nsec = timeout % 1000 * 1000000L};
    return copy_poll(files, count,
                     ^int(struct pollfd *copy) { return poll_files(copy, count, timeout < 0 ? nullptr : &time); });
}
WORKER_CALL_CANCELABLE(poll)

// MARK: - select

static size_t set_size(int count) {
    return (size_t)howmany(count, NFDBITS) * sizeof(fd_mask);
}

static bool set_contains(const fd_set *set, int fd) {
    return (((const fd_mask *)set)[fd / (int)NFDBITS] & (fd_mask)(1u << (fd % (int)NFDBITS))) != 0;
}

static void set_change(fd_set *set, int fd, bool present) {
    fd_mask *word = &((fd_mask *)set)[fd / (int)NFDBITS];
    fd_mask bit = (fd_mask)(1u << (fd % (int)NFDBITS));
    *word = present ? *word | bit : *word & ~bit;
}

// XNU leaves the sets alone when it fails.
static int select_host(int count, fd_set *reading, fd_set *writing, fd_set *failing, const struct timespec *timeout,
                       const sigset_t *mask, sigset_t previous) {
    wait_limit limit = limit_after(timeout);
    struct timespec storage;
    for (;;) {
        int result = wait_pselect(count, reading, writing, failing, timeout, mask);
        if (!(mask ? wait_masked_disturbed(result, previous) : wait_disturbed(result))) {
            return result;
        }
        timeout = limit_remaining(&limit, &storage);
    }
}

// With `mask`, the thread blocks `previous` before and after.
static int select_files(int count, fd_set *reading, fd_set *writing, fd_set *failing, const struct timespec *timeout,
                        const sigset_t *mask, sigset_t previous) {
    if (!reading && !writing && !failing) {
        return select_host(count, reading, writing, failing, timeout, mask, previous);
    }
    bool any_virtual = false;
    for (int fd = 0; fd < count; ++fd) {
        if (darwin_vfd_is_virtual(fd) &&
            ((reading && set_contains(reading, fd)) || (writing && set_contains(writing, fd)) ||
             (failing && set_contains(failing, fd)))) {
            any_virtual = true;
            break;
        }
    }
    if (!reading && !any_virtual) {
        return select_host(count, reading, writing, failing, timeout, mask, previous);
    }
    size_t size = set_size(count);
    fd_mask wanted_read[size / sizeof(fd_mask)], wanted_write[size / sizeof(fd_mask)],
        wanted_fail[size / sizeof(fd_mask)];
    if (reading) {
        memcpy(wanted_read, reading, size);
    }
    if (writing) {
        memcpy(wanted_write, writing, size);
    }
    if (failing) {
        memcpy(wanted_fail, failing, size);
    }
    wait_limit limit = limit_after(timeout);
    for (;;) {
        bool ready = false;
        int host_count = any_virtual ? 0 : count;
        for (int fd = 0; fd < count; ++fd) {
            if (any_virtual && darwin_vfd_is_virtual(fd)) {
                if (reading && set_contains((fd_set *)wanted_read, fd)) {
                    set_change(reading, fd, false);
                    ready = true;
                }
                if (writing && set_contains((fd_set *)wanted_write, fd)) {
                    set_change(writing, fd, false);
                    ready = true;
                }
                if (failing && set_contains((fd_set *)wanted_fail, fd)) {
                    set_change(failing, fd, false);
                }
                continue;
            }
            if (any_virtual && ((reading && set_contains((fd_set *)wanted_read, fd)) ||
                                (writing && set_contains((fd_set *)wanted_write, fd)) ||
                                (failing && set_contains((fd_set *)wanted_fail, fd)))) {
                host_count = fd + 1;
            }
            if (!ready && reading) {
                uint32_t state;
                ready = set_contains((fd_set *)wanted_read, fd) && peek(fd, &state) && state;
            }
        }
        struct timespec storage;
        const struct timespec *remaining = limit_remaining(&limit, &storage);
        if (ready) {
            storage = (struct timespec){};
            remaining = &storage;
        }
        int result = select_host(host_count, reading, writing, failing, remaining, mask, previous);
        if (result < 0) {
            return -1;
        }
        for (int fd = 0; fd < count; ++fd) {
            if (any_virtual && darwin_vfd_is_virtual(fd)) {
                if (reading && set_contains((fd_set *)wanted_read, fd)) {
                    set_change(reading, fd, true);
                    ++result;
                }
                if (writing && set_contains((fd_set *)wanted_write, fd)) {
                    set_change(writing, fd, true);
                    ++result;
                }
                continue;
            }
            if (!reading || !set_contains((fd_set *)wanted_read, fd)) {
                continue;
            }
            bool reported = set_contains(reading, fd);
            uint32_t state;
            if ((reported || ready) && (reported ? confirm(fd, &state) : peek(fd, &state)) &&
                reported != ((state & STATE_READABLE) != 0)) {
                set_change(reading, fd, !reported);
                result += reported ? -1 : 1;
            }
        }
        if (result || (!ready && remaining && !remaining->tv_sec && !remaining->tv_nsec)) {
            return result;
        }
        if (reading) {
            memcpy(reading, wanted_read, size);
        }
        if (writing) {
            memcpy(writing, wanted_write, size);
        }
        if (failing) {
            memcpy(failing, wanted_fail, size);
        }
    }
}

static int shim_select(int count, fd_set *reading, fd_set *writing, fd_set *failing, struct timeval *timeout) {
    struct timeval interval;
    struct timespec time;
    if (timeout) {
        if (!copyin(timeout, &interval, sizeof(interval))) {
            return -1;
        }
        if (interval.tv_sec < 0 || interval.tv_usec < 0 || interval.tv_usec >= (int)USEC_PER_SEC) {
            return shim_fail(EINVAL);
        }
        TIMEVAL_TO_TIMESPEC(&interval, &time);
    }
    const struct timespec *limit = timeout ? &time : nullptr;
    return copy_select(count, reading, writing, failing,
                       ^int(int limited, fd_set *readable, fd_set *writable, fd_set *failed) {
                           return select_files(limited, readable, writable, failed, limit, nullptr, 0);
                       });
}
WORKER_CALL_CANCELABLE(select)

static int shim_pselect(int count, fd_set *reading, fd_set *writing, fd_set *failing, const struct timespec *timeout,
                        const sigset_t *mask) {
    guest_thread *thread = thread_current();
    sigset_t previous = thread->mask, blocked;
    struct timespec time;
    if ((mask && !copyin(mask, &blocked, sizeof(blocked))) || (timeout && !copyin(timeout, &time, sizeof(time)))) {
        return -1;
    }
    if (mask) {
        thread->mask = blocked = darwin_blockable(blocked);
    }
    const sigset_t *waiting = mask ? &blocked : nullptr;
    const struct timespec *limit = timeout ? &time : nullptr;
    int result = copy_select(count, reading, writing, failing,
                             ^int(int limited, fd_set *readable, fd_set *writable, fd_set *failed) {
                                 return select_files(limited, readable, writable, failed, limit, waiting, previous);
                             });
    thread->mask = previous;
    return result;
}
WORKER_CALL_CANCELABLE(pselect)

// MARK: - kqueue

terminal_input events_confirm_terminal(int fd, int64_t *size, bool *ended) {
    darwin_pty_handle handle;
    if (!terminal_enter(fd, &handle)) {
        return TERMINAL_OTHER;
    }
    bool ready = darwin_client_pty_readable(worker_process.broker, &handle, fd);
    *size = (int64_t)darwin_client_pty_available(worker_process.broker, &handle);
    *ended = (state_of(&handle) & STATE_ENDED) != 0;
    terminal_leave();
    return ready ? TERMINAL_READABLE : TERMINAL_IDLE;
}

int events_watch_process(pid_t process, uint32_t flags, mach_port_t port, uint64_t *watch_id) {
    static _Atomic uint64_t next_id;
    *watch_id = ++next_id;
    if (mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) {
        return ENOMEM;
    }
    int error = darwin_client_watch_process(worker_process.broker, process, flags, *watch_id, port);
    mach_port_deallocate(mach_task_self(), port);
    return error;
}
DARWIN_ENTRY(events_watch_process)
