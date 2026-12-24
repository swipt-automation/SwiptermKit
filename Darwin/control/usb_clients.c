#include "control/usb.h"

#include "control/serial.h"
#include "shared/ipc.h"
#include "shared/log.h"

#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

// MARK: - Connections

usb_client *usb_client_retain(usb_client *client) {
    ++client->references;
    return client;
}

void usb_client_release(usb_client *client) {
    if (--client->references) {
        return;
    }
    close(client->fd);
    dispatch_release(client->reader);
    dispatch_release(client->writer);
    dispatch_group_leave(client->usb->group);
    free(client);
}

void usb_client_send(usb_client *client, uint8_t *buffer, size_t size) {
    if (client->closed) {
        free(buffer);
        return;
    }
    usb_client_retain(client);
    dispatch_async(client->writer, ^{
        if (!usb_transfer_bytes(client->fd, buffer, size, true)) {
            shutdown(client->fd, SHUT_RDWR);
        }
        free(buffer);
        usb_client_release(client);
    });
}

void usb_client_reply(usb_client *client, const usb_message *request, const void *reply, size_t size) {
    uint8_t *buffer = malloc(sizeof(usb_message) + size);
    *(usb_message *)buffer = (usb_message){request->kind, (uint32_t)size, request->id};
    memcpy(buffer + sizeof(usb_message), reply, size);
    usb_client_send(client, buffer, sizeof(usb_message) + size);
}

static void reply_status(usb_client *client, const usb_message *request, int32_t status) {
    usb_client_reply(client, request, &status, sizeof(status));
}

void usb_client_close(usb_client *client) {
    if (client->closed) {
        return;
    }
    client->closed = true;
    shutdown(client->fd, SHUT_RDWR);
    darwin_usb *usb = client->usb;
    for (usb_client **link = &usb->clients; *link; link = &(*link)->next) {
        if (*link == client) {
            *link = client->next;
            break;
        }
    }
    for (usb_device *device = usb->devices; device; device = device->next) {
        for (claim **link = &device->claims; *link;) {
            claim *item = *link;
            if (item->client == client) {
                *link = item->next;
                free(item);
            } else {
                link = &item->next;
            }
        }
        usb_abort_owner(device, client);
    }
    if (client->terminal >= 0) {
        close(client->terminal);
    }
    usb_client_release(client);
}

// MARK: - Announcements

static uint8_t *describe(const usb_device *device, size_t *size_out) {
    usb_device_info info = device->info;
    info.serial_count = (uint8_t)serial_ports_describe(device, nullptr);
    size_t size =
        sizeof(info) + info.configurations_size + info.strings_size + info.serial_count * sizeof(usb_serial_info);
    uint8_t *buffer = malloc(sizeof(usb_message) + size), *position = buffer;
    *(usb_message *)buffer = (usb_message){USB_ATTACHED, (uint32_t)size, info.device};
    position += sizeof(usb_message);
    memcpy(position, &info, sizeof(info));
    position += sizeof(info);
    memcpy(position, device->configurations, info.configurations_size);
    position += info.configurations_size;
    if (info.strings_size) {
        memcpy(position, device->strings, info.strings_size);
        position += info.strings_size;
    }
    serial_ports_describe(device, position);
    *size_out = sizeof(usb_message) + size;
    return buffer;
}

void usb_announce(usb_device *device) {
    for (usb_client *client = device->usb->clients; client; client = client->next) {
        if (client->watching) {
            size_t size;
            uint8_t *message = describe(device, &size);
            usb_client_send(client, message, size);
        }
    }
}

void usb_announce_detached(darwin_usb *usb, uint32_t device) {
    for (usb_client *client = usb->clients; client; client = client->next) {
        if (client->watching) {
            usb_client_reply(client, &(usb_message){.kind = USB_DETACHED, .id = device}, nullptr, 0);
        }
    }
}

static void watch(usb_client *client, const usb_message *request) {
    client->watching = true;
    for (const usb_device *device = client->usb->devices; device; device = device->next) {
        size_t size;
        uint8_t *message = describe(device, &size);
        usb_client_send(client, message, size);
    }
    usb_client_reply(client, request, nullptr, 0);
}

// MARK: - Requests

static claim *find_claim(const usb_device *device, uint8_t interface) {
    claim *item = device->claims;
    while (item && item->interface != interface) {
        item = item->next;
    }
    return item;
}

static int32_t open_interface(usb_client *client, usb_device *device, const usb_claim *request) {
    const claim *existing = find_claim(device, request->interface);
    if (existing) {
        return existing->client == client && existing->owner == request->owner ? USB_SUCCESS : USB_EXCLUSIVE_ACCESS;
    }
    if (serial_uses(device, request->interface)) {
        return USB_EXCLUSIVE_ACCESS;
    }
    claim *item = malloc(sizeof(*item));
    *item = (claim){device->claims, client, request->owner, request->interface};
    device->claims = item;
    return USB_SUCCESS;
}

static int32_t close_interface(usb_client *client, usb_device *device, const usb_claim *request) {
    for (claim **link = &device->claims; *link; link = &(*link)->next) {
        claim *item = *link;
        if (item->client == client && item->owner == request->owner && item->interface == request->interface) {
            *link = item->next;
            free(item);
            usb_abort_interface(device, request->interface, client);
            return USB_SUCCESS;
        }
    }
    return USB_BAD_ARGUMENT;
}

static void submit(usb_client *client, usb_device *device, const usb_message *message, const usb_submit *request,
                   const uint8_t *payload) {
    usb_request transfer = {
        .endpoint = request->endpoint,
        .length = request->length,
        .timeout = request->timeout,
        .packet_count = request->packet_count,
        .packet_lengths = (const uint32_t *)payload,
        .data = payload + request->packet_count * sizeof(uint32_t),
        .owner = client,
    };
    memcpy(transfer.setup, request->setup, sizeof(transfer.setup));
    usb_message header = *message;
    usb_client_retain(client);
    bool receives = (request->endpoint ?: request->setup[0]) & ENDPOINT_IN;
    usb_submit_request(device, &transfer, ^(usb_result result) {
        size_t size =
            sizeof(usb_completion) + (receives ? result.length : 0) + result.packet_count * sizeof(usb_packet);
        *(usb_message *)result.buffer = (usb_message){header.kind, (uint32_t)size, header.id};
        usb_completion completion = {result.status, result.length, result.packet_count};
        memcpy(result.buffer + sizeof(usb_message), &completion, sizeof(completion));
        usb_client_send(client, result.buffer, sizeof(usb_message) + size);
        usb_client_release(client);
    });
}

enum : uint8_t {
    TO_INTERFACE = 0x01,
    TO_PORT = 0x23,
    SET_FEATURE = 3,
    SET_CONFIGURATION = 9,
    SET_INTERFACE = 11,
    FEATURE_PORT_RESET = 4,
};

static void configure(usb_device *device, uint8_t value, void (^handler)(int32_t status)) {
    usb_control(device, 0, SET_CONFIGURATION, value, 0, nullptr, 0, ^(usb_result result) {
        free(result.buffer);
        if (!result.status && device->info.configuration != value) {
            serial_ports_destroy(device);
            device->info.configuration = value;
            memset(device->alternates, 0, sizeof(device->alternates));
            serial_ports_create(device);
            usb_announce(device);
        } else if (!result.status) {
            memset(device->alternates, 0, sizeof(device->alternates));
        }
        handler(result.status);
    });
}

static void reset(usb_device *device, bool reenumerate, void (^handler)(int32_t status)) {
    usb_control(device, TO_PORT, SET_FEATURE, FEATURE_PORT_RESET, 0, nullptr, 0, ^(usb_result result) {
        free(result.buffer);
        if (result.status) {
            handler(result.status);
            return;
        }
        configure(device, device->info.configuration, ^(int32_t status) {
            if (!status && reenumerate) {
                serial_ports_destroy(device);
                usb_announce_detached(device->usb, device->info.device);
                while (device->claims) {
                    claim *item = device->claims;
                    device->claims = item->next;
                    free(item);
                }
                device->info.device = ++device->usb->next_device;
                device->info.session = mach_absolute_time();
                serial_ports_create(device);
                usb_announce(device);
            }
            handler(status);
        });
    });
}

static bool receive(usb_client *client, const usb_message *message, const uint8_t *data) {
    // The requests are copies because the data has no alignment, except for the one that carries more.
    union {
        uint32_t device;
        uint32_t terminal;
        usb_claim claim;
        usb_submit submit;
        usb_pipe pipe;
        usb_configure configure;
        usb_alternate alternate;
        usb_reset reset;
        usb_serial_control serial;
    } request = {};

    static const size_t sizes[] = {
        [USB_OPEN] = sizeof(usb_claim),
        [USB_CLOSE] = sizeof(usb_claim),
        [USB_SUBMIT] = sizeof(usb_submit),
        [USB_ABORT] = sizeof(usb_pipe),
        [USB_CLEAR_STALL] = sizeof(usb_pipe),
        [USB_SET_CONFIGURATION] = sizeof(usb_configure),
        [USB_SET_ALTERNATE] = sizeof(usb_alternate),
        [USB_RESET] = sizeof(usb_reset),
        [USB_SERIAL_OPEN] = sizeof(uint32_t),
        [USB_SERIAL_CONTROL] = sizeof(usb_serial_control),
    };
    usb_message header = *message;
    if (header.kind == USB_WATCH) {
        watch(client, &header);
        return true;
    }
    if (header.kind >= sizeof(sizes) / sizeof(*sizes) || !sizes[header.kind] || header.size < sizes[header.kind]) {
        return false;
    }
    memcpy(&request, data, sizes[header.kind]);
    if (header.kind == USB_SERIAL_OPEN) {
        serial_open(client, &header, request.terminal);
        return true;
    }
    if (header.kind == USB_SERIAL_CONTROL) {
        serial_control(client, &header, &request.serial);
        return true;
    }
    usb_device *device = usb_find(client->usb, request.device);
    if (header.kind == USB_SUBMIT) {
        size_t rest = header.size - sizeof(usb_submit);
        bool receives = (request.submit.endpoint ?: request.submit.setup[0]) & ENDPOINT_IN;
        if (rest < (size_t)request.submit.packet_count * sizeof(uint32_t) + (receives ? 0 : request.submit.length)) {
            return false;
        }
        if (!device) {
            usb_client_reply(client, &header, &(usb_completion){.status = USB_NO_DEVICE}, sizeof(usb_completion));
            return true;
        }
        int interface = usb_endpoint_interface(device, request.submit.endpoint);
        const claim *opened = interface < 0 ? nullptr : find_claim(device, (uint8_t)interface);
        if (interface != USB_WHOLE_DEVICE && (!opened || opened->client != client)) {
            usb_client_reply(client, &header, &(usb_completion){.status = USB_NOT_OPEN}, sizeof(usb_completion));
            return true;
        }
        submit(client, device, &header, &request.submit, data + sizeof(usb_submit));
        return true;
    }
    if (!device) {
        reply_status(client, &header, USB_NO_DEVICE);
        return true;
    }
    usb_client_retain(client);
    void (^reply)(int32_t) = ^(int32_t status) {
        reply_status(client, &header, status);
        usb_client_release(client);
    };
    switch (header.kind) {
    case USB_OPEN:
        reply(open_interface(client, device, &request.claim));
        break;
    case USB_CLOSE:
        reply(close_interface(client, device, &request.claim));
        break;
    case USB_ABORT:
        usb_abort(device, request.pipe.endpoint, client);
        reply(USB_SUCCESS);
        break;
    case USB_CLEAR_STALL:
        usb_clear_stall(device, request.pipe.endpoint, reply);
        break;
    case USB_SET_CONFIGURATION:
        configure(device, request.configure.configuration, reply);
        break;
    case USB_SET_ALTERNATE: {
        usb_alternate wanted = request.alternate;
        usb_control(device, TO_INTERFACE, SET_INTERFACE, wanted.alternate, wanted.interface, nullptr, 0,
                    ^(usb_result result) {
                        free(result.buffer);
                        if (!result.status && wanted.interface < sizeof(device->alternates)) {
                            device->alternates[wanted.interface] = wanted.alternate;
                        }
                        reply(result.status);
                    });
        break;
    }
    case USB_RESET:
        reset(device, request.reset.reenumerate, reply);
        break;
    }
    return true;
}

static void read_client(usb_client *client) {
    enum : uint32_t { MAX_MESSAGE = 17 << 20 };

    usb_message header;
    __block bool valid = true;
    while (valid && usb_transfer_bytes(client->fd, &header, sizeof(header), false) && header.size <= MAX_MESSAGE) {
        uint8_t *data = malloc(header.size ?: 1);
        valid = usb_transfer_bytes(client->fd, data, header.size, false);
        if (valid) {
            dispatch_sync(client->usb->queue, ^{ valid = !client->closed && receive(client, &header, data); });
        }
        free(data);
    }
    dispatch_sync(client->usb->queue, ^{ usb_client_close(client); });
    usb_client_release(client);
}

static void accept_client(darwin_usb *usb, int fd) {
    usb_client *client = calloc(1, sizeof(*client));
    client->usb = usb;
    // One for the reader and one for the list of clients.
    client->references = 2;
    client->fd = fd;
    client->terminal = -1;
    client->reader = dispatch_queue_create("swipterm.darwin.usb.client", DISPATCH_QUEUE_SERIAL);
    client->writer = dispatch_queue_create("swipterm.darwin.usb.client.write", DISPATCH_QUEUE_SERIAL);
    client->next = usb->clients;
    usb->clients = client;
    dispatch_group_enter(usb->group);
    dispatch_async(client->reader, ^{ read_client(client); });
}

int usb_clients_start(darwin_usb *usb, char **error_message) {
    int fd = ipc_socket(usb->container, "usb.sock", true);
    if (fd < 0) {
        return darwin_error(error_message, "create usb.sock in", usb->container->run_path, errno);
    }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    usb->listener = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0, usb->queue);
    dispatch_source_set_event_handler(usb->listener, ^{
        int accepted;
        while ((accepted = ipc_accept(fd)) >= 0) {
            fcntl(accepted, F_SETFL, 0);
            accept_client(usb, accepted);
        }
    });
    dispatch_group_enter(usb->group);
    dispatch_source_set_cancel_handler(usb->listener, ^{
        close(fd);
        dispatch_group_leave(usb->group);
    });
    dispatch_activate(usb->listener);
    return 0;
}
