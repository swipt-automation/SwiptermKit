#include "darwin_internal.h"

#include <dlfcn.h>
#include <errno.h>
#include <mach-o/getsect.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <regex.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

// MARK: - Registry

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

bool darwin_command_exists(darwin_container *container, const char *guest) {
    pthread_mutex_lock(&container->lock);
    bool found = command_find_locked(container, guest, false) != nullptr;
    pthread_mutex_unlock(&container->lock);
    return found;
}

void darwin_commands_list(darwin_container *container, const char *directory,
                          void (*visit)(void *context, const char *name), void *context) {
    size_t length = strlen(directory);
    pthread_mutex_lock(&container->lock);
    for (darwin_command *command = container->commands; command != nullptr; command = command->next) {
        const char *slash = strrchr(command->path, '/');
        if ((size_t)(slash - command->path) == length && strncmp(command->path, directory, length) == 0) {
            visit(context, slash + 1);
        }
    }
    pthread_mutex_unlock(&container->lock);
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
        invocation->argv = strings_copy(argv, &invocation->argc);
        invocation->envp = strings_copy(envp, nullptr);
    }
    return invocation;
}

void darwin_invocation_discard(darwin_invocation *invocation) {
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
    strings_free(invocation->argv);
    strings_free(invocation->envp);
    invocation->argv = invocation->envp = nullptr;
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

// MARK: sw_vers

static int sw_vers_main(builtin_run *run, int argc, char **argv) {
    const darwin_identity *identity = darwin_identity_current();
    if (argc == 1) {
        fprintf(run->out, "ProductName:\t\t%s\nProductVersion:\t\t%s\nBuildVersion:\t\t%s\n", identity->product_name,
                identity->product_version, identity->build_version);
        return 0;
    }
    static const char *const keys[] = {"productName", "productVersion", "productVersionExtra", "buildVersion"};
    for (int index = 1; index < argc; ++index) {
        const char *option = argv[index];
        option += option[0] == '-' ? (option[1] == '-' ? 2 : 1) : 0;
        size_t key = 0;
        while (key < 4 && (argv[index][0] != '-' || strcmp(option, keys[key]) != 0)) {
            key++;
        }
        if (key == 4) {
            if (strcmp(option, "help") != 0 || argv[index][0] != '-') {
                fprintf(run->err, "sw_vers: unrecognized option `%s'\n", argv[index]);
            }
            fprintf(run->err,
                    "Usage: sw_vers [--help|--productName|--productVersion|--productVersionExtra|--buildVersion]\n");
            return strcmp(option, "help") == 0 ? 0 : 1;
        }
        const char *values[] = {identity->product_name, identity->product_version, "", identity->build_version};
        if (key != 2) {
            fprintf(run->out, "%s\n", values[key]);
        }
    }
    return 0;
}

// MARK: sysctl

enum {
    SYSCTL_UINT = 0xa,
    SYSCTL_LONG = 0xb,
    SYSCTL_ULONG = 0xc,
    SYSCTL_S64 = 0xd,
    SYSCTL_U64 = 0xe,
};

typedef struct {
    builtin_run *run;
    bool all;
    bool binary;
    bool equals;
    bool name_only;
    bool value_only;
    bool opaque;
    bool quiet;
    bool ignore_unknown;
} sysctl_request;

static int sysctl_oid_format(const int *oid, size_t length, char *format, size_t format_size, unsigned *kind) {
    int query[CTL_MAXNAME + 2] = {0, 4};
    memcpy(query + 2, oid, length * sizeof(int));
    unsigned char buffer[BUFSIZ];
    size_t size = sizeof(buffer);
    if (sysctl(query, (u_int)length + 2, buffer, &size, nullptr, 0) != 0) {
        return -1;
    }
    memcpy(kind, buffer, sizeof(*kind));
    snprintf(format, format_size, "%s", (const char *)buffer + sizeof(unsigned));
    switch (*kind & CTLTYPE) {
    case 0:
    case CTLTYPE_INT:
        if (format[0] == 'S') {
            *kind = (*kind & ~CTLTYPE) | CTLTYPE_OPAQUE;
        } else if (format[0] == 'I') {
            *kind = (*kind & ~CTLTYPE) | (format[1] == 'U' ? SYSCTL_UINT : CTLTYPE_INT);
        } else if (format[0] == 'L') {
            *kind = (*kind & ~CTLTYPE) | (format[1] == 'U' ? SYSCTL_ULONG : SYSCTL_LONG);
        }
        break;
    case CTLTYPE_QUAD:
        *kind = (*kind & ~CTLTYPE) | (strchr(format, 'U') != nullptr ? SYSCTL_U64 : SYSCTL_S64);
        break;
    }
    return 0;
}

static void sysctl_print_value(sysctl_request *request, const char *name, unsigned kind, const char *format,
                               const unsigned char *value, size_t size) {
    FILE *out = request->run->out;
    const char *separator = request->equals ? "=" : ": ";
    int type = (int)(kind & CTLTYPE);
    if (request->binary) {
        fwrite(value, 1, size, out);
        return;
    }
    if (!request->value_only) {
        fprintf(out, "%s%s", name, separator);
    }
    switch (type) {
    case CTLTYPE_STRING:
        fprintf(out, "%.*s", (int)strnlen((const char *)value, size), value);
        break;
    case CTLTYPE_INT:
    case SYSCTL_UINT:
    case SYSCTL_LONG:
    case SYSCTL_ULONG:
    case SYSCTL_S64:
    case SYSCTL_U64: {
        size_t width = type == CTLTYPE_INT || type == SYSCTL_UINT ? 4 : 8;
        bool sign = type == CTLTYPE_INT || type == SYSCTL_LONG || type == SYSCTL_S64;
        const char *space = "";
        for (size_t offset = 0; offset + width <= size; offset += width) {
            int64_t number = 0;
            if (width == 4) {
                int32_t word;
                memcpy(&word, value + offset, 4);
                number = sign ? word : (int64_t)(uint32_t)word;
            } else {
                memcpy(&number, value + offset, 8);
            }
            fprintf(out, sign ? "%s%lld" : "%s%llu", space, (long long)number);
            space = " ";
        }
        break;
    }
    default:
        if (strcmp(format, "S,timeval") == 0 && size == sizeof(struct timeval)) {
            struct timeval time_value;
            memcpy(&time_value, value, sizeof(time_value));
            char text[64];
            time_t seconds = time_value.tv_sec;
            struct tm local;
            strftime(text, sizeof(text), "%a %b %e %H:%M:%S %Y", localtime_r(&seconds, &local));
            fprintf(out, "{ sec = %jd, usec = %ld } %s", (intmax_t)time_value.tv_sec, (long)time_value.tv_usec,
                    text);
        } else if (strcmp(format, "S,loadavg") == 0 && size == sizeof(struct loadavg)) {
            struct loadavg load;
            memcpy(&load, value, sizeof(load));
            fprintf(out, "{ %.2f %.2f %.2f }", (double)load.ldavg[0] / load.fscale,
                    (double)load.ldavg[1] / load.fscale, (double)load.ldavg[2] / load.fscale);
        } else if (strcmp(format, "S,clockinfo") == 0 && size == sizeof(struct clockinfo)) {
            struct clockinfo clock;
            memcpy(&clock, value, sizeof(clock));
            fprintf(out, "{ hz = %d, tick = %d, tickadj = %d, profhz = %d, stathz = %d }", clock.hz, clock.tick,
                    clock.tickadj, clock.profhz, clock.stathz);
        } else if (strcmp(format, "S,xsw_usage") == 0 && size == sizeof(struct xsw_usage)) {
            struct xsw_usage usage;
            memcpy(&usage, value, sizeof(usage));
            fprintf(out, "total = %.2fM  used = %.2fM  free = %.2fM  %s", (double)usage.xsu_total / 1048576.0,
                    (double)usage.xsu_used / 1048576.0, (double)usage.xsu_avail / 1048576.0,
                    usage.xsu_encrypted ? "(encrypted)" : "");
        } else if (strcmp(format, "Q") == 0 && size % 8 == 0) {
            for (size_t offset = 0; offset < size; offset += 8) {
                uint64_t number;
                memcpy(&number, value + offset, 8);
                fprintf(out, offset == 0 ? "%llu" : " %llu", (unsigned long long)number);
            }
        } else {
            fprintf(out, "Format:%s Length:%zu Dump:0x", format, size);
            for (size_t index = 0; index < size && index < 16; ++index) {
                fprintf(out, "%02x", value[index]);
            }
            if (size > 16) {
                fprintf(out, "...");
            }
        }
        break;
    }
}

static bool sysctl_printable(sysctl_request *request, unsigned kind, const char *format) {
    if ((kind & CTLTYPE) != CTLTYPE_OPAQUE) {
        return true;
    }
    static const char *const known[] = {"S,clockinfo", "S,timeval", "S,loadavg", "S,xsw_usage", "Q"};
    for (size_t index = 0; index < sizeof(known) / sizeof(known[0]); ++index) {
        if (strcmp(format, known[index]) == 0) {
            return true;
        }
    }
    return request->binary || request->opaque;
}

// Returns whether anything was printed.
static bool sysctl_show(sysctl_request *request, const char *name, unsigned kind, const char *format) {
    if (request->all && (kind & CTLFLAG_MASKED) != 0) {
        return false;
    }
    if (request->name_only) {
        fprintf(request->run->out, "%s", name);
        return true;
    }
    if (!sysctl_printable(request, kind, format)) {
        return false;
    }
    darwin_container *container = request->run->invocation->container;
    size_t size = 0;
    if (darwin_sysctl_name(container, name, nullptr, &size, nullptr, 0) != 0) {
        return false;
    }
    size = size * 2 + 1;
    unsigned char *value = malloc(size + 1);
    bool shown = false;
    if (darwin_sysctl_name(container, name, value, &size, nullptr, 0) == 0 &&
        (size > 0 || (kind & CTLTYPE) == CTLTYPE_STRING)) {
        value[size] = '\0';
        sysctl_print_value(request, name, kind, format, value, size);
        shown = true;
    }
    free(value);
    return shown;
}

// The container decides which names exist; the host describes the type of those it also has.
static void sysctl_describe(sysctl_request *request, const char *name, unsigned *kind, char *format,
                            size_t format_size) {
    int oid[CTL_MAXNAME];
    size_t length = CTL_MAXNAME;
    if (sysctlnametomib(name, oid, &length) == 0 && sysctl_oid_format(oid, length, format, format_size, kind) == 0) {
        return;
    }
    size_t size = 0;
    darwin_sysctl_name(request->run->invocation->container, name, nullptr, &size, nullptr, 0);
    *kind = size == 4 ? CTLTYPE_INT : size == 8 ? SYSCTL_S64 : CTLTYPE_STRING;
    format[0] = '\0';
}

static void sysctl_print(sysctl_request *request, const char *name) {
    unsigned kind;
    char format[BUFSIZ];
    sysctl_describe(request, name, &kind, format, sizeof(format));
    if (sysctl_show(request, name, kind, format) && !request->binary) {
        fputc('\n', request->run->out);
    }
}

// Prints every leaf below `prefix`, or every leaf for nullptr.
static void sysctl_walk(sysctl_request *request, const char *prefix) {
    size_t length = prefix == nullptr ? 0 : strlen(prefix);
    for (const char *name = darwin_sysctl_next(nullptr); name != nullptr; name = darwin_sysctl_next(name)) {
        if (prefix == nullptr || (strncmp(name, prefix, length) == 0 && name[length] == '.')) {
            sysctl_print(request, name);
        }
    }
}

static int sysctl_parse(sysctl_request *request, char *argument) {
    FILE *err = request->run->err;
    char *value = strpbrk(argument, "=:");
    if (value != nullptr) {
        *value = '\0';
    }
    size_t size = 0;
    bool node = false;
    if (darwin_sysctl_name(request->run->invocation->container, argument, nullptr, &size, nullptr, 0) != 0) {
        node = errno == EISDIR;
        if (errno == ENOENT) {
            if (request->ignore_unknown) {
                return 0;
            }
            if (!request->quiet) {
                fprintf(err, "sysctl: unknown oid '%s'\n", argument);
            }
            return 1;
        }
    }
    if (value != nullptr) {
        fprintf(err, node ? "sysctl: oid '%s' isn't a leaf node\n" : "sysctl: oid '%s' is read only\n", argument);
        return 1;
    }
    if (node) {
        sysctl_walk(request, argument);
    } else {
        sysctl_print(request, argument);
    }
    return 0;
}

static int sysctl_usage(builtin_run *run) {
    fprintf(run->err, "%s\n%s\n", "usage: sysctl [-bdeFhilNnoqtWx] [ -B <bufsize> ] [-f filename] name[=value] ...",
            "       sysctl [-bdeFhlNnoqtWx] [ -B <bufsize> ] -a");
    return 1;
}

static int sysctl_main(builtin_run *run, int argc, char **argv) {
    sysctl_request request = {.run = run};
    options state = {};
    int option;
    while ((option = option_next(&state, argc, argv, "AabB:def:FhilNnoqtwWxX")) != -1) {
        switch (option) {
        case 'A':
            request.all = request.opaque = true;
            break;
        case 'a':
            request.all = true;
            break;
        case 'b':
            request.binary = true;
            break;
        case 'e':
            request.equals = true;
            break;
        case 'i':
            request.ignore_unknown = true;
            break;
        case 'N':
            request.name_only = true;
            break;
        case 'n':
            request.value_only = true;
            break;
        case 'o':
            request.opaque = true;
            break;
        case 'q':
            request.quiet = true;
            break;
        case 'X':
            request.all = request.opaque = true;
            break;
        case 'x':
            request.opaque = true;
            break;
        case 'B':
        case 'd':
        case 'f':
        case 'F':
        case 'h':
        case 'l':
        case 't':
        case 'w':
        case 'W':
            break;
        default:
            fprintf(run->err, "sysctl: illegal option -- %c\n", state.option);
            return sysctl_usage(run);
        }
    }
    if (request.name_only && request.value_only) {
        return sysctl_usage(run);
    }
    if (request.all && state.index >= argc) {
        sysctl_walk(&request, nullptr);
        return 0;
    }
    if (state.index >= argc) {
        return sysctl_usage(run);
    }
    int failures = 0;
    for (int index = state.index; index < argc; ++index) {
        failures += sysctl_parse(&request, argv[index]);
    }
    return failures;
}

// MARK: Process table

typedef struct {
    pid_t pid;
    pid_t ppid;
    pid_t pgid;
    pid_t sid;
    pid_t tpgid;
    bool zombie;
    bool stopped;
    bool self;
    // Terminal device name without /dev/, or empty.
    char tty[32];
    struct timeval start;
    char name[sizeof(((darwin_process *)nullptr)->name)];
    char **argv;
    uid_t uid;
    gid_t gid;
    char user[64];
} process_entry;

typedef struct {
    process_entry *entries;
    size_t count;
} process_table;

static int process_entry_compare(const void *left, const void *right) {
    const process_entry *a = left;
    const process_entry *b = right;
    if ((a->tty[0] == '\0') != (b->tty[0] == '\0')) {
        return a->tty[0] == '\0' ? -1 : 1;
    }
    int order = strcmp(a->tty, b->tty);
    return order != 0 ? order : a->pid - b->pid;
}

static void process_table_load(process_table *table, darwin_invocation *invocation) {
    darwin_container *container = invocation->container;
    pthread_mutex_lock(&container->lock);
    size_t count = 0;
    for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
        count++;
    }
    table->entries = calloc(count == 0 ? 1 : count, sizeof(process_entry));
    for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
        process_entry *entry = &table->entries[table->count++];
        entry->pid = process->pid;
        entry->ppid = process->ppid == 0 ? 1 : process->ppid;
        entry->pgid = process->pgid;
        entry->sid = process->sid;
        entry->zombie = process->state == DARWIN_PROCESS_ZOMBIE;
        entry->stopped = process->stopped;
        entry->self = process == invocation->process;
        const darwin_cred *cred = darwin_process_cred(process);
        entry->uid = cred->uid;
        entry->gid = cred->groups[0];
        entry->start = process->start_time;
        memcpy(entry->name, process->name, sizeof(entry->name));
        size_t argc = 0;
        while (process->command_line != nullptr && process->command_line[argc] != nullptr) {
            argc++;
        }
        entry->argv = calloc(argc + 1, sizeof(char *));
        for (size_t index = 0; index < argc; ++index) {
            entry->argv[index] = strdup(process->command_line[index]);
        }
        darwin_process *leader = darwin_process_find_locked(container, process->sid);
        if (leader != nullptr && leader->tty != nullptr) {
            const char *path = darwin_tty_name(leader->tty);
            snprintf(entry->tty, sizeof(entry->tty), "%s", strncmp(path, "/dev/", 5) == 0 ? path + 5 : path);
            entry->tpgid = darwin_tty_foreground_locked(leader->tty);
        }
    }
    pthread_mutex_unlock(&container->lock);
    for (size_t index = 0; index < table->count; ++index) {
        process_entry *entry = &table->entries[index];
        if (!darwin_users_name(container, entry->uid, entry->user, sizeof(entry->user))) {
            snprintf(entry->user, sizeof(entry->user), "%u", entry->uid);
        }
    }
    qsort(table->entries, table->count, sizeof(process_entry), process_entry_compare);
}

static void process_table_free(process_table *table) {
    for (size_t index = 0; index < table->count; ++index) {
        strings_free(table->entries[index].argv);
    }
    free(table->entries);
}

static const process_entry *process_table_find(const process_table *table, pid_t pid) {
    for (size_t index = 0; index < table->count; ++index) {
        if (table->entries[index].pid == pid) {
            return &table->entries[index];
        }
    }
    return nullptr;
}

// Joins the arguments the way ps and pkill -f show them.
static char *process_arguments(const process_entry *entry) {
    size_t length = 1;
    for (size_t index = 0; entry->argv[index] != nullptr; ++index) {
        length += strlen(entry->argv[index]) + 1;
    }
    char *joined = calloc(1, length);
    for (size_t index = 0; entry->argv[index] != nullptr; ++index) {
        if (index > 0) {
            strcat(joined, " ");
        }
        strcat(joined, entry->argv[index]);
    }
    return joined;
}

static bool parse_pid_list(const char *list, pid_t **pids, size_t *count) {
    char *copy = strdup(list);
    char *cursor = copy;
    char *token;
    bool valid = true;
    while ((token = strsep(&cursor, ", \t")) != nullptr) {
        if (*token == '\0') {
            continue;
        }
        char *end;
        long value = strtol(token, &end, 10);
        if (*end != '\0' || value < 0) {
            valid = false;
            break;
        }
        *pids = realloc(*pids, (*count + 1) * sizeof(pid_t));
        (*pids)[(*count)++] = (pid_t)value;
    }
    free(copy);
    return valid;
}

static bool pid_listed(const pid_t *pids, size_t count, pid_t pid) {
    for (size_t index = 0; index < count; ++index) {
        if (pids[index] == pid) {
            return true;
        }
    }
    return false;
}

// MARK: ps

enum {
    PS_LJUST = 1,
    PS_DSIZ = 2,
};

typedef enum {
    PS_PCPU,
    PS_PMEM,
    PS_ARGS,
    PS_COMM,
    PS_COMMAND,
    PS_ZERO,
    PS_ETIME,
    PS_FLAGS,
    PS_GID,
    PS_LSTART,
    PS_PGID,
    PS_PID,
    PS_PPID,
    PS_PRI,
    PS_SESS,
    PS_START,
    PS_STATE,
    PS_TIME,
    PS_TPGID,
    PS_TT,
    PS_TTY,
    PS_UCOMM,
    PS_UID,
    PS_USER,
    PS_WCHAN,
} ps_field;

typedef struct {
    const char *name;
    const char *header;
    const char *alias;
    int flags;
    int width;
    ps_field field;
} ps_keyword;

static const ps_keyword ps_keywords[] = {
    {"%cpu", "%CPU", nullptr, 0, 5, PS_PCPU},
    {"%mem", "%MEM", nullptr, 0, 4, PS_PMEM},
    {"args", "ARGS", nullptr, PS_LJUST | PS_DSIZ, 64, PS_ARGS},
    {"comm", "COMM", nullptr, PS_LJUST | PS_DSIZ, 16, PS_COMM},
    {"command", "COMMAND", nullptr, PS_LJUST | PS_DSIZ, 16, PS_COMMAND},
    {"cpu", "CPU", nullptr, 0, 3, PS_ZERO},
    {"cputime", nullptr, "time", 0, 0, PS_TIME},
    {"etime", "ELAPSED", nullptr, PS_DSIZ, 20, PS_ETIME},
    {"f", "F", nullptr, 0, 8, PS_FLAGS},
    {"flags", nullptr, "f", 0, 0, PS_FLAGS},
    {"gid", "GID", nullptr, 0, 5, PS_GID},
    {"jobc", "JOBC", nullptr, 0, 4, PS_ZERO},
    {"lstart", "STARTED", nullptr, PS_LJUST, 28, PS_LSTART},
    {"ni", nullptr, "nice", 0, 0, PS_ZERO},
    {"nice", "NI", nullptr, 0, 2, PS_ZERO},
    {"pcpu", nullptr, "%cpu", 0, 0, PS_PCPU},
    {"pgid", "PGID", nullptr, 0, 5, PS_PGID},
    {"pid", "PID", nullptr, 0, 5, PS_PID},
    {"pmem", nullptr, "%mem", 0, 0, PS_PMEM},
    {"ppid", "PPID", nullptr, 0, 5, PS_PPID},
    {"pri", "PRI", nullptr, 0, 3, PS_PRI},
    {"rgid", "RGID", nullptr, 0, 5, PS_GID},
    {"rss", "RSS", nullptr, 0, 6, PS_ZERO},
    {"ruid", "RUID", nullptr, 0, 5, PS_UID},
    {"ruser", "RUSER", nullptr, PS_LJUST | PS_DSIZ, 16, PS_USER},
    {"sess", "SESS", nullptr, 0, 6, PS_SESS},
    {"start", "STARTED", nullptr, PS_LJUST, 7, PS_START},
    {"stat", nullptr, "state", 0, 0, PS_STATE},
    {"state", "STAT", nullptr, 0, 4, PS_STATE},
    {"svgid", "SVGID", nullptr, 0, 5, PS_GID},
    {"svuid", "SVUID", nullptr, 0, 5, PS_UID},
    {"time", "TIME", nullptr, 0, 9, PS_TIME},
    {"tpgid", "TPGID", nullptr, 0, 4, PS_TPGID},
    {"tt", "TT ", nullptr, 0, 5, PS_TT},
    {"tty", "TTY", nullptr, PS_LJUST, 8, PS_TTY},
    {"ucomm", "UCOMM", nullptr, PS_LJUST, 16, PS_UCOMM},
    {"uid", "UID", nullptr, 0, 5, PS_UID},
    {"user", "USER", nullptr, PS_LJUST | PS_DSIZ, 16, PS_USER},
    {"vsize", nullptr, "vsz", 0, 0, PS_ZERO},
    {"vsz", "VSZ", nullptr, 0, 8, PS_ZERO},
    {"wchan", "WCHAN", nullptr, PS_LJUST, 6, PS_WCHAN},
};

typedef struct {
    const ps_keyword *keyword;
    const char *header;
    int width;
} ps_column;

typedef struct {
    builtin_run *run;
    ps_column columns[64];
    char *headers[64];
    size_t column_count;
    bool brief_command;
    bool failed;
    time_t now;
} ps_state;

static void ps_add_format(ps_state *state, const char *format, bool user) {
    char *copy = strdup(format);
    char *cursor = copy;
    char *token;
    while ((token = strsep(&cursor, " \t,\n")) != nullptr) {
        if (*token == '\0') {
            continue;
        }
        char *header = strchr(token, '=');
        if (header != nullptr) {
            *header++ = '\0';
        }
        const ps_keyword *keyword = nullptr;
        for (size_t index = 0; index < sizeof(ps_keywords) / sizeof(ps_keywords[0]); ++index) {
            if (strcmp(ps_keywords[index].name, token) == 0) {
                keyword = &ps_keywords[index];
                break;
            }
        }
        if (keyword != nullptr && keyword->alias != nullptr) {
            char aliased[256];
            snprintf(aliased, sizeof(aliased), header == nullptr ? "%s" : "%s=%s", keyword->alias, header);
            ps_add_format(state, aliased, user);
            continue;
        }
        if (keyword == nullptr) {
            fprintf(state->run->err, "ps: %s: keyword not found\n", token);
            state->failed = true;
            continue;
        }
        bool present = false;
        for (size_t index = 0; index < state->column_count && !user; ++index) {
            present |= state->columns[index].keyword == keyword;
        }
        if (present || state->column_count == sizeof(state->columns) / sizeof(state->columns[0])) {
            continue;
        }
        ps_column *column = &state->columns[state->column_count];
        column->keyword = keyword;
        column->header = keyword->header;
        if (header != nullptr) {
            state->headers[state->column_count] = strdup(header);
            column->header = state->headers[state->column_count];
        }
        column->width = (keyword->flags & PS_DSIZ) != 0 ? 0 : keyword->width;
        state->column_count++;
    }
    free(copy);
}

// Formats the value of `field` for `entry`; the result is malloc'ed.
static char *ps_value(ps_state *state, const process_entry *entry, ps_field field) {
    char *text = nullptr;
    switch (field) {
    case PS_PCPU:
    case PS_PMEM:
        return strdup("0.0");
    case PS_ARGS:
    case PS_COMM:
    case PS_COMMAND: {
        if (entry->zombie) {
            return strdup("<defunct>");
        }
        bool arguments = field == PS_ARGS || (field == PS_COMMAND && !state->brief_command);
        if (entry->argv[0] == nullptr) {
            asprintf(&text, "(%s)", entry->name);
            return text;
        }
        const char *first = entry->argv[0];
        if (state->brief_command && field != PS_ARGS) {
            const char *slash = strrchr(first, '/');
            return strdup(slash == nullptr ? first : slash + 1);
        }
        return arguments ? process_arguments(entry) : strdup(first);
    }
    case PS_ZERO:
        return strdup("0");
    case PS_ETIME: {
        long elapsed = (long)(state->now - entry->start.tv_sec);
        if (elapsed > 100 * 86400) {
            asprintf(&text, "%ld-%02ld:%02ld:%02ld", elapsed / 86400, elapsed / 3600 % 24, elapsed / 60 % 60,
                     elapsed % 60);
        } else if (elapsed > 86400) {
            asprintf(&text, "%02ld-%02ld:%02ld:%02ld", elapsed / 86400, elapsed / 3600 % 24, elapsed / 60 % 60,
                     elapsed % 60);
        } else if (elapsed > 3600) {
            asprintf(&text, "%02ld:%02ld:%02ld", elapsed / 3600, elapsed / 60 % 60, elapsed % 60);
        } else {
            asprintf(&text, "%02ld:%02ld", elapsed / 60, elapsed % 60);
        }
        return text;
    }
    case PS_FLAGS:
        return strdup(entry->zombie ? "2004" : "4004");
    case PS_GID:
        asprintf(&text, "%d", (int)entry->gid);
        return text;
    case PS_LSTART: {
        char buffer[64];
        time_t start = entry->start.tv_sec;
        struct tm local;
        strftime(buffer, sizeof(buffer), "%a %b %e %H:%M:%S %Y", localtime_r(&start, &local));
        return strdup(buffer);
    }
    case PS_PGID:
        asprintf(&text, "%d", entry->pgid);
        return text;
    case PS_PID:
        asprintf(&text, "%d", entry->pid);
        return text;
    case PS_PPID:
        asprintf(&text, "%d", entry->ppid);
        return text;
    case PS_PRI:
        return strdup("31");
    case PS_SESS:
        return strdup("0");
    case PS_START: {
        char buffer[64];
        time_t start = entry->start.tv_sec;
        struct tm local;
        localtime_r(&start, &local);
        if (state->now - start < 86400) {
            strftime(buffer, sizeof(buffer), "%l:%M%p", &local);
        } else if (state->now - start < 7 * 86400) {
            strftime(buffer, sizeof(buffer), "%a%I%p", &local);
        } else {
            strftime(buffer, sizeof(buffer), "%e%b%y", &local);
        }
        return strdup(buffer);
    }
    case PS_STATE: {
        char buffer[8];
        size_t length = 0;
        buffer[length++] = entry->zombie ? 'Z' : entry->stopped ? 'T' : entry->self ? 'R' : 'S';
        if (entry->pid == entry->sid) {
            buffer[length++] = 's';
        }
        if (entry->tty[0] != '\0' && entry->pgid == entry->tpgid) {
            buffer[length++] = '+';
        }
        buffer[length] = '\0';
        return strdup(buffer);
    }
    case PS_TIME:
        return strdup("0:00.00");
    case PS_TPGID:
        asprintf(&text, "%d", entry->tty[0] == '\0' ? 0 : entry->tpgid);
        return text;
    case PS_TT:
        if (entry->tty[0] == '\0') {
            return strdup("??");
        }
        return strdup(strncmp(entry->tty, "tty", 3) == 0 ? entry->tty + 3 : entry->tty);
    case PS_TTY:
        return strdup(entry->tty[0] == '\0' ? "??" : entry->tty);
    case PS_UCOMM:
        return strdup(entry->name);
    case PS_UID:
        asprintf(&text, "%d", (int)entry->uid);
        return text;
    case PS_USER:
        return strdup(entry->user);
    case PS_WCHAN:
        return strdup("-");
    }
    return strdup("");
}

static int ps_main(builtin_run *run, int argc, char **argv) {
    ps_state state = {.run = run, .now = time(nullptr)};
    darwin_invocation *invocation = run->invocation;
    int terminal_width = 79;
    const char *columns = environment_value(invocation->envp, "COLUMNS");
    struct winsize size;
    if (columns != nullptr && *columns != '\0') {
        terminal_width = atoi(columns);
    } else {
        for (int fd = 1; fd >= 0; fd = fd == 1 ? 2 : fd == 2 ? 0 : -1) {
            if (invocation->stdio[fd] != nullptr && file_control(invocation->stdio[fd], TIOCGWINSZ, &size) == 0 &&
                size.ws_col > 0) {
                terminal_width = size.ws_col - 1;
                break;
            }
        }
    }
    struct termios attributes;
    bool output_terminal =
        invocation->stdio[1] != nullptr && file_control(invocation->stdio[1], TIOCGETA, &attributes) == 0;
    // BSD-style options without a dash ("ps aux") select the traditional formats.
    bool posix = true;
    if (argc > 1 && argv[1][0] != '-') {
        posix = false;
        char *rewritten;
        asprintf(&rewritten, "-%s", argv[1]);
        free(argv[1]);
        argv[1] = rewritten;
    }
    bool all = false;
    int keep_detached = -1;
    bool keep_implied = false;
    bool formatted = false;
    int width_requests = 0;
    pid_t *pids = nullptr;
    size_t pid_count = 0;
    pid_t *groups = nullptr;
    size_t group_count = 0;
    bool user_selected = false;
    bool any_selector = false;
    const char *spec = posix ? "aACcdeEfg:G:hjLlMmO:o:p:rSTt:U:u:vwx" : "aACcdeEgG:hjLlMmO:o:p:rSTt:U:uvwx";
    options parser = {};
    int option;
    int status = 0;
    while ((option = option_next(&parser, argc, argv, spec)) != -1) {
        switch (option) {
        case 'A':
            any_selector = true;
            all = true;
            keep_detached = 1;
            break;
        case 'a':
            any_selector = true;
            all = true;
            break;
        case 'c':
            state.brief_command = true;
            break;
        case 'e':
            if (posix) {
                any_selector = true;
                all = true;
                keep_detached = 1;
            }
            break;
        case 'f':
            terminal_width = 0;
            ps_add_format(&state, posix ? "uid pid ppid cpu=C start=STIME tty time command=CMD"
                                        : "user pid ppid cpu=C start=STIME tty time command=CMD",
                          false);
            formatted = true;
            break;
        case 'g':
            if (!parse_pid_list(parser.argument, &groups, &group_count)) {
                fprintf(run->err, "ps: %s: illegal process group\n", parser.argument);
                status = 1;
            }
            any_selector = true;
            keep_implied = true;
            break;
        case 'j':
            ps_add_format(&state, "user,pid,ppid,pgid,sess,jobc,state,tt,time,command", false);
            formatted = true;
            break;
        case 'l':
            ps_add_format(&state,
                          posix ? "uid pid ppid flags cpu pri nice vsz=SZ rss wchan state=S tty time command=CMD"
                                : "uid,pid,ppid,cpu,pri,nice,vsz,rss,wchan,state,tt,time,command",
                          false);
            formatted = true;
            break;
        case 'O':
            ps_add_format(&state, "pid", true);
            ps_add_format(&state, parser.argument, true);
            ps_add_format(&state, "tt,state,time,command", true);
            formatted = true;
            break;
        case 'o':
            ps_add_format(&state, parser.argument, true);
            formatted = true;
            break;
        case 'p':
            if (!parse_pid_list(parser.argument, &pids, &pid_count)) {
                fprintf(run->err, "ps: %s: illegal process id\n", parser.argument);
                status = 1;
            }
            any_selector = true;
            break;
        case 'U':
        case 'G':
        case 't':
            any_selector = true;
            keep_implied = true;
            user_selected = true;
            break;
        case 'u':
            if (posix) {
                any_selector = true;
                keep_implied = true;
                user_selected = true;
            } else {
                ps_add_format(&state, "user,pid,%cpu,%mem,vsz,rss,tt,state,start,time,command", false);
                formatted = true;
            }
            break;
        case 'v':
            ps_add_format(&state, "pid,state,time,sl,re,pagein,vsz,rss,lim,tsiz,%cpu,%mem,command", false);
            formatted = true;
            break;
        case 'w':
            terminal_width = width_requests++ > 0 ? 0 : terminal_width < 131 ? 131 : terminal_width;
            break;
        case 'x':
            keep_detached = 1;
            break;
        case 'C':
        case 'd':
        case 'E':
        case 'h':
        case 'm':
        case 'M':
        case 'r':
        case 'S':
        case 'T':
        case 'L':
            break;
        default:
            fprintf(run->err, "%s\n%s\n%s\n%s\n",
                    "usage: ps [-AaCcEefhjlMmrSTvwXx] [-O fmt | -o fmt] [-G gid[,gid...]]",
                    posix ? "          [-g grp[,grp...]] [-u [uid,uid...]]" : "          [-u]",
                    "          [-p pid[,pid...]] [-t tty[,tty...]] [-U user[,user...]]", "       ps [-L]");
            status = 1;
            goto done;
        }
    }
    for (int index = parser.index; index < argc; ++index) {
        if (argv[index][0] < '0' || argv[index][0] > '9') {
            fprintf(run->err, "ps: illegal argument: %s\n", argv[index]);
            status = 1;
            goto done;
        }
        parse_pid_list(argv[index], &pids, &pid_count);
        any_selector = true;
    }
    if (status != 0) {
        goto done;
    }
    if (!output_terminal) {
        terminal_width = 0;
    }
    if (keep_detached < 0) {
        keep_detached = keep_implied ? 1 : 0;
    }
    if (!formatted) {
        ps_add_format(&state, posix ? "pid tty time command=CMD" : "pid,tt,state,time,command", false);
    }
    if (state.column_count == 0) {
        status = 1;
        goto done;
    }
    process_table table = {};
    process_table_load(&table, invocation);
    const process_entry **kept = calloc(table.count == 0 ? 1 : table.count, sizeof(process_entry *));
    size_t kept_count = 0;
    for (size_t index = 0; index < table.count; ++index) {
        const process_entry *entry = &table.entries[index];
        bool keep = pid_listed(pids, pid_count, entry->pid);
        if (!keep && !(keep_detached == 0 && entry->tty[0] == '\0')) {
            keep = all || !any_selector || user_selected || pid_listed(groups, group_count, entry->pgid);
        }
        if (keep) {
            kept[kept_count++] = entry;
        }
    }
    char ***values = calloc(kept_count == 0 ? 1 : kept_count, sizeof(char **));
    for (size_t row = 0; row < kept_count; ++row) {
        values[row] = calloc(state.column_count, sizeof(char *));
        for (size_t column = 0; column < state.column_count; ++column) {
            ps_column *info = &state.columns[column];
            values[row][column] = ps_value(&state, kept[row], info->keyword->field);
            if ((info->keyword->flags & PS_DSIZ) != 0) {
                int length = (int)strlen(values[row][column]);
                info->width = length > info->width ? length : info->width;
                info->width = info->width > info->keyword->width ? info->keyword->width : info->width;
            }
        }
    }
    int total_width = 0;
    bool any_header = false;
    for (size_t column = 0; column < state.column_count; ++column) {
        ps_column *info = &state.columns[column];
        int header_length = (int)strlen(info->header);
        info->width = header_length > info->width ? header_length : info->width;
        total_width += info->width + 1;
        any_header |= header_length > 0;
    }
    total_width--;
    FILE *out = run->out;
    if (any_header) {
        for (size_t column = 0; column < state.column_count; ++column) {
            ps_column *info = &state.columns[column];
            bool last = column + 1 == state.column_count;
            if ((info->keyword->flags & PS_LJUST) != 0 && last) {
                fputs(info->header, out);
            } else if ((info->keyword->flags & PS_LJUST) != 0) {
                fprintf(out, "%-*s", info->width, info->header);
            } else {
                fprintf(out, "%*s", info->width, info->header);
            }
            if (!last) {
                fputc(' ', out);
            }
        }
        fputc('\n', out);
    }
    for (size_t row = 0; row < kept_count; ++row) {
        for (size_t column = 0; column < state.column_count; ++column) {
            ps_column *info = &state.columns[column];
            const char *value = values[row][column];
            bool last = column + 1 == state.column_count;
            ps_field field = info->keyword->field;
            if (field == PS_ARGS || field == PS_COMM || field == PS_COMMAND) {
                if (!last) {
                    fprintf(out, "%-*.*s", info->width, info->width, value);
                } else if (terminal_width == 0) {
                    fputs(value, out);
                } else {
                    int left = terminal_width - (total_width - info->width);
                    if (left < 1) {
                        left = info->width;
                    }
                    fprintf(out, "%.*s", left, value);
                }
            } else if (field == PS_TT) {
                fprintf(out, "%*.*s ", info->width - 1, info->width - 1, value);
            } else if (field == PS_STATE || (info->keyword->flags & PS_LJUST) != 0) {
                fprintf(out, "%-*s", info->width, value);
            } else {
                fprintf(out, "%*s", info->width, value);
            }
            if (!last) {
                fputc(' ', out);
            }
        }
        fputc('\n', out);
    }
    for (size_t row = 0; row < kept_count; ++row) {
        for (size_t column = 0; column < state.column_count; ++column) {
            free(values[row][column]);
        }
        free(values[row]);
    }
    free(values);
    if (kept_count == 0 || state.failed) {
        status = 1;
    }
    free(kept);
    process_table_free(&table);
done:
    for (size_t column = 0; column < state.column_count; ++column) {
        free(state.headers[column]);
    }
    free(pids);
    free(groups);
    return status;
}

// MARK: pgrep and pkill

static int signal_number(const char *name) {
    char *end;
    long number = strtol(name, &end, 10);
    if (*end == '\0') {
        return number > 0 && number < NSIG ? (int)number : -1;
    }
    if (strncasecmp(name, "SIG", 3) == 0) {
        name += 3;
    }
    for (int signal = 1; signal < NSIG; ++signal) {
        if (strcasecmp(sys_signame[signal], name) == 0) {
            return signal;
        }
    }
    return -1;
}

static int pkill_main_common(builtin_run *run, int argc, char **argv, bool grep) {
    int signal = SIGTERM;
    char *const *arguments = argv;
    int count = argc;
    if (!grep && count > 1 && arguments[1][0] == '-') {
        int number = signal_number(arguments[1] + 1);
        if (number > 0) {
            signal = number;
            arguments++;
            count--;
        }
    }
    char **words = calloc((size_t)count + 1, sizeof(char *));
    for (int index = 0; index < count; ++index) {
        words[index] = arguments[index];
    }
    bool criteria = false, match_arguments = false, long_format = false, newest = false, oldest = false;
    bool inverse = false, exact = false, quiet = false, ancestors = false;
    int flags = REG_EXTENDED;
    const char *delimiter = "\n";
    pid_t *parents = nullptr, *groups = nullptr;
    size_t parent_count = 0, group_count = 0;
    options parser = {};
    int option;
    int status = 0;
    while ((option = option_next(&parser, count, words, "DF:G:ILP:U:ac:d:fg:ilnoqt:u:vx")) != -1) {
        switch (option) {
        case 'P':
            parse_pid_list(parser.argument, &parents, &parent_count);
            criteria = true;
            break;
        case 'g':
            parse_pid_list(parser.argument, &groups, &group_count);
            criteria = true;
            break;
        case 'a':
            ancestors = true;
            break;
        case 'd':
            if (!grep) {
                goto usage;
            }
            delimiter = parser.argument;
            break;
        case 'f':
            match_arguments = true;
            break;
        case 'i':
            flags |= REG_ICASE;
            break;
        case 'l':
            long_format = true;
            break;
        case 'n':
            newest = criteria = true;
            break;
        case 'o':
            oldest = criteria = true;
            break;
        case 'q':
            if (!grep) {
                goto usage;
            }
            quiet = true;
            break;
        case 'v':
            inverse = true;
            break;
        case 'x':
            exact = true;
            break;
        case 'G':
        case 'U':
        case 'u':
        case 't':
        case 'F':
            criteria = true;
            break;
        case 'D':
        case 'L':
        case 'I':
        case 'c':
            break;
        default:
        usage:
            fprintf(run->err,
                    "usage: %s %s [-F pidfile] [-G gid]\n"
                    "             [-P ppid] [-U uid] [-g pgrp] [-t tty] [-u euid]\n"
                    "             pattern ...\n",
                    run->name, grep ? "[-Lfilnoqvx] [-d delim]" : "[-signal] [-ILfilnovx]");
            status = 2;
            goto done;
        }
    }
    if (parser.index < count) {
        criteria = true;
    }
    if (!criteria) {
        goto usage;
    }
    if (newest && oldest) {
        fprintf(run->err, "%s: Options -n and -o are mutually exclusive\n", run->name);
        status = 3;
        goto done;
    }
    process_table table = {};
    process_table_load(&table, run->invocation);
    pid_t self = run->invocation->process->pid;
    bool *selected = calloc(table.count == 0 ? 1 : table.count, sizeof(bool));
    for (int index = parser.index; index < count; ++index) {
        regex_t expression;
        int error = regcomp(&expression, words[index], flags);
        if (error != 0) {
            char message[256];
            regerror(error, &expression, message, sizeof(message));
            fprintf(run->err, "%s: Cannot compile regular expression `%s' (%s)\n", run->name, words[index], message);
            status = 2;
            free(selected);
            process_table_free(&table);
            goto done;
        }
        for (size_t row = 0; row < table.count; ++row) {
            const process_entry *entry = &table.entries[row];
            if (entry->pid == self || entry->zombie) {
                continue;
            }
            char *subject;
            if (match_arguments) {
                subject = process_arguments(entry);
            } else if (entry->argv[0] != nullptr) {
                const char *slash = strrchr(entry->argv[0], '/');
                subject = strdup(slash == nullptr ? entry->argv[0] : slash + 1);
            } else {
                subject = strdup(entry->name);
            }
            regmatch_t match;
            if (regexec(&expression, subject, 1, &match, 0) == 0 &&
                (!exact || (match.rm_so == 0 && match.rm_eo == (regoff_t)strlen(subject)))) {
                selected[row] = true;
            }
            free(subject);
        }
        regfree(&expression);
    }
    for (size_t row = 0; row < table.count; ++row) {
        const process_entry *entry = &table.entries[row];
        if (entry->pid == self || entry->zombie) {
            continue;
        }
        if ((parent_count > 0 && !pid_listed(parents, parent_count, entry->ppid)) ||
            (group_count > 0 && !pid_listed(groups, group_count, entry->pgid))) {
            selected[row] = false;
            continue;
        }
        if (parser.index >= count) {
            selected[row] = true;
        }
    }
    if (!ancestors) {
        for (pid_t pid = self; pid != 0;) {
            const process_entry *entry = process_table_find(&table, pid);
            if (entry == nullptr) {
                break;
            }
            selected[entry - table.entries] = false;
            pid = entry->ppid == pid ? 0 : entry->ppid;
        }
    }
    if (newest || oldest) {
        ssize_t best = -1;
        for (size_t row = 0; row < table.count; ++row) {
            if (!selected[row]) {
                continue;
            }
            const struct timeval *start = &table.entries[row].start;
            bool newer = best >= 0 && timercmp(start, &table.entries[best].start, >);
            if (best < 0 || (newer && newest) || (!newer && oldest)) {
                best = (ssize_t)row;
            }
        }
        memset(selected, 0, table.count * sizeof(bool));
        if (best >= 0) {
            selected[best] = true;
        }
    }
    bool matched = false;
    bool printed = false;
    darwin_container *container = run->invocation->container;
    for (size_t row = 0; row < table.count; ++row) {
        const process_entry *entry = &table.entries[row];
        if (entry->pid == self || entry->zombie || selected[row] == inverse) {
            continue;
        }
        if (grep) {
            if (!quiet) {
                if (printed) {
                    fputs(delimiter, run->out);
                }
                if (long_format && match_arguments) {
                    char *joined = process_arguments(entry);
                    fprintf(run->out, "%d %s", entry->pid, joined);
                    free(joined);
                } else if (long_format) {
                    fprintf(run->out, "%d %s", entry->pid, entry->name);
                } else {
                    fprintf(run->out, "%d", entry->pid);
                }
                printed = true;
            }
            matched = true;
            continue;
        }
        if (long_format) {
            fprintf(run->out, "kill -%d %d\n", signal, entry->pid);
        }
        pthread_mutex_lock(&container->lock);
        darwin_process *process = darwin_process_find_locked(container, entry->pid);
        if (process != nullptr) {
            darwin_signal_post_locked(process, nullptr, signal);
            matched = true;
        }
        pthread_mutex_unlock(&container->lock);
    }
    if (printed) {
        fputc('\n', run->out);
    }
    if (!grep && long_format && !matched) {
        fprintf(run->err, "No matching processes belonging to you were found\n");
    }
    status = matched ? 0 : 1;
    free(selected);
    process_table_free(&table);
done:
    free(parents);
    free(groups);
    free(words);
    return status;
}

static int pgrep_main(builtin_run *run, int argc, char **argv) {
    return pkill_main_common(run, argc, argv, true);
}

static int pkill_main(builtin_run *run, int argc, char **argv) {
    return pkill_main_common(run, argc, argv, false);
}

// MARK: uptime

static int uptime_main(builtin_run *run, int argc, char **argv) {
    (void)argv;
    if (argc > 1) {
        fprintf(run->err, "usage: uptime\n");
        return 1;
    }
    darwin_container *container = run->invocation->container;
    FILE *out = run->out;
    time_t now = time(nullptr);
    struct tm local;
    char buffer[64];
    strftime(buffer, sizeof(buffer), "%k:%M", localtime_r(&now, &local));
    fprintf(out, "%s ", buffer);
    struct timeval boot;
    size_t size = sizeof(boot);
    struct timeval real;
    gettimeofday(&real, nullptr);
    if (darwin_sysctl_name(container, "kern.boottime", &boot, &size, nullptr, 0) == 0 && size == sizeof(boot) &&
        boot.tv_sec != 0) {
        long total = (long)(real.tv_sec - boot.tv_sec) - (real.tv_usec < boot.tv_usec ? 1 : 0);
        long seconds = total % 60;
        long minutes = total / 60;
        long hours = minutes / 60;
        minutes %= 60;
        long days = hours / 24;
        hours %= 24;
        if (total > 60) {
            minutes = (total + 30) / 60;
            hours = minutes / 60;
            minutes %= 60;
            days = hours / 24;
            hours %= 24;
        }
        fprintf(out, " up");
        if (days > 0) {
            fprintf(out, " %ld day%s,", days, days > 1 ? "s" : "");
        }
        if (hours > 0 && minutes > 0) {
            fprintf(out, " %2ld:%02ld,", hours, minutes);
        } else if (hours > 0) {
            fprintf(out, " %ld hr%s,", hours, hours > 1 ? "s" : "");
        } else if (minutes > 0) {
            fprintf(out, " %ld min%s,", minutes, minutes > 1 ? "s" : "");
        } else {
            fprintf(out, " %ld sec%s,", seconds, seconds > 1 ? "s" : "");
        }
    }
    int users = 0;
    pthread_mutex_lock(&container->lock);
    for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
        users += process->state == DARWIN_PROCESS_RUNNING && process->pid == process->sid && process->tty != nullptr;
    }
    pthread_mutex_unlock(&container->lock);
    fprintf(out, " %d user%s", users, users == 1 ? "" : "s");
    struct loadavg load;
    size = sizeof(load);
    if (darwin_sysctl_name(container, "vm.loadavg", &load, &size, nullptr, 0) == 0 && size == sizeof(load)) {
        fprintf(out, ", load averages: %.2f %.2f %.2f\n", (double)load.ldavg[0] / load.fscale,
                (double)load.ldavg[1] / load.fscale, (double)load.ldavg[2] / load.fscale);
    } else {
        fprintf(out, ", no load average information available\n");
    }
    return 0;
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
