#include "darwin_internal.h"

#include <dlfcn.h>
#include <errno.h>
#include <mach-o/getsect.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

// MARK: - Registry

const char darwin_command_stub[] = "#!/bin/sh\necho \"$0: command provided by the host\" >&2\nexit 126\n";

typedef darwin_builtin builtin;

struct darwin_command {
    char *path;
    // Runs in the runtime instead of through the host callbacks.
    const builtin *builtin;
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
static int command_register(darwin_container *container, const char *path, const builtin *entry, void *context) {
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
    darwin_command *existing = command_find_locked(container, guest, false);
    if (existing != nullptr) {
        int error = 0;
        if (existing->builtin == nullptr) {
            error = EEXIST;
        } else {
            existing->builtin = entry;
            existing->context = context;
        }
        pthread_mutex_unlock(&container->lock);
        return error;
    }
    darwin_command *command = calloc(1, sizeof(*command));
    command->path = strdup(guest);
    command->builtin = entry;
    command->context = context;
    command->next = container->commands;
    container->commands = command;
    pthread_mutex_unlock(&container->lock);
    return 0;
}

int swipterm_darwin_register_command(swipterm_darwin_container *handle, const char *path, void *context) {
    return command_register((darwin_container *)handle, path, nullptr, context);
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

static const swipterm_darwin_callbacks builtin_callbacks;

darwin_invocation *darwin_invocation_create(darwin_container *container, const char *guest, char *const argv[],
                                            char *const envp[]) {
    pthread_mutex_lock(&container->lock);
    darwin_command *command = command_find_locked(container, guest, true);
    darwin_invocation *invocation = nullptr;
    if (command != nullptr) {
        invocation = calloc(1, sizeof(*invocation));
        invocation->callbacks = command->builtin != nullptr ? builtin_callbacks : container->callbacks;
        invocation->command_context = command->builtin != nullptr ? (void *)command->builtin : command->context;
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

// MARK: - Built-in commands

typedef struct darwin_builtin_run {
    darwin_invocation *invocation;
    const char *name;
    char **envp;
    const char *directory;
    FILE *out;
    FILE *err;
    char *out_data;
    size_t out_size;
    char *err_data;
    size_t err_size;
    int fds[3];
    int status;
} builtin_run;

FILE *darwin_builtin_stdout(darwin_builtin_run *run) {
    return run->out;
}

FILE *darwin_builtin_stderr(darwin_builtin_run *run) {
    return run->err;
}

int darwin_builtin_stdin(darwin_builtin_run *run) {
    return run->fds[0];
}

const char *darwin_builtin_directory(darwin_builtin_run *run) {
    return run->directory;
}

darwin_container *darwin_builtin_container(darwin_builtin_run *run) {
    return run->invocation->container;
}

bool darwin_builtin_host_path(darwin_builtin_run *run, const char *path, char host[PATH_MAX]) {
    char guest[DARWIN_PATH_MAX];
    int length = path[0] == '/' ? snprintf(guest, sizeof(guest), "%s", path)
                                : snprintf(guest, sizeof(guest), "%s/%s", run->directory, path);
    if (length >= (int)sizeof(guest)) {
        errno = ENAMETOOLONG;
        return false;
    }
    darwin_node node;
    if (!darwin_namespace_resolve(run->invocation->container, guest, true, &node)) {
        return false;
    }
    if (node.kind != DARWIN_NODE_HOST) {
        errno = EINVAL;
        return false;
    }
    return darwin_node_host_path(&node, host) == 0;
}

// getopt(3) without global state, since built-ins run concurrently on host threads.
typedef struct {
    int index;
    int offset;
    char option;
    char *argument;
} options;

static int option_next(options *state, int argc, char **argv, const char *spec) {
    if (state->index == 0) {
        state->index = 1;
    }
    if (state->offset == 0) {
        if (state->index >= argc || argv[state->index][0] != '-' || argv[state->index][1] == '\0') {
            return -1;
        }
        if (strcmp(argv[state->index], "--") == 0) {
            state->index++;
            return -1;
        }
        state->offset = 1;
    }
    char *word = argv[state->index];
    char option = word[state->offset++];
    const char *found = strchr(spec, option);
    state->option = option;
    state->argument = nullptr;
    if (found == nullptr || option == ':') {
        if (word[state->offset] == '\0') {
            state->index++;
            state->offset = 0;
        }
        return '?';
    }
    if (found[1] == ':') {
        if (word[state->offset] != '\0') {
            state->argument = word + state->offset;
        } else if (state->index + 1 < argc) {
            state->argument = argv[++state->index];
        } else {
            state->index++;
            state->offset = 0;
            return '?';
        }
        state->index++;
        state->offset = 0;
        return option;
    }
    if (word[state->offset] == '\0') {
        state->index++;
        state->offset = 0;
    }
    return option;
}

static const char *environment_value(char *const *envp, const char *name) {
    size_t length = strlen(name);
    for (size_t index = 0; envp != nullptr && envp[index] != nullptr; ++index) {
        if (strncmp(envp[index], name, length) == 0 && envp[index][length] == '=') {
            return envp[index] + length + 1;
        }
    }
    return nullptr;
}

const char *darwin_builtin_getenv(darwin_builtin_run *run, const char *name) {
    return environment_value(run->envp, name);
}

// MARK: security

// The guest has no keychains. The system roots keychain holds the certificates of /etc/ssl/cert.pem, other keychains
// hold none, and certificates verify as trusted, which is what Homebrew's ca-certificates needs from
// `security find-certificate -a -p <keychain>` and `security verify-cert`.
static const char *const roots_keychain = "/System/Library/Keychains/SystemRootCertificates.keychain";

static int security_find_certificate(builtin_run *run, int argc, char **argv) {
    options state = {.index = 2};
    bool all = false;
    bool pem = false;
    int option;
    while ((option = option_next(&state, argc, argv, "ap")) != -1) {
        if (option == 'a') {
            all = true;
        } else if (option == 'p') {
            pem = true;
        } else {
            fprintf(run->err, "usage: security find-certificate [-a] [-p] [keychain...]\n");
            return 2;
        }
    }
    bool roots = state.index == argc;
    for (int index = state.index; index < argc; ++index) {
        roots |= strcmp(argv[index], roots_keychain) == 0;
    }
    if (!roots) {
        return 0;
    }
    int bundle_fd = darwin_namespace_open(run->invocation->container, "/etc/ssl/cert.pem", O_RDONLY);
    FILE *bundle = bundle_fd < 0 ? nullptr : fdopen(bundle_fd, "r");
    if (bundle == nullptr) {
        fprintf(run->err, "security: /etc/ssl/cert.pem: %s\n", strerror(errno));
        return 44;
    }
    char *line = nullptr;
    size_t capacity = 0;
    bool inside = false;
    while (getline(&line, &capacity, bundle) > 0) {
        if (strncmp(line, "-----BEGIN CERTIFICATE-----", 27) == 0) {
            inside = true;
        }
        if (inside && pem) {
            fputs(line, run->out);
        }
        if (inside && strncmp(line, "-----END CERTIFICATE-----", 25) == 0) {
            inside = false;
            if (!all) {
                break;
            }
        }
    }
    free(line);
    fclose(bundle);
    return 0;
}

static int security_main(builtin_run *run, int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "find-certificate") == 0) {
        return security_find_certificate(run, argc, argv);
    }
    if (argc >= 2 && strcmp(argv[1], "verify-cert") == 0) {
        return 0;
    }
    fprintf(run->err, "usage: security find-certificate|verify-cert [options...]\n");
    return 2;
}

// MARK: codesign

// Containers cannot sign code, so nothing in them is signed: verifying or displaying a signature reports so, as
// codesign does for unsigned files, and signing fails.
static int codesign_usage(builtin_run *run) {
    fputs("Usage: codesign -s identity [-fv*] [-o flags] [-r reqs] [-i ident] path ... # sign\n"
          "       codesign -v [-v*] [-R=<req string>|-R <req file path>] path|[+]pid ... # verify\n"
          "       codesign -d [options] path ... # display contents\n"
          "       codesign -h pid ... # display hosting paths\n",
          run->err);
    return 2;
}

static int codesign_main(builtin_run *run, int argc, char **argv) {
    static const char *const valued[] = {
        "sign", "requirements", "test-requirement", "identifier", "architecture", "options", "prefix", "entitlements", "keychain", "detached", "file-list", "preserve-metadata",
        "digest-algorithm", "team-identifier", "bundle-version", "launch-constraint-self",
        "launch-constraint-parent", "launch-constraint-responsible", "library-constraint", "remove-signature",
    };
    bool sign = false, verify = false, display = false;
    int index = 1;
    for (; index < argc && argv[index][0] == '-' && argv[index][1] != '\0'; ++index) {
        const char *option = argv[index] + 1;
        if (strcmp(option, "-") == 0) {
            index++;
            break;
        }
        bool long_option = option[0] == '-';
        option += long_option;
        size_t length = strcspn(option, "=");
        bool takes_value = false;
        for (size_t entry = 0; long_option && entry < sizeof(valued) / sizeof(valued[0]); ++entry) {
            if (strlen(valued[entry]) == length && strncmp(option, valued[entry], length) == 0) {
                takes_value = true;
            }
        }
        if (strncmp(option, "sign", length) == 0 && length == 4) {
            sign = true;
        } else if ((length == 6 && strncmp(option, "verify", 6) == 0) ||
                   (length == 7 && strncmp(option, "display", 7) == 0)) {
            verify |= option[0] == 'v';
            display |= option[0] == 'd';
        } else if (!long_option) {
            // Clustered short options such as -dvvv; a value option ends the cluster and takes the rest or the next
            // argument.
            for (const char *letter = option; *letter != '\0'; ++letter) {
                if (*letter == 's' || *letter == 'r' || *letter == 'R' || *letter == 'i' || *letter == 'a' ||
                    *letter == 'o' || *letter == 'P') {
                    sign |= *letter == 's';
                    takes_value = letter[1] == '\0';
                    break;
                }
                verify |= *letter == 'v';
                display |= *letter == 'd';
                if (*letter == 'h') {
                    return codesign_usage(run);
                }
            }
        }
        if (takes_value && (!long_option || option[length] != '=')) {
            if (++index == argc) {
                return codesign_usage(run);
            }
        }
    }
    if (index == argc || (!sign && !verify && !display)) {
        return codesign_usage(run);
    }
    if (sign) {
        for (; index < argc; ++index) {
            fprintf(run->err, "%s: signing is unavailable: this system cannot sign code\n", argv[index]);
        }
        return 1;
    }
    for (; index < argc; ++index) {
        char host[PATH_MAX];
        struct stat info;
        if (!darwin_builtin_host_path(run, argv[index], host) || stat(host, &info) != 0) {
            fprintf(run->err, "%s: No such file or directory\n", argv[index]);
        } else {
            fprintf(run->err, "%s: code object is not signed at all\n", argv[index]);
        }
    }
    return 1;
}

// MARK: Running built-ins

static const builtin builtins[] = {
#define BUILTIN(path, main) {path, main},
#include "darwin_builtins.def"
#undef BUILTIN
};

// Built-ins of other translation units, registered with DARWIN_BUILTIN.
static const builtin *registered_builtins(size_t *count) {
    Dl_info info;
    dladdr((const void *)registered_builtins, &info);
    unsigned long size = 0;
    const uint8_t *section = getsectiondata(info.dli_fbase, "__DATA_CONST", "__darwin_builtin", &size);
    *count = size / sizeof(builtin);
    return (const builtin *)section;
}

static void write_all(int fd, const char *data, size_t size) {
    while (size > 0) {
        ssize_t count = write(fd, data, size);
        if (count > 0) {
            data += count;
            size -= (size_t)count;
        } else if (count < 0 && errno == EAGAIN) {
            struct pollfd descriptor = {.fd = fd, .events = POLLOUT};
            poll(&descriptor, 1, -1);
        } else if (count < 0 && errno != EINTR) {
            return;
        }
    }
}

static void *builtin_output_main(void *argument) {
    builtin_run *run = argument;
    write_all(run->fds[1], run->out_data, run->out_size);
    write_all(run->fds[2], run->err_data, run->err_size);
    close(run->fds[1]);
    close(run->fds[2]);
    swipterm_darwin_invocation_finish(run->invocation, run->status);
    swipterm_darwin_invocation_release(run->invocation);
    return nullptr;
}

// Built-ins compute their output synchronously, while the process and container are certainly alive, and leave only
// the writes to their own thread.
static void *builtin_start(void *command_context, swipterm_darwin_invocation *invocation, size_t argc,
                           const char *const *argv, const char *const *envp, const char *working_directory,
                           int input_fd, int output_fd, int error_fd) {
    const builtin *entry = command_context;
    builtin_run *run = calloc(1, sizeof(*run));
    run->invocation = invocation;
    run->name = strrchr(entry->path, '/') + 1;
    run->envp = (char **)envp;
    run->directory = working_directory;
    run->fds[0] = input_fd;
    run->fds[1] = output_fd;
    run->fds[2] = error_fd;
    run->out = open_memstream(&run->out_data, &run->out_size);
    run->err = open_memstream(&run->err_data, &run->err_size);
    char **arguments = calloc(argc + 2, sizeof(char *));
    arguments[0] = strdup(run->name);
    for (size_t index = 0; index < argc; ++index) {
        arguments[index + 1] = strdup(argv[index]);
    }
    run->status = entry->main(run, (int)argc + 1, arguments);
    strings_free(arguments);
    fclose(run->out);
    fclose(run->err);
    close(input_fd);
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    pthread_create(&thread, &attributes, builtin_output_main, run);
    pthread_attr_destroy(&attributes);
    return run;
}

static void builtin_release(void *context) {
    builtin_run *run = context;
    free(run->out_data);
    free(run->err_data);
    free(run);
}

static const swipterm_darwin_callbacks builtin_callbacks = {
    .command_start = builtin_start,
    .command_release = builtin_release,
};

int darwin_commands_init(darwin_container *container) {
    for (size_t index = 0; index < sizeof(builtins) / sizeof(builtins[0]); ++index) {
        int error = command_register(container, builtins[index].path, &builtins[index], nullptr);
        if (error != 0) {
            return error;
        }
    }
    size_t count = 0;
    const builtin *registered = registered_builtins(&count);
    for (size_t index = 0; index < count; ++index) {
        int error = command_register(container, registered[index].path, &registered[index], nullptr);
        if (error != 0) {
            return error;
        }
    }
    return 0;
}
