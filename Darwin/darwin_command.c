#include "darwin_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>

// MARK: - Registry

const char darwin_command_stub[] = "#!/bin/sh\necho \"$0: command provided by the host\" >&2\nexit 126\n";

struct darwin_command {
    char *path;
    void *context;
    darwin_command *next;
};

// The command registered at `path`, or with `patterns` also one whose suffix pattern matches it. A pattern takes over
// running the files it matches, but stands for no file of its own.
static darwin_command *command_find_locked(darwin_container *container, const char *path, bool patterns) {
    size_t length = strlen(path);
    for (darwin_command *command = container->commands; command != nullptr; command = command->next) {
        if (strcmp(command->path, path) == 0) {
            return command;
        }
        size_t suffix = strlen(command->path + 1);
        if (patterns && command->path[0] == '*' && length >= suffix &&
            strcmp(path + length - suffix, command->path + 1) == 0) {
            return command;
        }
    }
    return nullptr;
}

// Returns 0 or an errno value.
int swipterm_darwin_register_command(swipterm_darwin_container *handle, const char *path, void *context) {
    darwin_container *container = (darwin_container *)handle;
    char guest[DARWIN_PATH_MAX];
    if (path[0] == '\0') {
        return EINVAL;
    }
    int length = strchr(path, '/') == nullptr ? snprintf(guest, sizeof(guest), "/usr/local/bin/%s", path)
                                              : snprintf(guest, sizeof(guest), "%s", path);
    if ((guest[0] != '/' && strncmp(guest, "*/", 2) != 0) || length >= (int)sizeof(guest)) {
        return EINVAL;
    }
    if (guest[0] == '/') {
        int error = darwin_namespace_provide(container, guest, darwin_command_stub, strlen(darwin_command_stub), 0755);
        if (error != 0) {
            return error;
        }
    }
    pthread_mutex_lock(&container->lock);
    if (command_find_locked(container, guest, false) != nullptr) {
        pthread_mutex_unlock(&container->lock);
        return EEXIST;
    }
    darwin_command *command = calloc(1, sizeof(*command));
    command->path = strdup(guest);
    command->context = context;
    command->next = container->commands;
    container->commands = command;
    pthread_mutex_unlock(&container->lock);
    return 0;
}

int darwin_commands_init(darwin_container *container) {
    container->commands = nullptr;
    return 0;
}

void darwin_commands_free(darwin_container *container) {
    while (container->commands != nullptr) {
        darwin_command *command = container->commands;
        container->commands = command->next;
        free(command->path);
        free(command);
    }
}

// MARK: - Invocations

typedef struct {
    darwin_file *file;
    // Runtime end of the socket pair whose other end the host command uses.
    int socket;
    // Carries host output into the file; otherwise carries file input to the host.
    bool output;
    bool closed;
    darwin_waiter waiter;
    size_t start;
    size_t end;
    char buffer[16384];
} channel;

struct swipterm_darwin_invocation {
    swipterm_darwin_callbacks callbacks;
    void *command_context;
    _Atomic uint32_t refs;
    char *path;
    size_t argc;
    char **argv;
    char **envp;
    char cwd[DARWIN_PATH_MAX];
    darwin_container *container;
    // Guarded by the container lock; cleared once the process ended.
    darwin_process *process;
    int host_fds[3];
    channel *channels[3];
    // Lets waitqueues of the channel files wake the supervisor.
    darwin_thread *waker;
    int wake[2];
    // Guards `stdio`, `raw` and `saved`, which terminal requests from the host use.
    pthread_mutex_t stdio_lock;
    darwin_file *stdio[3];
    bool raw;
    struct termios saved;
    pthread_mutex_t lock;
    // Guarded by `lock`.
    void *host_context;
    bool finished;
    int status;
    int signal;
    bool resize;
    bool ended;
};

static char **strings_copy(char *const *strings, size_t *count_out) {
    size_t count = 0;
    while (strings != nullptr && strings[count] != nullptr) {
        count++;
    }
    char **copy = calloc(count + 1, sizeof(char *));
    for (size_t index = 0; index < count; ++index) {
        copy[index] = strdup(strings[index]);
    }
    if (count_out != nullptr) {
        *count_out = count;
    }
    return copy;
}

static void strings_free(char **strings) {
    for (size_t index = 0; strings != nullptr && strings[index] != nullptr; ++index) {
        free(strings[index]);
    }
    free(strings);
}

darwin_invocation *darwin_invocation_create(darwin_container *container, const char *guest, char *const argv[],
                                            char *const envp[]) {
    pthread_mutex_lock(&container->lock);
    darwin_command *command = command_find_locked(container, guest, true);
    darwin_invocation *invocation = nullptr;
    if (command != nullptr) {
        invocation = calloc(1, sizeof(*invocation));
        invocation->callbacks = container->callbacks;
        invocation->command_context = command->context;
    }
    pthread_mutex_unlock(&container->lock);
    if (invocation != nullptr) {
        invocation->path = strdup(guest);
        invocation->argv = strings_copy(argv, &invocation->argc);
        invocation->envp = strings_copy(envp, nullptr);
    }
    return invocation;
}

void darwin_invocation_arguments(darwin_invocation *invocation, const char **path, char *const **argv,
                                 char *const **envp) {
    *path = invocation->path;
    *argv = invocation->argv;
    *envp = invocation->envp;
}

void darwin_invocation_discard(darwin_invocation *invocation) {
    free(invocation->path);
    strings_free(invocation->argv);
    strings_free(invocation->envp);
    free(invocation);
}

static void invocation_wake(darwin_invocation *invocation) {
    char byte = 0;
    (void)write(invocation->wake[1], &byte, 1);
}

static int file_control(darwin_file *file, unsigned long request, void *argument) {
    if (file->ops->ioctl != nullptr) {
        return file->ops->ioctl(file, request, argument);
    }
    if (file->fd < 0) {
        errno = ENOTTY;
        return -1;
    }
    return ioctl(file->fd, request, argument);
}

static int socket_pair(int fds[2]) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        return errno;
    }
    for (int index = 0; index < 2; ++index) {
        int enabled = 1;
        setsockopt(fds[index], SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
        fcntl(fds[index], F_SETFD, FD_CLOEXEC);
    }
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    return 0;
}

static void channels_open(darwin_invocation *invocation, darwin_process *process) {
    for (int fd = 0; fd < 3; ++fd) {
        darwin_file *file = darwin_fd_get(process, fd);
        invocation->stdio[fd] = file;
        if (file == nullptr) {
            invocation->host_fds[fd] = open("/dev/null", (fd == 0 ? O_RDONLY : O_WRONLY) | O_CLOEXEC);
        } else if (file->fd >= 0) {
            invocation->host_fds[fd] = fcntl(file->fd, F_DUPFD_CLOEXEC, 0);
        } else {
            int pair[2];
            if (socket_pair(pair) != 0) {
                invocation->host_fds[fd] = open("/dev/null", (fd == 0 ? O_RDONLY : O_WRONLY) | O_CLOEXEC);
                continue;
            }
            channel *link = calloc(1, sizeof(*link));
            link->file = darwin_file_retain(file);
            link->socket = pair[0];
            link->output = fd != 0;
            link->waiter.thread = invocation->waker;
            if (file->ops->waitqueue != nullptr) {
                darwin_waitqueue_add(file->ops->waitqueue(file), &link->waiter);
            }
            invocation->channels[fd] = link;
            invocation->host_fds[fd] = pair[1];
        }
    }
}

static void channel_close(channel *link) {
    if (!link->closed) {
        link->closed = true;
        close(link->socket);
    }
}

// Moves data that is ready without blocking. Returns whether host output may still arrive; `events` receives what to
// poll the runtime end of the socket for.
static bool channel_pump(channel *link, bool finished, short *events) {
    *events = 0;
    if (!link->output && finished) {
        channel_close(link);
    }
    while (!link->closed) {
        if (link->start == link->end) {
            link->start = link->end = 0;
            ssize_t count = link->output ? read(link->socket, link->buffer, sizeof(link->buffer))
                                         : link->file->ops->read(link->file, link->buffer, sizeof(link->buffer));
            if (count > 0) {
                link->end = (size_t)count;
                continue;
            }
            if (count < 0 && (errno == EAGAIN || errno == EINTR)) {
                if (link->output && finished) {
                    channel_close(link);
                } else if (link->output) {
                    *events = POLLIN;
                }
                break;
            }
            channel_close(link);
            break;
        }
        ssize_t count = link->output
                            ? link->file->ops->write(link->file, link->buffer + link->start, link->end - link->start)
                            : write(link->socket, link->buffer + link->start, link->end - link->start);
        if (count > 0) {
            link->start += (size_t)count;
            continue;
        }
        if (count < 0 && (errno == EAGAIN || errno == EINTR)) {
            if (!link->output) {
                *events = POLLOUT;
            }
            break;
        }
        channel_close(link);
    }
    return link->output && !link->closed;
}

static void invocation_notify_resize(darwin_invocation *invocation, void *context) {
    struct winsize size;
    pthread_mutex_lock(&invocation->stdio_lock);
    bool known = false;
    for (int fd = 0; fd < 2 && !known; ++fd) {
        known = invocation->stdio[fd] != nullptr && file_control(invocation->stdio[fd], TIOCGWINSZ, &size) == 0;
    }
    pthread_mutex_unlock(&invocation->stdio_lock);
    if (known && invocation->callbacks.command_resize != nullptr) {
        invocation->callbacks.command_resize(context, size.ws_col, size.ws_row);
    }
}

// Runs until the process ends; returns its wait status and whether a signal terminated it.
static int invocation_run(darwin_invocation *invocation, void *context, bool *signaled) {
    for (;;) {
        pthread_mutex_lock(&invocation->lock);
        int signal = invocation->signal;
        bool finished = invocation->finished;
        int status = invocation->status;
        bool resize = invocation->resize;
        invocation->resize = false;
        pthread_mutex_unlock(&invocation->lock);
        if (signal != 0) {
            *signaled = true;
            return signal & 0x7F;
        }
        if (resize) {
            invocation_notify_resize(invocation, context);
        }
        struct pollfd descriptors[4];
        nfds_t count = 0;
        bool pending = false;
        for (int fd = 0; fd < 3; ++fd) {
            channel *link = invocation->channels[fd];
            if (link == nullptr) {
                continue;
            }
            short events = 0;
            pending |= channel_pump(link, finished, &events);
            if (events != 0) {
                descriptors[count++] = (struct pollfd){.fd = link->socket, .events = events};
            }
        }
        if (finished && !pending) {
            *signaled = false;
            return status;
        }
        descriptors[count++] = (struct pollfd){.fd = invocation->wake[0], .events = POLLIN};
        (void)poll(descriptors, count, -1);
        char drain[64];
        while (read(invocation->wake[0], drain, sizeof(drain)) > 0) {
        }
    }
}

static void invocation_release(darwin_invocation *invocation) {
    if (atomic_fetch_sub_explicit(&invocation->refs, 1, memory_order_acq_rel) != 1) {
        return;
    }
    if (invocation->callbacks.command_release != nullptr) {
        invocation->callbacks.command_release(invocation->host_context);
    }
    close(invocation->wake[0]);
    close(invocation->wake[1]);
    pthread_mutex_destroy(&invocation->lock);
    pthread_mutex_destroy(&invocation->stdio_lock);
    free(invocation->path);
    strings_free(invocation->argv);
    strings_free(invocation->envp);
    free(invocation);
}

static void invocation_end(darwin_invocation *invocation, int status) {
    pthread_mutex_lock(&invocation->lock);
    invocation->ended = true;
    pthread_mutex_unlock(&invocation->lock);
    pthread_mutex_lock(&invocation->stdio_lock);
    if (invocation->raw) {
        file_control(invocation->stdio[0], TIOCSETA, &invocation->saved);
        invocation->raw = false;
    }
    for (int fd = 0; fd < 3; ++fd) {
        channel *link = invocation->channels[fd];
        if (link != nullptr) {
            if (link->file->ops->waitqueue != nullptr) {
                darwin_waitqueue_remove(link->file->ops->waitqueue(link->file), &link->waiter);
            }
            channel_close(link);
            darwin_file_release(link->file);
            free(link);
            invocation->channels[fd] = nullptr;
        }
        if (invocation->stdio[fd] != nullptr) {
            darwin_file_release(invocation->stdio[fd]);
            invocation->stdio[fd] = nullptr;
        }
    }
    pthread_mutex_unlock(&invocation->stdio_lock);
    darwin_process *process = invocation->process;
    darwin_container *container = invocation->container;
    darwin_fs_process_exit(process);
    pthread_mutex_lock(&container->lock);
    process->invocation = nullptr;
    invocation->process = nullptr;
    pthread_mutex_unlock(&container->lock);
    pthread_cond_destroy(&invocation->waker->sync_cond);
    free(invocation->waker);
    invocation->waker = nullptr;
    darwin_process_zombify(process, status);
}

static void *invocation_main(void *argument) {
    darwin_invocation *invocation = argument;
    size_t skipped = invocation->argc > 0 ? 1 : 0;
    void *context = invocation->callbacks.command_start(
        invocation->command_context, invocation, invocation->argc - skipped,
        (const char *const *)invocation->argv + skipped, (const char *const *)invocation->envp, invocation->cwd, invocation->host_fds[0], invocation->host_fds[1],
        invocation->host_fds[2]);
    pthread_mutex_lock(&invocation->lock);
    invocation->host_context = context;
    pthread_mutex_unlock(&invocation->lock);
    bool signaled = false;
    int status = invocation_run(invocation, context, &signaled);
    invocation_end(invocation, status);
    if (signaled && invocation->callbacks.command_abort != nullptr) {
        invocation->callbacks.command_abort(context);
    }
    invocation_release(invocation);
    return nullptr;
}

void darwin_invocation_start(darwin_invocation *invocation, darwin_process *process) {
    darwin_container *container = process->container;
    invocation->container = container;
    atomic_init(&invocation->refs, 2);
    pthread_mutex_init(&invocation->lock, nullptr);
    pthread_mutex_init(&invocation->stdio_lock, nullptr);
    if (process->cwd == nullptr || !darwin_file_guest_path(process->cwd, invocation->cwd)) {
        strcpy(invocation->cwd, "/");
    }
    pipe(invocation->wake);
    for (int index = 0; index < 2; ++index) {
        fcntl(invocation->wake[index], F_SETFL, O_NONBLOCK);
        fcntl(invocation->wake[index], F_SETFD, FD_CLOEXEC);
    }
    invocation->waker = calloc(1, sizeof(darwin_thread));
    invocation->waker->process = process;
    invocation->waker->wake[0] = invocation->wake[0];
    invocation->waker->wake[1] = invocation->wake[1];
    pthread_cond_init(&invocation->waker->sync_cond, nullptr);
    channels_open(invocation, process);
    pthread_mutex_lock(&container->lock);
    invocation->process = process;
    process->invocation = invocation;
    uint64_t pending = atomic_exchange_explicit(&process->pending, 0, memory_order_acq_rel);
    for (int signal = 1; signal < NSIG; ++signal) {
        if ((pending & (1ULL << signal)) != 0) {
            darwin_signal_post_locked(process, nullptr, signal);
        }
    }
    pthread_mutex_unlock(&container->lock);
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    pthread_create(&thread, &attributes, invocation_main, invocation);
    pthread_attr_destroy(&attributes);
}

void darwin_invocation_terminate_locked(darwin_invocation *invocation, int signal) {
    pthread_mutex_lock(&invocation->lock);
    if (invocation->signal == 0) {
        invocation->signal = signal;
    }
    pthread_mutex_unlock(&invocation->lock);
    invocation_wake(invocation);
}

void darwin_invocation_resize_locked(darwin_invocation *invocation) {
    pthread_mutex_lock(&invocation->lock);
    invocation->resize = true;
    pthread_mutex_unlock(&invocation->lock);
    invocation_wake(invocation);
}

int swipterm_darwin_invocation_raw_tty(swipterm_darwin_invocation *invocation, unsigned short *columns_out,
                                       unsigned short *rows_out) {
    pthread_mutex_lock(&invocation->stdio_lock);
    darwin_file *input = invocation->stdio[0];
    struct termios attributes;
    struct winsize size;
    int result = 0;
    if (input == nullptr) {
        pthread_mutex_lock(&invocation->lock);
        result = invocation->ended ? -ESRCH : -ENOTTY;
        pthread_mutex_unlock(&invocation->lock);
    } else if (file_control(input, TIOCGETA, &attributes) != 0) {
        result = -errno;
    } else {
        if (!invocation->raw) {
            invocation->saved = attributes;
            cfmakeraw(&attributes);
            if (file_control(input, TIOCSETA, &attributes) != 0) {
                result = -errno;
            } else {
                invocation->raw = true;
            }
        }
        if (result == 0 && file_control(input, TIOCGWINSZ, &size) == 0) {
            *columns_out = size.ws_col;
            *rows_out = size.ws_row;
        }
    }
    pthread_mutex_unlock(&invocation->stdio_lock);
    return result;
}

void swipterm_darwin_invocation_finish(swipterm_darwin_invocation *invocation, int status) {
    pthread_mutex_lock(&invocation->lock);
    if (!invocation->finished) {
        invocation->finished = true;
        invocation->status = (status & 0xFF) << 8;
    }
    pthread_mutex_unlock(&invocation->lock);
    invocation_wake(invocation);
}

void swipterm_darwin_invocation_release(swipterm_darwin_invocation *invocation) {
    invocation_release(invocation);
}

// MARK: - Command lines

void darwin_process_set_command_line(darwin_process *process, const char *path, char *const argv[]) {
    size_t count = 0;
    size_t bytes = 0;
    while (argv != nullptr && argv[count] != nullptr) {
        bytes += strlen(argv[count]) + 1;
        count++;
    }
    char **line = malloc((count + 1) * sizeof(char *) + bytes);
    char *cursor = (char *)(line + count + 1);
    for (size_t index = 0; index < count; ++index) {
        size_t length = strlen(argv[index]) + 1;
        memcpy(cursor, argv[index], length);
        line[index] = cursor;
        cursor += length;
    }
    line[count] = nullptr;
    const char *slash = strrchr(path, '/');
    darwin_container *container = process->container;
    pthread_mutex_lock(&container->lock);
    char **previous = process->command_line;
    process->command_line = line;
    snprintf(process->name, sizeof(process->name), "%s", slash == nullptr ? path : slash + 1);
    pthread_mutex_unlock(&container->lock);
    free(previous);
}
