#include "LibSwiptermDarwinExtension.h"

#include "control/backend.h"
#include "control/data.h"
#include "control/serial.h"
#include "control/server.h"
#include "darwin_broker.h"
#include "darwin_pty.h"
#include "shared/log.h"
#include "shared/usage.h"
#include "worker/launch.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/queue.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sysexits.h>
#include <unistd.h>

static_assert((int)SWIPTERM_DARWIN_TERMINAL_OUTPUT == (int)DARWIN_PTY_EVENT_OUTPUT &&
              (int)SWIPTERM_DARWIN_TERMINAL_WRITABLE == (int)DARWIN_PTY_EVENT_WRITABLE &&
              (int)SWIPTERM_DARWIN_TERMINAL_EOF == (int)DARWIN_PTY_EVENT_EOF);

static_assert((int)SWIPTERM_DARWIN_DEBUG_AHEAD == (int)DARWIN_DEBUG_AHEAD &&
              (int)SWIPTERM_DARWIN_DEBUG_REQUIRED == (int)DARWIN_DEBUG_REQUIRED);

extern int fileport_makeport(int fd, mach_port_t *port);

// A process that swipterm_darwin_spawn started.
typedef struct session {
    LIST_ENTRY(session) entry;
    pid_t process;
    uint32_t slot;
    bool service;
    bool started;
    // swipterm_darwin_spawn is about to return it.
    bool reported;
    bool ended;
    int error;
    char *message;
    darwin_login *login;
} session;

typedef struct {
    swipterm_darwin_workers options;
    darwin_container *container;
    darwin_broker *broker;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    LIST_HEAD(, session) sessions;
} workers;

static workers *workers_of(const darwin_container *container) {
    return container->backend_context;
}

// Called with the lock held.
static session *session_of(workers *workers, pid_t process) {
    session *item;
    LIST_FOREACH(item, &workers->sessions, entry) {
        if (item->process == process) {
            return item;
        }
    }
    item = calloc(1, sizeof(*item));
    item->process = process;
    LIST_INSERT_HEAD(&workers->sessions, item, entry);
    return item;
}

static void session_free(session *session) {
    LIST_REMOVE(session, entry);
    free(session->message);
    free(session);
}

// MARK: - Callbacks of the broker

static void worker_launch(void *context, uint64_t worker, mach_port_t bootstrap) {
    const swipterm_darwin_workers *options = &((workers *)context)->options;
    options->worker_launch(options->context, worker, bootstrap);
}

static void worker_kill(void *context, uint64_t worker) {
    const swipterm_darwin_workers *options = &((workers *)context)->options;
    options->worker_kill(options->context, worker);
}

static void worker_ended(void *context, uint64_t worker) {
    const swipterm_darwin_workers *options = &((workers *)context)->options;
    options->worker_ended(options->context, worker);
}

static void release_slot(darwin_registry *registry, pid_t process, int slot_index) {
    if (slot_index >= 0 && slot_index < DARWIN_SLOT_COUNT) {
        darwin_slot *slot = &registry->slots[slot_index];
        pid_t owner = slot->pid;
        if (owner == process || owner == -process) {
            darwin_slot_release(slot);
            return;
        }
    }
    for (size_t index = 0; index < DARWIN_SLOT_COUNT; ++index) {
        darwin_slot *slot = &registry->slots[index];
        pid_t owner = slot->pid;
        if (owner == process || owner == -process) {
            darwin_slot_release(slot);
        }
    }
}

static void process_started(void *context, pid_t process, int error, const char *message) {
    workers *workers = context;
    pthread_mutex_lock(&workers->lock);
    session *session = session_of(workers, process);
    if (session->service) {
        uint32_t slot = session->slot;
        if (error) {
            session_free(session);
        } else {
            session->started = true;
        }
        pthread_mutex_unlock(&workers->lock);
        if (error) {
            darwin_registry *registry = workers->container->registry;
            darwin_slot *entry = slot < DARWIN_SLOT_COUNT ? &registry->slots[slot] : nullptr;
            if (entry && (entry->pid == INT_MIN || entry->pid == process || entry->pid == -process)) {
                darwin_slot_release(entry);
            } else {
                release_slot(registry, process, -1);
            }
            darwin_service_exited(workers->container->services, process, W_EXITCODE(EX_CONFIG, 0));
        }
        return;
    }
    session->started = true;
    session->error = error;
    session->message = message ? strdup(message) : nullptr;
    pthread_cond_broadcast(&workers->changed);
    pthread_mutex_unlock(&workers->lock);
}

static void process_ended(void *context, pid_t process) {
    workers *workers = context;
    release_slot(workers->container->registry, process, darwin_broker_ended_slot(workers->broker));
    darwin_service_owner_ended(workers->container->services, process);
}

static void process_exited(void *context, pid_t process, int status) {
    workers *workers = context;
    pthread_mutex_lock(&workers->lock);
    session *session = session_of(workers, process);
    bool service = session->service;
    darwin_login *login = session->login;
    if (session->reported) {
        session_free(session);
    } else {
        session->ended = true;
    }
    pthread_mutex_unlock(&workers->lock);
    if (login) {
        darwin_login_end(login);
    }
    if (service) {
        darwin_service_exited(workers->container->services, process, status);
    } else {
        workers->options.process_exited(workers->options.context, process, status);
    }
}

static void terminal_changed(void *context, uint32_t terminal, darwin_pty_event events) {
    workers *workers = context;
    if (serial_terminal_changed(workers->container, terminal)) {
        return;
    }
    const swipterm_darwin_workers *options = &workers->options;
    options->terminal_changed(options->context, terminal, (swipterm_darwin_terminal_event)events);
}

static int sign(void *context, int source, dev_t device, ino_t inode, off_t offset, size_t size, int *fd,
                uint8_t digest[32], char **error_message) {
    workers *workers = context;
    return darwin_data_sign(workers->container, source, device, inode, offset, size, fd, digest, error_message);
}

static int fs_attach_worker(void *context, uint64_t worker, dev_t device, darwin_fs_attachment *out) {
    const darwin_data *data = darwin_data_of_device(((workers *)context)->container, device);
    return data == nullptr ? ENODEV : -darwin_fs_server_attach_worker(data->server, worker, out);
}

static void fs_worker_ended(void *context, uint64_t worker) {
    const darwin_container *container = ((workers *)context)->container;
    for (const darwin_data *data = container->data; data != nullptr; data = data->next) {
        if (data->server != nullptr) {
            darwin_fs_server_worker_ended(data->server, worker);
        }
    }
}

static bool jit_available(void *context) {
    const swipterm_darwin_workers *options = &((workers *)context)->options;
    return options->jit_available(options->context);
}

static void worker_debug(void *context, uint64_t worker, pid_t pid, darwin_debug_reason reason) {
    const swipterm_darwin_workers *options = &((workers *)context)->options;
    options->worker_debug(options->context, worker, pid, (swipterm_darwin_debug_reason)reason);
}

static void worker_prepare_pages(void *context, uint64_t worker, pid_t pid, const uint64_t *pages, size_t page_count) {
    const swipterm_darwin_workers *options = &((workers *)context)->options;
    options->worker_prepare_pages(options->context, worker, pid, pages, page_count);
}

static void process_used(void *context, const char *name, uint64_t cpu_ticks, uint64_t energy) {
    darwin_usage_add(((workers *)context)->container->registry, name, cpu_ticks, energy);
}

// MARK: - Processes

static int add_file(int fd, mach_port_t *ports, size_t *count) {
    if (fileport_makeport(fd, &ports[*count]) != 0) {
        return errno;
    }
    ++*count;
    return 0;
}

static int add_standard_file(const swipterm_darwin_spawn_options *options, int index, mach_port_t *ports, size_t *count,
                             bool *non_terminal) {
    if (options->stdio[index] >= 0) {
        struct stat st;
        *non_terminal = fstat(options->stdio[index], &st) == 0 && !S_ISSOCK(st.st_mode);
        return add_file(options->stdio[index], ports, count);
    }
    *non_terminal = true;
    int fd = open("/dev/null", (index == 0 ? O_RDONLY : O_WRONLY) | O_CLOEXEC);
    int error = fd < 0 ? errno : add_file(fd, ports, count);
    close(fd);
    return error;
}

static int start(workers *workers, const swipterm_darwin_spawn_options *options, uint32_t slot,
                 const darwin_payload *payload, bool service, pid_t *process_out, char **error_message) {
    if (!workers) {
        return ESRCH;
    }
    uint32_t terminal = 0;
    if (!service) {
        for (int index = 0; options->session && !terminal && index < 3; ++index) {
            terminal = options->stdio[index] < 0 ? 0 : darwin_pty_of_slave(workers->broker, options->stdio[index]);
        }
    }
    pthread_mutex_lock(&workers->lock);
    pid_t process = 0;
    int error = darwin_broker_spawn(workers->broker, payload, terminal, &process);
    if (error) {
        pthread_mutex_unlock(&workers->lock);
        return darwin_error(error_message, "find a worker for", options->path, error);
    }
    session *session = session_of(workers, process);
    session->slot = slot;
    if (service) {
        session->service = true;
        session->reported = true;
        pthread_mutex_unlock(&workers->lock);
        *process_out = process;
        return 0;
    }
    darwin_login *login = nullptr;
    char line[16];
    snprintf(line, sizeof(line), "ttys%03u", terminal);
    while (!session->started) {
        pthread_cond_wait(&workers->changed, &workers->lock);
        session = session_of(workers, process);
    }
    error = session->error;
    if (error && session->message) {
        darwin_set_error(error_message, "%s", session->message);
    }
    if (error || session->ended) {
        session_free(session);
    } else {
        session->reported = true;
        if (terminal && darwin_login_begin(workers->container, options->user, line, process, &login) == 0) {
            session->login = login;
        }
    }
    pthread_mutex_unlock(&workers->lock);
    *process_out = process;
    return error;
}

static int spawn_process(darwin_container *container, const swipterm_darwin_spawn_options *options, int directory,
                         fs_transfer_ref transfer, darwin_slot *slot, bool service, pid_t *process,
                         char **error_message) {
    bool has_virtual_cwd = directory < 0;
    // The process that claimed the slot is not one of the container.
    slot->pid = INT_MIN;
    uint32_t slot_index = (uint32_t)darwin_slot_index(container, slot);
    alignas(launch_program) uint8_t storage[sizeof(launch_program) + 3 * sizeof(launch_fd)] = {};
    launch_program *launch = (launch_program *)storage;
    launch->state = (launch_state){
        .slot = slot_index,
        .fd_count = 3,
        .umask = 022,
        .has_virtual_cwd = has_virtual_cwd,
        .transfer = transfer,
    };
    strlcpy(launch->state.name, slot->name, sizeof(launch->state.name));
    mach_port_t ports[4];
    size_t count = 0;
    int error = has_virtual_cwd ? 0 : add_file(directory, ports, &count);
    for (int index = 0; !error && index < 3; ++index) {
        bool non_terminal = false;
        error = add_standard_file(options, index, ports, &count, &non_terminal);
        launch->fds[index] = (launch_fd){.fd = index, .state.non_terminal = non_terminal};
    }
    if (error) {
        darwin_error(error_message, "send the files of", options->path, error);
    } else {
        darwin_payload payload = {.data = launch, .size = sizeof(storage), .ports = ports, .port_count = count};
        error = start(workers_of(container), options, slot_index, &payload, service, process, error_message);
    }
    for (size_t index = 0; index < count; ++index) {
        mach_port_deallocate(mach_task_self(), ports[index]);
    }
    return error;
}

static int spawn(darwin_container *container, const swipterm_darwin_spawn_options *options, int directory,
                 fs_transfer_ref transfer, darwin_slot *slot, pid_t *process, char **error_message) {
    return spawn_process(container, options, directory, transfer, slot, false, process, error_message);
}

static int spawn_service(darwin_container *container, const swipterm_darwin_spawn_options *options, int directory,
                         fs_transfer_ref transfer, darwin_slot *slot, pid_t *process, char **error_message) {
    return spawn_process(container, options, directory, transfer, slot, true, process, error_message);
}

static pid_t process_of(darwin_container *container, pid_t peer) {
    workers *workers = workers_of(container);
    return workers ? darwin_broker_process_of_worker(workers->broker, peer) : 0;
}

static int kill_process(darwin_container *container, pid_t process, int signal) {
    workers *workers = workers_of(container);
    return workers ? darwin_broker_kill(workers->broker, process, signal) : ESRCH;
}

static void kill_all(darwin_container *container) {
    workers *workers = workers_of(container);
    if (workers) {
        darwin_broker_kill(workers->broker, -1, SIGKILL);
    }
}

static void count_usage(darwin_container *container) {
    darwin_broker_count_usage(workers_of(container)->broker);
}

static void destroy(darwin_container *container) {
    workers *workers = workers_of(container);
    if (!workers) {
        return;
    }
    darwin_broker_destroy(workers->broker);
    session *session;
    while ((session = LIST_FIRST(&workers->sessions))) {
        if (!session->service) {
            workers->options.process_exited(workers->options.context, session->process, SIGKILL);
        }
        session_free(session);
    }
    pthread_cond_destroy(&workers->changed);
    pthread_mutex_destroy(&workers->lock);
    free(workers);
    container->backend_context = nullptr;
}

// MARK: - Terminals of serial ports

static int terminal_create(darwin_container *container, darwin_terminal *terminal) {
    terminal->master = -1;
    return darwin_pty_create(workers_of(container)->broker, nullptr, nullptr, &terminal->number);
}

static void terminal_close(darwin_container *container, const darwin_terminal *terminal) {
    darwin_pty_close(workers_of(container)->broker, terminal->number);
}

static int terminal_open(darwin_container *container, const darwin_terminal *terminal, int *fd) {
    return darwin_pty_open_slave(workers_of(container)->broker, terminal->number, fd);
}

static ssize_t terminal_read(darwin_container *container, const darwin_terminal *terminal, void *buffer, size_t size) {
    return darwin_pty_read(workers_of(container)->broker, terminal->number, buffer, size);
}

static ssize_t terminal_write(darwin_container *container, const darwin_terminal *terminal, const void *buffer,
                              size_t size) {
    return darwin_pty_write(workers_of(container)->broker, terminal->number, buffer, size);
}

static int terminal_get_attributes(darwin_container *container, const darwin_terminal *terminal,
                                   struct termios *attributes) {
    return darwin_pty_get_termios(workers_of(container)->broker, terminal->number, attributes);
}

static int terminal_set_attributes(darwin_container *container, const darwin_terminal *terminal,
                                   const struct termios *attributes) {
    return darwin_pty_set_termios(workers_of(container)->broker, terminal->number, attributes);
}

static const darwin_backend backend = {
    .spawn = spawn,
    .spawn_service = spawn_service,
    .process_of = process_of,
    .kill = kill_process,
    .kill_all = kill_all,
    .count_usage = count_usage,
    .destroy = destroy,
    .terminals =
        {
            .create = terminal_create,
            .close = terminal_close,
            .open = terminal_open,
            .read = terminal_read,
            .write = terminal_write,
            .get_attributes = terminal_get_attributes,
            .set_attributes = terminal_set_attributes,
        },
};

int swipterm_darwin_create_with_workers(const swipterm_darwin_options *options,
                                        const swipterm_darwin_workers *callbacks, darwin_container **out,
                                        char **error_message) {
    darwin_registry_virtual = true;
    darwin_container *container;
    int error = darwin_container_create(options, &backend, &container, error_message);
    if (error) {
        return error;
    }
    workers *workers = calloc(1, sizeof(*workers));
    workers->options = *callbacks;
    workers->container = container;
    LIST_INIT(&workers->sessions);
    pthread_mutex_init(&workers->lock, nullptr);
    pthread_cond_init(&workers->changed, nullptr);
    darwin_broker_options broker = {
        .idle_workers = callbacks->idle_workers,
        .callbacks = {.worker_launch = worker_launch,
                      .worker_kill = worker_kill,
                      .worker_ended = worker_ended,
                      .process_started = process_started,
                      .process_ended = process_ended,
                      .process_exited = process_exited,
                      .pty_changed = terminal_changed,
                      .worker_debug = callbacks->worker_debug ? worker_debug : nullptr,
                      .worker_prepare_pages = callbacks->worker_prepare_pages ? worker_prepare_pages : nullptr},
        .sign = sign,
        .fs_attach_worker = fs_attach_worker,
        .fs_worker_ended = fs_worker_ended,
        .jit_available = callbacks->jit_available ? jit_available : nullptr,
        .jit_history = callbacks->jit_history,
        .process_used = process_used,
        .context = workers,
        .worker_data = container->run_path,
        .worker_data_size = strlen(container->run_path) + 1,
        .service_port = container->services ? container->services->broker_port : MACH_PORT_NULL,
    };
    error = darwin_broker_create(&broker, &workers->broker);
    if (error) {
        free(workers);
        darwin_error(error_message, "create the broker of", container->run_path, error);
        swipterm_darwin_destroy(container);
        return error;
    }
    container->backend_context = workers;
    *out = container;
    return 0;
}

void swipterm_darwin_worker_ended(darwin_container *container, uint64_t worker, const char *reason) {
    darwin_broker_worker_ended(workers_of(container)->broker, worker, reason);
}

void swipterm_darwin_worker_debugged(darwin_container *container, uint64_t worker, bool attached,
                                     const char *error_message) {
    darwin_broker_worker_debugged(workers_of(container)->broker, worker, attached, error_message);
}

void swipterm_darwin_worker_pages_prepared(darwin_container *container, uint64_t worker, int error,
                                           const char *error_message) {
    darwin_broker_worker_pages_prepared(workers_of(container)->broker, worker, error, error_message);
}

void swipterm_darwin_trim_idle_workers(darwin_container *container, size_t keep) {
    workers *pool = container ? workers_of(container) : nullptr;
    if (pool && pool->broker) {
        darwin_broker_trim_idle(pool->broker, keep);
    }
}

int swipterm_darwin_kill(darwin_container *container, pid_t process, int signal) {
    return darwin_broker_kill(workers_of(container)->broker, process, signal);
}

// MARK: - Terminals

int swipterm_darwin_terminal_create(darwin_container *container, unsigned short columns, unsigned short rows,
                                    uint32_t *terminal, int *slave) {
    darwin_broker *broker = workers_of(container)->broker;
    int error = darwin_pty_create(broker, nullptr, &(struct winsize){.ws_col = columns, .ws_row = rows}, terminal);
    if (!error && (error = darwin_pty_open_slave(broker, *terminal, slave))) {
        darwin_pty_close(broker, *terminal);
    }
    return error;
}

void swipterm_darwin_terminal_close(darwin_container *container, uint32_t terminal) {
    darwin_pty_close(workers_of(container)->broker, terminal);
}

int swipterm_darwin_terminal_resize(darwin_container *container, uint32_t terminal, unsigned short columns,
                                    unsigned short rows) {
    return darwin_pty_set_size(workers_of(container)->broker, terminal,
                               &(struct winsize){.ws_col = columns, .ws_row = rows});
}

ssize_t swipterm_darwin_terminal_read(darwin_container *container, uint32_t terminal, void *buffer, size_t size) {
    return darwin_pty_read(workers_of(container)->broker, terminal, buffer, size);
}

ssize_t swipterm_darwin_terminal_write(darwin_container *container, uint32_t terminal, const void *buffer,
                                       size_t size) {
    return darwin_pty_write(workers_of(container)->broker, terminal, buffer, size);
}
