#include "broker/protocol.h"

#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static pthread_key_t reply_key;

static void destroy_reply_port(void *value) {
    mach_port_mod_refs(mach_task_self(), (mach_port_t)(uintptr_t)value, MACH_PORT_RIGHT_RECEIVE, -1);
}

static void create_reply_key(void) {
    pthread_key_create(&reply_key, destroy_reply_port);
}

// A signal handler that makes a call in the middle of another one gets a port of its own.
static mach_port_t take_reply_port(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, create_reply_key);
    mach_port_t port = (mach_port_t)(uintptr_t)pthread_getspecific(reply_key);
    if (port) {
        pthread_setspecific(reply_key, nullptr);
    } else {
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
    }
    return port;
}

static void return_reply_port(mach_port_t port) {
    void *other = pthread_getspecific(reply_key);
    pthread_setspecific(reply_key, (void *)(uintptr_t)port);
    if (other) {
        destroy_reply_port(other);
    }
}

static int notify(mach_port_t broker, const broker_message *message) {
    broker_destination destination = {
        .port = broker, .type = MACH_MSG_TYPE_COPY_SEND, .port_type = MACH_MSG_TYPE_COPY_SEND, .wait = true};
    return broker_send(destination, message) == KERN_SUCCESS ? 0 : ECONNRESET;
}

static int call_on_port(mach_port_t broker, broker_message *message, bool interruptible, broker_packet *packet,
                        mach_port_t port) {
    static _Atomic uint64_t next_request;
    message->request = atomic_fetch_add_explicit(&next_request, 1, memory_order_relaxed) + 1;
    broker_destination destination = {
        .port = broker,
        .type = MACH_MSG_TYPE_COPY_SEND,
        .reply_to = port,
        .port_type = MACH_MSG_TYPE_COPY_SEND,
        .wait = true,
    };
    if (broker_send(destination, message) != KERN_SUCCESS) {
        return ECONNRESET;
    }
    for (;;) {
        kern_return_t result = broker_receive(destination.reply_to, interruptible ? MACH_RCV_INTERRUPT : 0, packet);
        if (result == MACH_RCV_INTERRUPTED && interruptible) {
            interruptible = false;
            broker_message cancel = {.kind = BROKER_CANCEL, .request = message->request};
            notify(broker, &cancel);
            continue;
        }
        if (result != KERN_SUCCESS || packet->message.kind != BROKER_REPLY) {
            return ECONNRESET;
        }
        return packet->message.error;
    }
}

static int call_message(mach_port_t broker, broker_message *message, bool interruptible, broker_packet *packet) {
    packet->message = (broker_message){};
    packet->mapping = 0;
    mach_port_t port = take_reply_port();
    if (!port) {
        return ENOMEM;
    }
    int error = call_on_port(broker, message, interruptible, packet, port);
    return_reply_port(port);
    return error;
}

static int call_text(mach_port_t broker, broker_kind kind, const void *data, size_t size, const char *text, void *reply,
                     size_t reply_size) {
    broker_packet packet;
    broker_message message = {.kind = kind, .data = data, .size = size};
    broker_message_add_text(&message, text);
    int error = call_message(broker, &message, false, &packet);
    if (!error && reply_size) {
        memcpy(reply, packet.message.data, reply_size);
    }
    broker_packet_dispose(&packet);
    return error;
}

static int call(mach_port_t broker, broker_kind kind, const void *data, size_t size, void *reply, size_t reply_size) {
    return call_text(broker, kind, data, size, nullptr, reply, reply_size);
}

mach_port_t worker_xpc_broker_port;

int darwin_client_hello(mach_port_t bootstrap, const darwin_worker_identity *identity, mach_port_t *control_out,
                        void *data, size_t capacity) {
    mach_port_t control;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &control) != KERN_SUCCESS) {
        return ENOMEM;
    }
    mach_port_insert_right(mach_task_self(), control, control, MACH_MSG_TYPE_MAKE_SEND);
    mach_port_t ports[2] = {control};
    task_get_special_port(mach_task_self(), TASK_NAME_PORT, &ports[1]);
    broker_message message = {
        .kind = BROKER_WORKER_HELLO, .data = identity, .size = sizeof(*identity), .ports = ports, .port_count = 2};
    broker_packet packet;
    int error = call_message(bootstrap, &message, false, &packet);
    if (!error && packet.message.size > capacity) {
        error = EMSGSIZE;
    }
    if (!error && packet.message.size) {
        memcpy(data, packet.message.data, packet.message.size);
    }
    size_t taken = 0;
    if (!error && packet.message.port_count > 0) {
        if (MACH_PORT_VALID(worker_xpc_broker_port)) {
            mach_port_deallocate(mach_task_self(), worker_xpc_broker_port);
        }
        worker_xpc_broker_port = packet.message.ports[0];
        taken = 1;
    }
    for (size_t index = taken; index < packet.message.port_count; ++index) {
        if (MACH_PORT_VALID(packet.message.ports[index])) {
            mach_port_deallocate(mach_task_self(), packet.message.ports[index]);
        }
    }
    broker_packet_dispose(&packet);
    mach_port_deallocate(mach_task_self(), control);
    mach_port_deallocate(mach_task_self(), ports[1]);
    if (error) {
        mach_port_mod_refs(mach_task_self(), control, MACH_PORT_RIGHT_RECEIVE, -1);
        return error;
    }
    *control_out = control;
    return 0;
}

int darwin_client_idle(mach_port_t bootstrap) {
    broker_message message = {.kind = BROKER_WORKER_IDLE};
    return notify(bootstrap, &message);
}

int darwin_client_idle_fds(mach_port_t bootstrap, uint64_t host_fd_mask) {
    broker_message message = {.kind = BROKER_WORKER_IDLE, .data = &host_fd_mask, .size = sizeof(host_fd_mask)};
    return notify(bootstrap, &message);
}

int darwin_client_start_failed(mach_port_t bootstrap, int error, const char *message) {
    int32_t status = error;
    return call_text(bootstrap, BROKER_WORKER_FAIL, &status, sizeof(status), message, nullptr, 0);
}

int darwin_client_receive_assignment(mach_port_t control, darwin_assignment *assignment) {
    vm_address_t storage;
    vm_size_t size = sizeof(broker_packet);
    if (vm_allocate(mach_task_self(), &storage, size, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) {
        return ENOMEM;
    }
    broker_packet *packet = (broker_packet *)storage;
    if (broker_receive(control, 0, packet) != KERN_SUCCESS || packet->message.kind != BROKER_ASSIGN) {
        broker_packet_dispose(packet);
        vm_deallocate(mach_task_self(), storage, size);
        return ECONNRESET;
    }
    const broker_message *message = &packet->message;
    const broker_assign *head = message->data;
    *assignment = (darwin_assignment){
        .kind = head->kind,
        .process = head->process,
        .parent = head->parent,
        .group = head->group,
        .session = head->session,
        .pty = head->pty,
        .broker = message->ports[0],
        .data = head + 1,
        .size = message->size - sizeof(*head),
        .ports = message->ports + 1,
        .port_count = message->port_count - 1,
        .storage = packet,
    };
    return 0;
}

void darwin_client_assignment_dispose(darwin_assignment *assignment) {
    for (size_t index = 0; index < assignment->port_count; ++index) {
        if (MACH_PORT_VALID(assignment->ports[index])) {
            mach_port_deallocate(mach_task_self(), assignment->ports[index]);
        }
    }
    broker_packet_dispose(assignment->storage);
    vm_deallocate(mach_task_self(), (vm_address_t)assignment->storage, sizeof(broker_packet));
    assignment->storage = nullptr;
    assignment->port_count = 0;
}

int darwin_client_ready(mach_port_t broker, const darwin_jit_traits *jit, mach_port_t *events_out) {
    mach_port_t events;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &events) != KERN_SUCCESS) {
        return ENOMEM;
    }
    mach_port_limits_t limits = {.mpl_qlimit = MACH_PORT_QLIMIT_LARGE};
    mach_port_set_attributes(mach_task_self(), events, MACH_PORT_LIMITS_INFO, (mach_port_info_t)&limits,
                             MACH_PORT_LIMITS_INFO_COUNT);
    mach_port_insert_right(mach_task_self(), events, events, MACH_MSG_TYPE_MAKE_SEND);
    // Events may arrive before the reply does.
    *events_out = events;
    broker_packet packet;
    broker_message message = {
        .kind = BROKER_READY, .data = jit, .size = jit ? sizeof(*jit) : 0, .ports = &events, .port_count = 1};
    int error = call_message(broker, &message, false, &packet);
    broker_packet_dispose(&packet);
    mach_port_deallocate(mach_task_self(), events);
    if (error) {
        mach_port_mod_refs(mach_task_self(), events, MACH_PORT_RIGHT_RECEIVE, -1);
        *events_out = MACH_PORT_NULL;
    }
    return error;
}

int darwin_client_fail(mach_port_t broker, int error, const char *message, bool clean, bool *recycle_out) {
    broker_exit failure = {.status = error, .clean = clean};
    return call_text(broker, BROKER_FAIL, &failure, sizeof(failure), message, recycle_out, sizeof(*recycle_out));
}

int darwin_client_receive_event(mach_port_t events, darwin_event *event) {
    broker_packet packet;
    if (broker_receive(events, 0, &packet) != KERN_SUCCESS || packet.message.kind != BROKER_EVENT) {
        return ECONNRESET;
    }
    memcpy(event, packet.message.data, sizeof(*event));
    return 0;
}

static int call_payload(mach_port_t broker, broker_kind kind, const darwin_payload *payload, pid_t *process_out) {
    broker_packet packet;
    broker_message message = {.kind = kind,
                              .data = payload->data,
                              .size = payload->size,
                              .ports = (mach_port_t *)payload->ports,
                              .port_count = payload->port_count};
    int error = call_message(broker, &message, false, &packet);
    if (!error && process_out) {
        memcpy(process_out, packet.message.data, sizeof(*process_out));
    }
    broker_packet_dispose(&packet);
    return error;
}

int darwin_client_fork(mach_port_t broker, const darwin_payload *payload, pid_t *process_out) {
    return call_payload(broker, BROKER_FORK, payload, process_out);
}

int darwin_client_spawn(mach_port_t broker, const darwin_payload *payload, pid_t *process_out) {
    return call_payload(broker, BROKER_SPAWN, payload, process_out);
}

int darwin_client_exec_prepare(mach_port_t broker, const darwin_payload *payload) {
    return call_payload(broker, BROKER_EXEC_PREPARE, payload, nullptr);
}

int darwin_client_exec_commit(mach_port_t broker) {
    return call(broker, BROKER_EXEC_COMMIT, nullptr, 0, nullptr, 0);
}

int darwin_client_executed(mach_port_t broker, const darwin_signal_state *state, const darwin_jit_traits *jit,
                           const char *name) {
    broker_executed executed = {.signals = *state, .jit = *jit};
    return call_text(broker, BROKER_EXECUTED, &executed, sizeof(executed), name, nullptr, 0);
}

int darwin_client_exit(mach_port_t broker, int status, bool clean, bool *recycle_out) {
    broker_exit options = {.status = status, .clean = clean};
    return call(broker, BROKER_EXIT, &options, sizeof(options), recycle_out, sizeof(*recycle_out));
}

int darwin_client_wait(mach_port_t broker, pid_t process, int options, pid_t *process_out, int *status_out) {
    broker_packet packet;
    broker_process_value value = {.process = process, .value = options};
    broker_message message = {.kind = BROKER_WAIT, .data = &value, .size = sizeof(value)};
    int error = call_message(broker, &message, true, &packet);
    if (!error) {
        memcpy(&value, packet.message.data, sizeof(value));
        *process_out = value.process;
        *status_out = value.value;
    }
    broker_packet_dispose(&packet);
    return error;
}

int darwin_client_kill(mach_port_t broker, pid_t process, int signal) {
    broker_process_value value = {.process = process, .value = signal};
    return call(broker, BROKER_KILL, &value, sizeof(value), nullptr, 0);
}

int darwin_client_set_group(mach_port_t broker, pid_t process, pid_t group) {
    broker_process_value value = {.process = process, .value = group};
    return call(broker, BROKER_SET_GROUP, &value, sizeof(value), nullptr, 0);
}

int darwin_client_set_session(mach_port_t broker, pid_t *session_out) {
    return call(broker, BROKER_SET_SESSION, nullptr, 0, session_out, sizeof(*session_out));
}

int darwin_client_process_info(mach_port_t broker, pid_t process, darwin_process_info *info) {
    broker_process_value value = {.process = process};
    return call(broker, BROKER_PROCESS_INFO, &value, sizeof(value), info, sizeof(*info));
}

int darwin_client_set_signal_state(mach_port_t broker, const darwin_signal_state *state) {
    return call(broker, BROKER_SIGNAL_STATE, state, sizeof(*state), nullptr, 0);
}

int darwin_client_stopped(mach_port_t broker, int signal, uint64_t sequence) {
    broker_stopped stopped = {.sequence = sequence, .signal = signal};
    broker_message message = {.kind = BROKER_STOPPED, .data = &stopped, .size = sizeof(stopped)};
    return notify(broker, &message);
}

int darwin_client_set_timer(mach_port_t broker, uint64_t value_us, uint64_t interval_us, uint64_t *old_value_us,
                            uint64_t *old_interval_us) {
    broker_timer timer = {.value = value_us, .interval = interval_us};
    int error = call(broker, BROKER_SET_TIMER, &timer, sizeof(timer), &timer, sizeof(timer));
    if (!error) {
        *old_value_us = timer.value;
        *old_interval_us = timer.interval;
    }
    return error;
}

int darwin_client_watch_process(mach_port_t broker, pid_t process, uint32_t flags, uint64_t id, mach_port_t port) {
    broker_packet packet;
    broker_watch options = {.id = id, .process = process, .flags = flags};
    broker_message message = {
        .kind = BROKER_WATCH_PROC, .data = &options, .size = sizeof(options), .ports = &port, .port_count = 1};
    int error = call_message(broker, &message, false, &packet);
    broker_packet_dispose(&packet);
    return error;
}

int darwin_client_unwatch_process(mach_port_t broker, uint64_t id) {
    broker_watch options = {.id = id};
    return call(broker, BROKER_UNWATCH_PROC, &options, sizeof(options), nullptr, 0);
}

int darwin_client_sign_prepare(mach_port_t broker, int source_fd, off_t slice_offset, size_t slice_size, size_t vmsize,
                               darwin_prepared_image *out, char **error_message) {
    *out = (darwin_prepared_image){.fd = -1};
    struct stat status;
    if (fstat(source_fd, &status) != 0) {
        return errno;
    }
    mach_port_t source;
    if (fileport_makeport(source_fd, &source) < 0) {
        return errno;
    }
    broker_sign_prepare options = {
        .offset = slice_offset,
        .size = slice_size,
        .vmsize = vmsize,
        .dev = (uint64_t)status.st_dev,
        .ino = status.st_ino,
        .file_size = status.st_size,
        .mtime_sec = status.st_mtimespec.tv_sec,
        .mtime_nsec = status.st_mtimespec.tv_nsec,
        .ctime_sec = status.st_ctimespec.tv_sec,
        .ctime_nsec = status.st_ctimespec.tv_nsec,
    };
    broker_message message = {
        .kind = BROKER_SIGN_PREPARE, .data = &options, .size = sizeof(options), .ports = &source, .port_count = 1};
    broker_packet packet;
    int error = call_message(broker, &message, false, &packet);
    mach_port_deallocate(mach_task_self(), source);
    if (error) {
        if (error_message) {
            *error_message = broker_message_copy_text(&packet.message, 0);
        }
        for (size_t index = 0; index < packet.message.port_count; ++index) {
            mach_port_deallocate(mach_task_self(), packet.message.ports[index]);
        }
    } else if (packet.message.size < sizeof(broker_sign_reply)) {
        error = ECONNRESET;
        for (size_t index = 0; index < packet.message.port_count; ++index) {
            mach_port_deallocate(mach_task_self(), packet.message.ports[index]);
        }
    } else {
        broker_sign_reply reply;
        memcpy(&reply, packet.message.data, sizeof(reply));
        out->image_id = reply.image_id;
        out->slot_base = reply.slot_base;
        out->slot_size = reply.slot_size;
        if (packet.message.port_count > 0) {
            out->fd = fileport_makefd(packet.message.ports[0]);
            error = out->fd < 0 ? errno : 0;
            for (size_t index = 0; index < packet.message.port_count; ++index) {
                mach_port_deallocate(mach_task_self(), packet.message.ports[index]);
            }
        }
    }
    broker_packet_dispose(&packet);
    return error;
}

bool darwin_client_jit_available(mach_port_t broker) {
    bool available = false;
    return call(broker, BROKER_JIT_AVAILABLE, nullptr, 0, &available, sizeof(available)) == 0 && available;
}

bool darwin_client_prefers_jit(mach_port_t broker, const darwin_jit_traits *jit) {
    bool preferred = false;
    return call(broker, BROKER_PREFERS_JIT, jit, sizeof(*jit), &preferred, sizeof(preferred)) == 0 && preferred;
}

int darwin_client_use_jit(mach_port_t broker, bool traced, char *message, size_t capacity) {
    broker_message request = {.kind = BROKER_USE_JIT, .data = &traced, .size = sizeof(traced)};
    broker_packet packet;
    int error = call_message(broker, &request, false, &packet);
    size_t size = MIN(packet.message.size, capacity - 1);
    if (size) {
        memcpy(message, packet.message.data, size);
    }
    message[size] = '\0';
    broker_packet_dispose(&packet);
    return error;
}

void darwin_pty_page_termios(const darwin_pty_page *page, struct termios *termios) {
    uint32_t sequence;
    do {
        sequence = atomic_load_explicit(&page->sequence, memory_order_acquire);
        *termios = (struct termios){
            .c_iflag = atomic_load_explicit(&page->input_flags, memory_order_relaxed),
            .c_oflag = atomic_load_explicit(&page->output_flags, memory_order_relaxed),
            .c_cflag = atomic_load_explicit(&page->control_flags, memory_order_relaxed),
            .c_lflag = atomic_load_explicit(&page->local_flags, memory_order_relaxed),
            .c_ispeed = atomic_load_explicit(&page->input_speed, memory_order_relaxed),
            .c_ospeed = atomic_load_explicit(&page->output_speed, memory_order_relaxed),
        };
        for (size_t index = 0; index < NCCS; ++index) {
            termios->c_cc[index] = atomic_load_explicit(&page->characters[index], memory_order_relaxed);
        }
        atomic_thread_fence(memory_order_acquire);
    } while ((sequence & 1) || sequence != atomic_load_explicit(&page->sequence, memory_order_relaxed));
}

void darwin_pty_page_window(const darwin_pty_page *page, struct winsize *size) {
    uint64_t window = atomic_load_explicit(&page->window, memory_order_acquire);
    memcpy(size, &window, sizeof(*size));
}

static int take_handle(broker_message *message, darwin_pty_handle *handle, int *fd_out) {
    vm_address_t address = 0;
    int error = vm_map(mach_task_self(), &address, vm_page_size, 0, VM_FLAGS_ANYWHERE, message->ports[0], 0, false,
                       VM_PROT_READ, VM_PROT_READ, VM_INHERIT_SHARE) == KERN_SUCCESS
                    ? 0
                    : ENOMEM;
    if (!error && fd_out && (*fd_out = fileport_makefd(message->ports[1])) < 0) {
        error = errno;
        vm_deallocate(mach_task_self(), address, vm_page_size);
    }
    for (size_t index = 0; index < message->port_count; ++index) {
        mach_port_deallocate(mach_task_self(), message->ports[index]);
    }
    if (!error) {
        memcpy(&handle->endpoint, message->data, sizeof(handle->endpoint));
        handle->page = (const darwin_pty_page *)address;
    }
    return error;
}

static int call_handle(mach_port_t broker, broker_kind kind, const void *data, size_t size, int *fd_out,
                       darwin_pty_handle *handle) {
    broker_packet packet;
    broker_message message = {.kind = kind, .data = data, .size = size};
    int error = call_message(broker, &message, false, &packet);
    if (!error) {
        error = take_handle(&packet.message, handle, fd_out);
    }
    broker_packet_dispose(&packet);
    return error;
}

int darwin_client_pty_open_master(mach_port_t broker, const struct termios *termios, const struct winsize *size,
                                  int *fd_out, darwin_pty_handle *handle) {
    broker_pty_open_master options = {.has_termios = termios, .has_window = size};
    if (termios) {
        options.termios = *termios;
    }
    if (size) {
        options.window = *size;
    }
    return call_handle(broker, BROKER_PTY_OPEN_MASTER, &options, sizeof(options), fd_out, handle);
}

int darwin_client_pty_open_slave(mach_port_t broker, uint32_t pty, bool no_controlling, int *fd_out,
                                 darwin_pty_handle *handle) {
    broker_pty_open_slave options = {.pty = pty, .no_controlling = no_controlling};
    return call_handle(broker, BROKER_PTY_OPEN_SLAVE, &options, sizeof(options), fd_out, handle);
}

int darwin_client_pty_identify(mach_port_t broker, int fd, darwin_pty_handle *handle) {
    struct stat status;
    if (fstat(fd, &status) < 0) {
        return errno;
    }
    if (!S_ISSOCK(status.st_mode)) {
        return ENOTTY;
    }
    broker_pty_identify options = {.device = (uint64_t)status.st_dev, .inode = status.st_ino};
    return call_handle(broker, BROKER_PTY_IDENTIFY, &options, sizeof(options), nullptr, handle);
}

int darwin_client_pty_find_master(mach_port_t broker, uint32_t pty, uint32_t *endpoint) {
    return call(broker, BROKER_PTY_FIND_MASTER, &pty, sizeof(pty), endpoint, sizeof(*endpoint));
}

void darwin_client_pty_release(darwin_pty_handle *handle) {
    vm_deallocate(mach_task_self(), (vm_address_t)handle->page, vm_page_size);
    handle->page = nullptr;
}

static bool readable(const darwin_pty_handle *handle) {
    const darwin_pty_page *page = handle->page;
    if (handle->endpoint.master) {
        return atomic_load_explicit(&page->master_out_avail, memory_order_acquire) > 0 ||
               atomic_load_explicit(&page->master_eof, memory_order_acquire);
    }
    return atomic_load_explicit(&page->slave_in_avail, memory_order_acquire) > 0 ||
           atomic_load_explicit(&page->master_closed, memory_order_acquire) ||
           atomic_load_explicit(&page->revoked_gen, memory_order_acquire) > handle->endpoint.revoked_gen;
}

bool darwin_client_pty_readable(mach_port_t broker, const darwin_pty_handle *handle, int fd) {
    if (readable(handle)) {
        return true;
    }
    uint8_t markers[64];
    ssize_t size = recv(fd, markers, sizeof(markers), MSG_DONTWAIT);
    if (!readable(handle)) {
        return false;
    }
    if (size > 0) {
        broker_message message = {
            .kind = BROKER_PTY_REARM_MARKER, .data = &handle->endpoint, .size = sizeof(handle->endpoint)};
        notify(broker, &message);
    }
    return true;
}

int darwin_client_pty_read(mach_port_t broker, const darwin_pty_handle *handle, int fd, void *buffer, size_t size,
                           bool nonblocking, bool blocked, size_t *size_out) {
    if (!size) {
        *size_out = 0;
        return 0;
    }
    broker_packet packet;
    broker_pty_read options = {
        .endpoint = handle->endpoint,
        .size = (uint32_t)MIN(size, (size_t)BROKER_READ_MAX),
        .nonblocking = nonblocking,
        .blocked = blocked,
    };
    broker_message message = {.kind = BROKER_PTY_READ, .data = &options, .size = sizeof(options)};
    int error = call_message(broker, &message, true, &packet);
    const broker_pty_read_reply *head = packet.message.data;
    bool clear = false;
    if (packet.message.size >= sizeof(*head)) {
        clear = head->clear_marker;
        *size_out = packet.message.size - sizeof(*head);
        memcpy(buffer, head + 1, *size_out);
    }
    broker_packet_dispose(&packet);
    if (clear) {
        darwin_client_pty_readable(broker, handle, fd);
    }
    return error;
}

int darwin_client_pty_prepare_write(mach_port_t broker, const darwin_pty_handle *handle, pid_t group, bool blocked) {
    const darwin_pty_page *page = handle->page;
    if (atomic_load_explicit(&page->revoked_gen, memory_order_acquire) > handle->endpoint.revoked_gen ||
        atomic_load_explicit(&page->master_closed, memory_order_acquire)) {
        return EIO;
    }
    if (blocked || !(atomic_load_explicit(&page->local_flags, memory_order_relaxed) & TOSTOP) ||
        atomic_load_explicit(&page->foreground, memory_order_relaxed) == group) {
        return 0;
    }
    broker_packet packet;
    broker_pty_control options = {.endpoint = handle->endpoint, .blocked = blocked};
    broker_message message = {.kind = BROKER_PTY_CHECK_TOSTOP, .data = &options, .size = sizeof(options)};
    int error = call_message(broker, &message, true, &packet);
    broker_packet_dispose(&packet);
    return error;
}

int darwin_client_pty_control(mach_port_t broker, const darwin_pty_handle *handle, const darwin_pty_control *control,
                              bool blocked) {
    broker_packet packet;
    broker_pty_control options = {.endpoint = handle->endpoint, .blocked = blocked, .control = *control};
    broker_message message = {.kind = BROKER_PTY_CONTROL, .data = &options, .size = sizeof(options)};
    int error = call_message(broker, &message, true, &packet);
    broker_packet_dispose(&packet);
    return error;
}

int darwin_client_pty_get_mode(mach_port_t broker, uint32_t pty, mode_t *mode) {
    broker_pty_mode options = {.pty = pty};
    uint32_t value;
    int error = call(broker, BROKER_PTY_MODE, &options, sizeof(options), &value, sizeof(value));
    if (!error) {
        *mode = (mode_t)value;
    }
    return error;
}

int darwin_client_pty_set_mode(mach_port_t broker, uint32_t pty, mode_t mode) {
    broker_pty_mode options = {.pty = pty, .mode = mode, .set = true};
    return call(broker, BROKER_PTY_MODE, &options, sizeof(options), nullptr, 0);
}
