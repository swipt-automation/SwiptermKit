#define TTYDEFCHARS

#include "control/serial.h"

#include "shared/log.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/param.h>
#include <sys/ttydefaults.h>
#include <unistd.h>

enum : size_t {
    OUTPUT_LIMIT = 1 << 20,
    INPUT_LIMIT = 1 << 16,
    TRANSFER_SIZE = 4096,
};

// MARK: - Terminals of the kernel

static int device_create(darwin_container *, darwin_terminal *terminal) {
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    char name[128];
    if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0 || ptsname_r(master, name, sizeof(name)) != 0) {
        int error = errno;
        if (master >= 0) {
            close(master);
        }
        return error;
    }
    fcntl(master, F_SETFD, FD_CLOEXEC);
    fcntl(master, F_SETFL, O_NONBLOCK);
    *terminal = (darwin_terminal){master, (uint32_t)strtoul(name + strcspn(name, "0123456789"), nullptr, 10)};
    return 0;
}

static void device_close(darwin_container *, const darwin_terminal *terminal) {
    close(terminal->master);
}

static int device_open(darwin_container *, const darwin_terminal *terminal, int *fd) {
    char path[32];
    snprintf(path, sizeof(path), "/dev/ttys%03u", terminal->number);
    *fd = open(path, O_RDWR | O_NOCTTY | O_CLOEXEC);
    return *fd < 0 ? errno : 0;
}

static ssize_t device_read(darwin_container *, const darwin_terminal *terminal, void *buffer, size_t size) {
    ssize_t count = read(terminal->master, buffer, size);
    return count < 0 ? -errno : count;
}

static ssize_t device_write(darwin_container *, const darwin_terminal *terminal, const void *buffer, size_t size) {
    ssize_t count = write(terminal->master, buffer, size);
    return count < 0 ? -errno : count;
}

static int device_get_attributes(darwin_container *, const darwin_terminal *terminal, struct termios *attributes) {
    return tcgetattr(terminal->master, attributes) == 0 ? 0 : errno;
}

static int device_set_attributes(darwin_container *, const darwin_terminal *terminal,
                                 const struct termios *attributes) {
    return tcsetattr(terminal->master, TCSANOW, attributes) == 0 ? 0 : errno;
}

static const darwin_terminals device_terminals = {
    .create = device_create,
    .close = device_close,
    .open = device_open,
    .read = device_read,
    .write = device_write,
    .get_attributes = device_get_attributes,
    .set_attributes = device_set_attributes,
};

static const darwin_terminals *terminals_of(const darwin_container *container) {
    return container->backend ? &container->backend->terminals : &device_terminals;
}

// MARK: - Requests

static darwin_container *container_of(const serial_port *port) {
    return port->device->usb->container;
}

static dispatch_queue_t queue_of(const serial_port *port) {
    return port->device->usb->queue;
}

static serial_port *port_retain(serial_port *port) {
    ++port->references;
    return port;
}

static void port_release(serial_port *port) {
    if (--port->references) {
        return;
    }
    dispatch_release(port->sources);
    dispatch_release(port->requests);
    dispatch_release(port->outputs);
    dispatch_release(port->inputs);
    dispatch_release(port->closed);
    free(port->outgoing);
    free(port->incoming);
    usb_device_release(port->device);
    free(port);
}

void serial_query(serial_port *port, uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t size,
                  void (^handler)(const uint8_t *data, size_t size)) {
    dispatch_group_enter(port->requests);
    port_retain(port);
    usb_control(port->device, type, request, value, index, nullptr, size, ^(usb_result result) {
        handler(result.buffer + USB_HEADROOM, result.status ? 0 : result.length);
        free(result.buffer);
        dispatch_group_leave(port->requests);
        port_release(port);
    });
}

void serial_request(serial_port *port, uint8_t type, uint8_t request, uint16_t value, uint16_t index, const void *data,
                    uint16_t size) {
    dispatch_group_enter(port->requests);
    port_retain(port);
    usb_control(port->device, type, request, value, index, data, size, ^(usb_result result) {
        free(result.buffer);
        dispatch_group_leave(port->requests);
        port_release(port);
    });
}

static void after(serial_port *port, dispatch_group_t group, void (^handler)(void)) {
    port_retain(port);
    dispatch_group_notify(group, queue_of(port), ^{
        handler();
        port_release(port);
    });
}

// MARK: - Data

static void set_active(dispatch_source_t source, bool *active, bool value) {
    if (source && *active != value) {
        *active = value;
        if (value) {
            dispatch_resume(source);
        } else {
            dispatch_suspend(source);
        }
    }
}

static void close_port(serial_port *port);
static void collect_output(serial_port *port);

static void send_output(serial_port *port) {
    enum : uint32_t { MAX_TRANSFERS = 8 };

    if (port->removed || port->device->lost) {
        port->outgoing_size = 0;
        return;
    }
    size_t offset = 0;
    while (port->output_count < MAX_TRANSFERS && offset < port->outgoing_size) {
        usb_request request = {
            .endpoint = port->output,
            .length = (uint32_t)MIN(port->outgoing_size - offset, TRANSFER_SIZE),
            .data = port->outgoing + offset,
            .owner = port,
        };
        offset += request.length;
        ++port->output_count;
        dispatch_group_enter(port->outputs);
        port_retain(port);
        usb_submit_request(port->device, &request, ^(usb_result result) {
            free(result.buffer);
            --port->output_count;
            if (result.status == USB_STALLED) {
                usb_clear_stall(port->device, port->output, ^(int32_t){});
            }
            collect_output(port);
            dispatch_group_leave(port->outputs);
            port_release(port);
        });
    }
    port->outgoing_size -= offset;
    memmove(port->outgoing, port->outgoing + offset, port->outgoing_size);
}

static void collect_output(serial_port *port) {
    bool unused = false;
    while (port->open && !port->removed && port->outgoing_size < OUTPUT_LIMIT) {
        if (port->outgoing_capacity - port->outgoing_size < TRANSFER_SIZE) {
            port->outgoing_capacity = MAX(port->outgoing_capacity * 2, 4 * TRANSFER_SIZE);
            port->outgoing = realloc(port->outgoing, port->outgoing_capacity);
        }
        darwin_container *container = container_of(port);
        ssize_t count = terminals_of(container)->read(container, &port->terminal, port->outgoing + port->outgoing_size,
                                                      port->outgoing_capacity - port->outgoing_size);
        if (count <= 0) {
            unused = count != -EAGAIN;
            break;
        }
        port->outgoing_size += (size_t)count;
    }
    send_output(port);
    if (unused && !port->closing) {
        close_port(port);
    }
    set_active(port->reader, &port->reading, port->open && !port->closing && port->outgoing_size < OUTPUT_LIMIT);
}

// Waits until the device has everything that processes wrote so far.
static void drain(serial_port *port, void (^handler)(void)) {
    collect_output(port);
    if (port->output_count) {
        after(port, port->outputs, ^{ drain(port, handler); });
    } else {
        handler();
    }
}

static void receive_input(serial_port *port);

static void deliver_input(serial_port *port) {
    darwin_container *container = container_of(port);
    size_t offset = 0;
    while (offset < port->incoming_size) {
        ssize_t count = terminals_of(container)->write(container, &port->terminal, port->incoming + offset,
                                                       port->incoming_size - offset);
        if (count <= 0) {
            break;
        }
        offset += (size_t)count;
    }
    port->incoming_size -= offset;
    memmove(port->incoming, port->incoming + offset, port->incoming_size);
    set_active(port->writer, &port->writing, port->incoming_size != 0);
    receive_input(port);
}

static void accept_input(serial_port *port, const uint8_t *data, size_t size) {
    size_t header = port->driver->header_size, packet = header ? port->input_size : MAX(size, 1);
    port->incoming = realloc(port->incoming, port->incoming_size + size + 1);
    for (size_t offset = 0; offset + header <= size && offset < size; offset += packet) {
        size_t count = MIN(size - offset, packet) - header;
        if (header) {
            port->driver->received(port, data + offset);
        }
        memcpy(port->incoming + port->incoming_size, data + offset + header, count);
        port->incoming_size += count;
    }
}

static bool receives(const serial_port *port) {
    return port->open && !port->closing && !port->removed && !port->device->lost;
}

static void submit_input(serial_port *port, uint8_t endpoint, uint32_t size, void (^handler)(usb_result result)) {
    usb_request request = {.endpoint = endpoint, .length = size, .owner = port};
    dispatch_group_enter(port->inputs);
    port_retain(port);
    usb_submit_request(port->device, &request, ^(usb_result result) {
        handler(result);
        free(result.buffer);
        dispatch_group_leave(port->inputs);
        port_release(port);
    });
}

static bool failed(int32_t status) {
    return status != USB_SUCCESS && status != USB_UNDERRUN;
}

static void receive_input(serial_port *port) {
    enum : uint32_t { MAX_TRANSFERS = 4 };

    while (receives(port) && port->input_count < MAX_TRANSFERS && port->incoming_size < INPUT_LIMIT) {
        ++port->input_count;
        submit_input(port, port->input, (uint32_t)MAX(TRANSFER_SIZE, port->input_size), ^(usb_result result) {
            --port->input_count;
            if (!receives(port)) {
                return;
            }
            if (failed(result.status)) {
                port_retain(port);
                usb_clear_stall(port->device, port->input, ^(int32_t status) {
                    if (!status) {
                        receive_input(port);
                    }
                    port_release(port);
                });
                return;
            }
            accept_input(port, result.buffer + USB_HEADROOM, result.length);
            deliver_input(port);
        });
    }
}

static void receive_notifications(serial_port *port) {
    if (!receives(port) || !port->notification || !port->driver->notified) {
        return;
    }
    submit_input(port, port->notification, port->notification_size, ^(usb_result result) {
        if (!failed(result.status)) {
            port->driver->notified(port, result.buffer + USB_HEADROOM, result.length);
            receive_notifications(port);
        }
    });
}

// MARK: - Opening and closing

static void open_port(serial_port *port, usb_client *client, void (^handler)(int error)) {
    if (port->open) {
        // The last process may have closed it just now.
        collect_output(port);
    }
    if (port->closing) {
        after(port, port->closed, ^{ open_port(port, client, handler); });
        return;
    }
    if (port->removed || client->closed) {
        handler(ENXIO);
        return;
    }
    if (!port->open && (usb_claimed(port->device, port->control) || usb_claimed(port->device, port->data))) {
        handler(EBUSY);
        return;
    }
    darwin_container *container = container_of(port);
    const darwin_terminals *terminals = terminals_of(container);
    int error = terminals->open(container, &port->terminal, &client->terminal);
    if (error || port->open) {
        client->terminal = error ? -1 : client->terminal;
        after(port, port->requests, ^{ handler(error); });
        return;
    }
    port->attributes = (struct termios){
        .c_cflag = CREAD | CS8 | HUPCL,
        .c_ispeed = B9600,
        .c_ospeed = B9600,
    };
    memcpy(port->attributes.c_cc, ttydefchars, sizeof(port->attributes.c_cc));
    terminals->set_attributes(container, &port->terminal, &port->attributes);
    port->open = true;
    ++port->session;
    port->status = 0;
    port->lines = TIOCM_DTR | TIOCM_RTS;
    port->driver->start(port);
    after(port, port->requests, ^{
        port->driver->configure(port);
        port->driver->set_lines(port);
        after(port, port->requests, ^{
            receive_notifications(port);
            receive_input(port);
            collect_output(port);
            handler(port->removed ? ENXIO : 0);
        });
    });
}

static void discard_output(serial_port *port) {
    port->outgoing_size = 0;
    usb_abort(port->device, port->output, port);
}

static void close_port(serial_port *port) {
    enum : int64_t { DRAIN_TIME = 5 * NSEC_PER_SEC };

    port->closing = true;
    dispatch_group_enter(port->closed);
    uint32_t session = port->session;
    port_retain(port);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, DRAIN_TIME), queue_of(port), ^{
        if (port->closing && port->session == session) {
            discard_output(port);
        }
        port_release(port);
    });
    drain(port, ^{
        if (port->attributes.c_cflag & HUPCL) {
            port->lines = 0;
            port->driver->set_lines(port);
        }
        if (port->driver->stop) {
            port->driver->stop(port);
        }
        port->incoming_size = 0;
        set_active(port->writer, &port->writing, false);
        usb_abort_owner(port->device, port);
        after(port, port->inputs, ^{
            after(port, port->requests, ^{
                port->open = port->closing = false;
                dispatch_group_leave(port->closed);
            });
        });
    });
}

static serial_port *find_port(const darwin_usb *usb, uint32_t terminal) {
    for (const usb_device *device = usb->devices; device; device = device->next) {
        for (serial_port *port = device->ports; port; port = port->next) {
            if (port->terminal.number == terminal) {
                return port;
            }
        }
    }
    return nullptr;
}

void serial_open(usb_client *client, const usb_message *request, uint32_t terminal) {
    usb_message header = *request;
    usb_client_retain(client);
    void (^reply)(int) = ^(int error) {
        int32_t status = error;
        usb_client_reply(client, &header, &status, sizeof(status));
        usb_client_release(client);
    };
    serial_port *port = client->terminal < 0 ? find_port(client->usb, terminal) : nullptr;
    if (port) {
        open_port(port, client, reply);
    } else {
        reply(ENXIO);
    }
}

bool serial_terminal_changed(darwin_container *container, uint32_t terminal) {
    if (terminal >= DARWIN_MAX_TERMINALS || !container->registry->serial_ports[terminal]) {
        return false;
    }
    darwin_usb *usb = container->usb;
    dispatch_async(usb->queue, ^{
        serial_port *port = find_port(usb, terminal);
        if (port) {
            deliver_input(port);
            collect_output(port);
        }
    });
    return true;
}

// MARK: - Control

static void change_lines(serial_port *port, int set, int clear) {
    port->lines = (port->lines | set) & ~clear & (TIOCM_DTR | TIOCM_RTS);
    port->driver->set_lines(port);
}

static void update_attributes(serial_port *port) {
    darwin_container *container = container_of(port);
    struct termios attributes;
    if (terminals_of(container)->get_attributes(container, &port->terminal, &attributes) != 0) {
        return;
    }
    // A speed of 0 hangs up.
    bool hung_up = !attributes.c_ospeed;
    if (hung_up) {
        attributes.c_ospeed = port->attributes.c_ospeed;
    }
    const tcflag_t flags = CSIZE | CSTOPB | PARENB | PARODD | CCTS_OFLOW | CRTS_IFLOW;
    // Some chips lose data even when nothing changes.
    bool changed =
        attributes.c_ospeed != port->attributes.c_ospeed || ((attributes.c_cflag ^ port->attributes.c_cflag) & flags);
    port->attributes = attributes;
    if (changed) {
        port->driver->configure(port);
    }
    if (hung_up) {
        change_lines(port, 0, TIOCM_DTR | TIOCM_RTS);
    }
}

static void flush(serial_port *port, bool input, bool output) {
    if (port->driver->flush) {
        port->driver->flush(port, input, output);
    }
    if (input) {
        port->incoming_size = 0;
        set_active(port->writer, &port->writing, false);
        receive_input(port);
    }
    if (output) {
        discard_output(port);
    }
}

void serial_control(usb_client *client, const usb_message *request, const usb_serial_control *control) {
    usb_message header = *request;
    serial_port *port = find_port(client->usb, control->terminal);
    if (!port || !port->open) {
        usb_client_reply(client, &header, &(usb_serial_state){.error = ENXIO}, sizeof(usb_serial_state));
        return;
    }
    usb_client_retain(client);
    void (^reply)(void) = ^{
        after(port, port->requests, ^{
            usb_serial_state state = {port->removed ? ENXIO : 0, (uint32_t)(port->lines | port->status)};
            usb_client_reply(client, &header, &state, sizeof(state));
            usb_client_release(client);
        });
    };
    switch (control->action) {
    case USB_SERIAL_ATTRIBUTES:
        update_attributes(port);
        break;
    case USB_SERIAL_LINES:
        change_lines(port, (int)control->set, (int)control->clear);
        break;
    case USB_SERIAL_BREAK:
        port->driver->set_break(port, control->set);
        break;
    case USB_SERIAL_DRAIN:
        drain(port, reply);
        return;
    case USB_SERIAL_FLUSH:
        flush(port, control->set & FREAD, control->set & FWRITE);
        break;
    case USB_SERIAL_STATE:
        if (port->driver->read_status) {
            port->driver->read_status(port);
        }
        break;
    }
    reply();
}

// MARK: - Ports

size_t serial_ports_describe(const usb_device *device, uint8_t *out) {
    size_t count = 0;
    for (const serial_port *port = device->ports; port; port = port->next, ++count) {
        if (!out) {
            continue;
        }
        usb_serial_info info = {.interface = port->data};
        memcpy(info.base, port->name, port->base_length);
        strlcpy(info.suffix, port->name + port->base_length, sizeof(info.suffix));
        memcpy(out + count * sizeof(info), &info, sizeof(info));
    }
    return count;
}

bool serial_uses(const usb_device *device, uint8_t interface) {
    for (const serial_port *port = device->ports; port; port = port->next) {
        if (port->open && (interface == port->control || interface == port->data)) {
            return true;
        }
    }
    return false;
}

static bool find_endpoints(serial_port *port) {
    size_t size;
    const uint8_t *configuration = usb_configuration(port->device, &size);
    const usb_descriptor *item = nullptr;
    const usb_interface_descriptor *interface = nullptr;
    while ((item = usb_next_descriptor(configuration, size, item))) {
        if (item->type == DESCRIPTOR_INTERFACE && item->length >= sizeof(*interface)) {
            interface = (const void *)item;
            continue;
        }
        if (!interface || interface->alternate || item->type != DESCRIPTOR_ENDPOINT ||
            item->length < sizeof(usb_endpoint_descriptor)) {
            continue;
        }
        const usb_endpoint_descriptor *endpoint = (const void *)item;
        uint8_t type = endpoint->attributes & ENDPOINT_TYPE;
        if (type == ENDPOINT_BULK && interface->number == port->data) {
            if (!(endpoint->address & ENDPOINT_IN)) {
                port->output = port->output ?: endpoint->address;
            } else if (!port->input) {
                port->input = endpoint->address;
                port->input_size = endpoint->packet_size;
            }
        } else if (type == ENDPOINT_INTERRUPT && endpoint->address & ENDPOINT_IN &&
                   interface->number == port->control) {
            port->notification = endpoint->address;
            port->notification_size = endpoint->packet_size;
        }
    }
    return port->input && port->input_size && port->output;
}

// Returns the digits by which names tell the ports of the same bus apart, as macOS does: 0x14200000 becomes 1420.
static void location_name(uint32_t location, char name[12]) {
    while (location && !(location & 0xF)) {
        location >>= 4;
    }
    snprintf(name, 12, "%x0", location);
}

static bool name_shared(const serial_port *named) {
    for (const usb_device *device = named->device->usb->devices; device; device = device->next) {
        for (const serial_port *port = device->ports; port; port = port->next) {
            if (port != named && strcmp(port->name, named->name) == 0) {
                return true;
            }
        }
    }
    return false;
}

static void name_port(serial_port *port, bool several) {
    const usb_device *device = port->device;
    char location[12], identity[64], index[4] = "";
    location_name(device->info.location, location);
    const char *serial = usb_string(device, device->info.descriptor[16]);
    strlcpy(identity, serial && *serial ? serial : location, sizeof(identity));
    for (char *character = identity; *character; ++character) {
        if (!isalnum((unsigned char)*character) && !strchr("-._", *character)) {
            *character = '_';
        }
    }
    port->base_length = strlen(port->driver->base);
    if (port->base_length && port->driver->base[port->base_length - 1] != '-') {
        snprintf(index, sizeof(index), "%u", port->data);
    } else if (several) {
        snprintf(index, sizeof(index), "%u", port->index);
    }
    snprintf(port->name, sizeof(port->name), "%s%s%s", port->driver->base, identity, index);
    if (name_shared(port)) {
        snprintf(port->name, sizeof(port->name), "%s%s-%s%s", port->driver->base, identity, location, index);
    }
}

static const char *const prefixes[] = {"cu", "tty"};

static dispatch_source_t watch(serial_port *port, dispatch_source_type_t type, void (*handler)(serial_port *port)) {
    dispatch_source_t source = dispatch_source_create(type, (uintptr_t)port->terminal.master, 0, queue_of(port));
    dispatch_source_set_event_handler(source, ^{ handler(port); });
    dispatch_group_enter(port->sources);
    dispatch_source_set_cancel_handler(source, ^{ dispatch_group_leave(port->sources); });
    return source;
}

static int create_port(serial_port *port) {
    darwin_container *container = container_of(port);
    int error = terminals_of(container)->create(container, &port->terminal);
    if (!error && port->terminal.number >= DARWIN_MAX_TERMINALS) {
        terminals_of(container)->close(container, &port->terminal);
        error = EMFILE;
    }
    if (error) {
        return error;
    }
    if (!container->backend) {
        port->reader = watch(port, DISPATCH_SOURCE_TYPE_READ, collect_output);
        port->writer = watch(port, DISPATCH_SOURCE_TYPE_WRITE, deliver_input);
    }
    container->registry->serial_ports[port->terminal.number] = true;
    ++container->registry->serial_port_count;
    char target[16], link[128];
    snprintf(target, sizeof(target), "ttys%03u", port->terminal.number);
    for (size_t index = 0; index < sizeof(prefixes) / sizeof(*prefixes); ++index) {
        snprintf(link, sizeof(link), "root/dev/%s.%s", prefixes[index], port->name);
        if (symlinkat(target, container->run_lock, link) != 0) {
            darwin_log("create %s: %s\n", link, strerror(errno));
        }
    }
    return 0;
}

static void destroy_port(serial_port *port) {
    darwin_container *container = container_of(port);
    port->removed = true;
    for (size_t index = 0; index < sizeof(prefixes) / sizeof(*prefixes); ++index) {
        char link[128];
        snprintf(link, sizeof(link), "root/dev/%s.%s", prefixes[index], port->name);
        unlinkat(container->run_lock, link, 0);
    }
    container->registry->serial_ports[port->terminal.number] = false;
    --container->registry->serial_port_count;
    port->outgoing_size = port->incoming_size = 0;
    usb_abort_owner(port->device, port);
    dispatch_source_t *sources[] = {&port->reader, &port->writer};
    bool *active[] = {&port->reading, &port->writing};
    for (size_t index = 0; index < 2; ++index) {
        if (*sources[index]) {
            set_active(*sources[index], active[index], true);
            dispatch_source_cancel(*sources[index]);
            dispatch_release(*sources[index]);
            *sources[index] = nullptr;
        }
    }
    after(port, port->sources, ^{ terminals_of(container)->close(container, &port->terminal); });
    port_release(port);
}

void serial_ports_create(usb_device *device) {
    size_t size;
    const uint8_t *configuration = usb_configuration(device, &size);
    const usb_descriptor *item = nullptr;
    serial_port **link = &device->ports;
    uint8_t count = 0;
    while (configuration && (item = usb_next_descriptor(configuration, size, item))) {
        const usb_interface_descriptor *interface = (const void *)item;
        serial_match match;
        if (item->type != DESCRIPTOR_INTERFACE || item->length < sizeof(*interface) || interface->alternate ||
            !serial_driver_find(device, interface, &match)) {
            continue;
        }
        serial_port *port = calloc(1, sizeof(*port));
        port->device = usb_device_retain(device);
        port->references = 1;
        port->driver = match.driver;
        port->control = match.control;
        port->data = match.data;
        port->type = match.type;
        port->sources = dispatch_group_create();
        port->requests = dispatch_group_create();
        port->outputs = dispatch_group_create();
        port->inputs = dispatch_group_create();
        port->closed = dispatch_group_create();
        if (!find_endpoints(port)) {
            port_release(port);
            continue;
        }
        port->index = count++;
        *link = port;
        link = &port->next;
    }
    for (link = &device->ports; *link;) {
        serial_port *port = *link;
        name_port(port, count > 1);
        int error = create_port(port);
        if (error) {
            darwin_log("create the terminal of %s: %s\n", port->name, strerror(error));
            *link = port->next;
            port_release(port);
        } else {
            link = &port->next;
        }
    }
}

void serial_ports_destroy(usb_device *device) {
    while (device->ports) {
        serial_port *port = device->ports;
        device->ports = port->next;
        destroy_port(port);
    }
}
