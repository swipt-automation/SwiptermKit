#include "control/usb.h"

#include "control/serial.h"
#include "shared/log.h"

#include <Block.h>
#include <errno.h>
#include <libkern/OSByteOrder.h>
#include <mach/mach_time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <unistd.h>

// MARK: - The protocol of USB/IP

enum : uint32_t {
    COMMAND_SUBMIT = 1,
    COMMAND_UNLINK = 2,
    REPLY_SUBMIT = 3,
    REPLY_UNLINK = 4,

    DIRECTION_OUT = 0,
    DIRECTION_IN = 1,

    TRANSFER_ISOCHRONOUS_ASAP = 0x0002,
    TRANSFER_IN = 0x0200,

    NOT_ISOCHRONOUS = UINT32_MAX,
    MAX_TRANSFER = 16 << 20,
    MAX_PACKETS = 1024,
};

// All fields are in network byte order.
typedef struct {
    uint32_t command;
    uint32_t sequence;
    uint32_t device;
    uint32_t direction;
    uint32_t endpoint;

    union {
        struct {
            uint32_t flags;
            uint32_t length;
            uint32_t start_frame;
            uint32_t packet_count;
            uint32_t interval;
            uint8_t setup[8];
        } submit;

        struct {
            uint32_t status;
            uint32_t length;
            uint32_t start_frame;
            uint32_t packet_count;
            uint32_t error_count;
        } completion;

        struct {
            uint32_t sequence;
        } unlink;

        struct {
            uint32_t status;
        } unlinked;

        uint8_t bytes[28];
    };
} wire_header;

static_assert(sizeof(wire_header) == 48);

typedef struct {
    uint32_t offset;
    uint32_t length;
    uint32_t actual_length;
    uint32_t status;
} wire_packet;

static_assert(sizeof(wire_packet) == 16);

// The status is an error number of Linux.
static int32_t status_of(uint32_t wire) {
    switch (-(int32_t)OSSwapBigToHostInt32(wire)) {
    case 0:
        return USB_SUCCESS;
    case 2:   // ENOENT
    case 104: // ECONNRESET
        return USB_ABORTED;
    case 19:  // ENODEV
    case 108: // ESHUTDOWN
        return USB_NO_DEVICE;
    case 32: // EPIPE
        return USB_STALLED;
    case 75: // EOVERFLOW
        return USB_OVERRUN;
    case 18:  // EXDEV
    case 121: // EREMOTEIO
        return USB_UNDERRUN;
    case 62:  // ETIME
    case 71:  // EPROTO
    case 84:  // EILSEQ
    case 110: // ETIMEDOUT
        return USB_NOT_RESPONDING;
    default:
        return USB_ERROR;
    }
}

struct usb_transfer {
    usb_transfer *next;
    uint32_t sequence;
    uint32_t unlink_sequence;
    uint8_t endpoint;
    bool receives;
    bool timed_out;
    uint32_t length;
    uint32_t packet_count;
    const void *owner;
    dispatch_source_t timer;
    usb_handler handler;
};

bool usb_transfer_bytes(int fd, void *data, size_t size, bool sending) {
    uint8_t *bytes = data;
    while (size) {
        ssize_t count = sending ? write(fd, bytes, size) : read(fd, bytes, size);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return false;
        }
        bytes += count;
        size -= (size_t)count;
    }
    return true;
}

// MARK: - Devices

usb_device *usb_device_retain(usb_device *device) {
    ++device->references;
    return device;
}

void usb_device_release(usb_device *device) {
    if (--device->references) {
        return;
    }
    close(device->fd);
    dispatch_release(device->reader);
    dispatch_release(device->writer);
    dispatch_group_leave(device->usb->group);
    free(device->configurations);
    free(device->strings);
    free(device);
}

usb_device *usb_find(darwin_usb *usb, uint32_t id) {
    usb_device *device = usb->devices;
    while (device && device->info.device != id) {
        device = device->next;
    }
    return device;
}

static void send_wire(usb_device *device, uint8_t *message, size_t size) {
    usb_device_retain(device);
    dispatch_async(device->writer, ^{
        if (!usb_transfer_bytes(device->fd, message, size, true)) {
            shutdown(device->fd, SHUT_RDWR);
        }
        free(message);
        usb_device_release(device);
    });
}

static void finish(usb_device *device, usb_transfer *transfer, usb_result result) {
    usb_transfer **link = &device->transfers;
    while (*link != transfer) {
        link = &(*link)->next;
    }
    *link = transfer->next;
    if (result.status == USB_ABORTED && transfer->timed_out) {
        result.status = USB_TIMED_OUT;
    }
    if (!result.buffer) {
        result.buffer = calloc(1, USB_HEADROOM);
    }
    if (transfer->timer) {
        dispatch_source_cancel(transfer->timer);
        dispatch_release(transfer->timer);
    }
    transfer->handler(result);
    Block_release(transfer->handler);
    free(transfer);
}

static void lose(usb_device *device) {
    if (device->lost) {
        return;
    }
    device->lost = true;
    shutdown(device->fd, SHUT_RDWR);
    while (device->transfers) {
        finish(device, device->transfers, (usb_result){.status = USB_NO_DEVICE});
    }
    darwin_usb *usb = device->usb;
    for (usb_device **link = &usb->devices; *link; link = &(*link)->next) {
        if (*link == device) {
            *link = device->next;
            serial_ports_destroy(device);
            while (device->claims) {
                claim *item = device->claims;
                device->claims = item->next;
                free(item);
            }
            usb_announce_detached(usb, device->info.device);
            usb->container->callbacks.usb_released(device->context);
            usb_device_release(device);
            break;
        }
    }
}

typedef struct {
    bool known;
    bool receives;
    uint32_t length;
    uint32_t packet_count;
} expectation;

static expectation expect(usb_device *device, uint32_t sequence) {
    __block expectation result = {};
    dispatch_sync(device->usb->queue, ^{
        for (usb_transfer *item = device->transfers; item; item = item->next) {
            if (item->sequence == sequence) {
                result = (expectation){true, item->receives, item->length, item->packet_count};
            }
        }
    });
    return result;
}

static bool receive_completion(usb_device *device, const wire_header *header) {
    uint32_t sequence = OSSwapBigToHostInt32(header->sequence);
    expectation expected = expect(device, sequence);
    usb_result result = {
        .status = status_of(header->completion.status),
        .length = OSSwapBigToHostInt32(header->completion.length),
        .packet_count = expected.packet_count,
    };
    uint32_t packet_count = OSSwapBigToHostInt32(header->completion.packet_count);
    if (!expected.known || result.length > expected.length ||
        (expected.packet_count && packet_count != expected.packet_count)) {
        return false;
    }
    size_t received = expected.receives ? result.length : 0;
    result.buffer = malloc(USB_HEADROOM + received + result.packet_count * sizeof(usb_packet));
    if (!usb_transfer_bytes(device->fd, result.buffer + USB_HEADROOM, received, false)) {
        free(result.buffer);
        return false;
    }
    if (result.packet_count) {
        size_t size = result.packet_count * sizeof(wire_packet), total = 0;
        wire_packet *packets = malloc(size);
        bool complete = usb_transfer_bytes(device->fd, packets, size, false);
        for (uint32_t index = 0; complete && index < result.packet_count; ++index) {
            usb_packet packet = {
                .length = OSSwapBigToHostInt32(packets[index].actual_length),
                .status = status_of(packets[index].status),
            };
            total += packet.length;
            memcpy(result.buffer + USB_HEADROOM + received + index * sizeof(packet), &packet, sizeof(packet));
        }
        free(packets);
        if (!complete || (expected.receives && total > received)) {
            free(result.buffer);
            return false;
        }
    }
    dispatch_sync(device->usb->queue, ^{
        for (usb_transfer *item = device->transfers; item; item = item->next) {
            if (item->sequence == sequence) {
                finish(device, item, result);
                return;
            }
        }
        free(result.buffer);
    });
    return true;
}

static void read_device(usb_device *device) {
    wire_header header;
    bool valid = true;
    while (valid && usb_transfer_bytes(device->fd, &header, sizeof(header), false)) {
        switch (OSSwapBigToHostInt32(header.command)) {
        case REPLY_SUBMIT:
            valid = receive_completion(device, &header);
            break;
        case REPLY_UNLINK: {
            uint32_t sequence = OSSwapBigToHostInt32(header.sequence);
            dispatch_sync(device->usb->queue, ^{
                for (usb_transfer *item = device->transfers; item; item = item->next) {
                    if (item->unlink_sequence == sequence) {
                        finish(device, item, (usb_result){.status = USB_ABORTED});
                        return;
                    }
                }
            });
            break;
        }
        default:
            valid = false;
        }
    }
    dispatch_sync(device->usb->queue, ^{ lose(device); });
    usb_device_release(device);
}

// MARK: - Transfers

static const usb_endpoint_descriptor *find_endpoint(const usb_device *device, uint8_t address, uint8_t *number) {
    size_t size;
    const uint8_t *configuration = usb_configuration(device, &size);
    const usb_descriptor *item = nullptr;
    bool current = false;
    while (configuration && (item = usb_next_descriptor(configuration, size, item))) {
        if (item->type == DESCRIPTOR_INTERFACE && item->length >= sizeof(usb_interface_descriptor)) {
            const usb_interface_descriptor *interface = (const void *)item;
            *number = interface->number;
            current = interface->number < sizeof(device->alternates) &&
                      device->alternates[interface->number] == interface->alternate;
        } else if (current && item->type == DESCRIPTOR_ENDPOINT && item->length >= sizeof(usb_endpoint_descriptor)) {
            const usb_endpoint_descriptor *endpoint = (const void *)item;
            if (endpoint->address == address) {
                return endpoint;
            }
        }
    }
    return nullptr;
}

// The period in frames, or in microframes from high speed on.
static uint32_t interval_of(const usb_device *device, uint8_t address) {
    uint8_t interface;
    const usb_endpoint_descriptor *endpoint = address ? find_endpoint(device, address, &interface) : nullptr;
    uint8_t type = endpoint ? endpoint->attributes & ENDPOINT_TYPE : ENDPOINT_BULK;
    if (type != ENDPOINT_ISOCHRONOUS && type != ENDPOINT_INTERRUPT) {
        return 0;
    }
    if (type == ENDPOINT_INTERRUPT && device->info.speed < 2) {
        return MAX(endpoint->interval, 1);
    }
    return 1U << (MIN(MAX(endpoint->interval, 1), 16) - 1);
}

static void unlink_transfer(usb_device *device, usb_transfer *transfer) {
    if (transfer->unlink_sequence) {
        return;
    }
    transfer->unlink_sequence = ++device->sequence;
    wire_header *header = calloc(1, sizeof(*header));
    header->command = OSSwapHostToBigConstInt32(COMMAND_UNLINK);
    header->sequence = OSSwapHostToBigInt32(transfer->unlink_sequence);
    header->device = OSSwapHostToBigInt32(device->remote);
    header->unlink.sequence = OSSwapHostToBigInt32(transfer->sequence);
    send_wire(device, (uint8_t *)header, sizeof(*header));
}

static void limit_time(usb_device *device, usb_transfer *transfer, uint32_t milliseconds) {
    transfer->timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, device->usb->queue);
    dispatch_source_set_timer(transfer->timer,
                              dispatch_time(DISPATCH_TIME_NOW, (int64_t)(milliseconds * NSEC_PER_MSEC)),
                              DISPATCH_TIME_FOREVER, NSEC_PER_MSEC);
    dispatch_source_set_event_handler(transfer->timer, ^{
        transfer->timed_out = !transfer->unlink_sequence;
        unlink_transfer(device, transfer);
    });
    dispatch_activate(transfer->timer);
}

void usb_submit_request(usb_device *device, const usb_request *request, usb_handler handler) {
    bool control = !(request->endpoint & ~ENDPOINT_IN);
    bool receives = control ? (request->setup[0] & ENDPOINT_IN) && request->length : request->endpoint & ENDPOINT_IN;
    if (device->lost || request->length > MAX_TRANSFER || request->packet_count > MAX_PACKETS) {
        handler(
            (usb_result){.status = device->lost ? USB_NO_DEVICE : USB_BAD_ARGUMENT, .buffer = calloc(1, USB_HEADROOM)});
        return;
    }
    usb_transfer *transfer = calloc(1, sizeof(*transfer));
    *transfer = (usb_transfer){
        .next = device->transfers,
        .sequence = ++device->sequence,
        .endpoint = control ? 0 : request->endpoint,
        .receives = receives,
        .length = request->length,
        .packet_count = request->packet_count,
        .owner = request->owner,
        .handler = Block_copy(handler),
    };
    device->transfers = transfer;

    size_t sent = receives ? 0 : request->length;
    size_t size = sizeof(wire_header) + sent + request->packet_count * sizeof(wire_packet);
    uint8_t *message = calloc(1, size);
    wire_header *header = (wire_header *)message;
    *header = (wire_header){
        .command = OSSwapHostToBigConstInt32(COMMAND_SUBMIT),
        .sequence = OSSwapHostToBigInt32(transfer->sequence),
        .device = OSSwapHostToBigInt32(device->remote),
        .direction = OSSwapHostToBigInt32(receives ? DIRECTION_IN : DIRECTION_OUT),
        .endpoint = OSSwapHostToBigInt32(request->endpoint & ~ENDPOINT_IN),
        .submit =
            {
                .flags = OSSwapHostToBigInt32((receives ? TRANSFER_IN : 0) |
                                              (request->packet_count ? TRANSFER_ISOCHRONOUS_ASAP : 0)),
                .length = OSSwapHostToBigInt32(request->length),
                .packet_count = OSSwapHostToBigInt32(request->packet_count ?: NOT_ISOCHRONOUS),
                .interval = OSSwapHostToBigInt32(interval_of(device, transfer->endpoint)),
            },
    };
    if (control) {
        memcpy(header->submit.setup, request->setup, sizeof(request->setup));
    }
    if (sent) {
        memcpy(message + sizeof(*header), request->data, sent);
    }
    uint32_t offset = 0;
    for (uint32_t index = 0; index < request->packet_count; ++index) {
        wire_packet packet = {
            .offset = OSSwapHostToBigInt32(offset),
            .length = OSSwapHostToBigInt32(request->packet_lengths[index]),
        };
        offset += request->packet_lengths[index];
        memcpy(message + sizeof(*header) + sent + index * sizeof(packet), &packet, sizeof(packet));
    }
    send_wire(device, message, size);
    if (request->timeout) {
        limit_time(device, transfer, request->timeout);
    }
}

void usb_control(usb_device *device, uint8_t type, uint8_t request, uint16_t value, uint16_t index, const void *data,
                 uint16_t length, usb_handler handler) {
    usb_request transfer = {
        .setup = {type, request, (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)index, (uint8_t)(index >> 8),
                  (uint8_t)length, (uint8_t)(length >> 8)},
        .length = length,
        .timeout = 5000,
        .data = data,
    };
    usb_submit_request(device, &transfer, handler);
}

void usb_abort(usb_device *device, uint8_t endpoint, const void *owner) {
    for (usb_transfer *item = device->transfers; item; item = item->next) {
        if (item->endpoint == (endpoint & ~ENDPOINT_IN ? endpoint : 0) && item->owner == owner) {
            unlink_transfer(device, item);
        }
    }
}

void usb_abort_interface(usb_device *device, uint8_t interface, const void *owner) {
    for (usb_transfer *item = device->transfers; item; item = item->next) {
        if (item->owner == owner && usb_endpoint_interface(device, item->endpoint) == interface) {
            unlink_transfer(device, item);
        }
    }
}

void usb_abort_owner(usb_device *device, const void *owner) {
    for (usb_transfer *item = device->transfers; item; item = item->next) {
        if (item->owner == owner) {
            unlink_transfer(device, item);
        }
    }
}

void usb_clear_stall(usb_device *device, uint8_t endpoint, void (^handler)(int32_t status)) {
    enum : uint8_t { TO_ENDPOINT = 0x02, CLEAR_FEATURE = 0x01 };

    usb_control(device, TO_ENDPOINT, CLEAR_FEATURE, 0, endpoint, nullptr, 0, ^(usb_result result) {
        free(result.buffer);
        handler(result.status);
    });
}

// MARK: - Descriptors

const usb_descriptor *usb_next_descriptor(const uint8_t *configuration, size_t size, const usb_descriptor *previous) {
    size_t offset = previous ? (size_t)((const uint8_t *)previous - configuration) + previous->length : 0;
    if (offset + sizeof(usb_descriptor) > size) {
        return nullptr;
    }
    const usb_descriptor *next = (const usb_descriptor *)(configuration + offset);
    return next->length < sizeof(*next) || offset + next->length > size ? nullptr : next;
}

int usb_endpoint_interface(const usb_device *device, uint8_t endpoint) {
    uint8_t interface;
    if (!(endpoint & ~ENDPOINT_IN)) {
        return USB_WHOLE_DEVICE;
    }
    return find_endpoint(device, endpoint, &interface) ? interface : -1;
}

const uint8_t *usb_configuration(const usb_device *device, size_t *size) {
    size_t offset = 0;
    while (offset < device->info.configurations_size) {
        const usb_configuration_descriptor *item = (const void *)(device->configurations + offset);
        if (item->value == device->info.configuration) {
            *size = item->total_length;
            return device->configurations + offset;
        }
        offset += item->total_length;
    }
    return nullptr;
}

const char *usb_string(const usb_device *device, uint8_t index) {
    size_t offset = 0;
    while (index && offset < device->info.strings_size) {
        const char *text = (const char *)device->strings + offset + 1;
        if (device->strings[offset] == index) {
            return text;
        }
        offset += strlen(text) + 2;
    }
    return nullptr;
}

bool usb_claimed(const usb_device *device, uint8_t interface) {
    for (const claim *item = device->claims; item; item = item->next) {
        if (item->interface == interface) {
            return true;
        }
    }
    return false;
}

enum : uint8_t {
    GET_DESCRIPTOR = 6,
    SET_CONFIGURATION = 9,
};

// For the thread that attaches the device. Returns the number of received bytes, or a negative error number.
static int control(usb_device *device, uint8_t type, uint8_t request, uint16_t value, uint16_t index, void *buffer,
                   uint16_t length) {
    __block int count = 0;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_sync(device->usb->queue, ^{
        usb_control(device, type, request, value, index, buffer, length, ^(usb_result result) {
            if (result.status) {
                count = result.status == USB_NO_DEVICE ? -ENODEV : result.status == USB_TIMED_OUT ? -ETIMEDOUT : -EIO;
            } else if (type & ENDPOINT_IN) {
                memcpy(buffer, result.buffer + USB_HEADROOM, result.length);
                count = (int)result.length;
            }
            free(result.buffer);
            dispatch_semaphore_signal(done);
        });
    });
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    dispatch_release(done);
    return count;
}

static int read_configurations(usb_device *device) {
    for (uint8_t index = 0; index < device->info.descriptor[17]; ++index) {
        usb_configuration_descriptor header;
        int count = control(device, ENDPOINT_IN, GET_DESCRIPTOR, (uint16_t)(DESCRIPTOR_CONFIGURATION << 8 | index), 0,
                            &header, sizeof(header));
        if (count < (int)sizeof(header) || header.total_length < sizeof(header)) {
            return count < 0 ? -count : EPROTO;
        }
        uint32_t offset = device->info.configurations_size;
        uint8_t *all = device->configurations = realloc(device->configurations, offset + header.total_length);
        count = control(device, ENDPOINT_IN, GET_DESCRIPTOR, (uint16_t)(DESCRIPTOR_CONFIGURATION << 8 | index), 0,
                        all + offset, header.total_length);
        if (count < (int)sizeof(header)) {
            return count < 0 ? -count : EPROTO;
        }
        // Some devices send less than they promise.
        ((usb_configuration_descriptor *)(all + offset))->total_length = (uint16_t)count;
        device->info.configurations_size += (uint32_t)count;
    }
    return device->info.configurations_size ? 0 : EPROTO;
}

static void add_string(usb_device *device, uint8_t index, const uint8_t *descriptor, size_t size) {
    size = MIN(size, descriptor[0]);
    if (size < 4 || descriptor[1] != DESCRIPTOR_STRING) {
        return;
    }
    char text[512];
    size_t length = 0;
    for (size_t offset = 2; offset + 1 < size; offset += 2) {
        uint32_t character = descriptor[offset] | (uint32_t)descriptor[offset + 1] << 8;
        if (character >= 0xD800 && character < 0xDC00 && offset + 3 < size) {
            uint32_t low = descriptor[offset + 2] | (uint32_t)descriptor[offset + 3] << 8;
            if (low >= 0xDC00 && low < 0xE000) {
                character = 0x10000 + ((character - 0xD800) << 10) + (low - 0xDC00);
                offset += 2;
            }
        }
        if (!character) {
            break;
        }
        if (character >= 0xD800 && character < 0xE000) {
            character = 0xFFFD;
        }
        if (character < 0x80) {
            text[length++] = (char)character;
        } else if (character < 0x800) {
            text[length++] = (char)(0xC0 | character >> 6);
            text[length++] = (char)(0x80 | (character & 0x3F));
        } else if (character < 0x10000) {
            text[length++] = (char)(0xE0 | character >> 12);
            text[length++] = (char)(0x80 | (character >> 6 & 0x3F));
            text[length++] = (char)(0x80 | (character & 0x3F));
        } else {
            text[length++] = (char)(0xF0 | character >> 18);
            text[length++] = (char)(0x80 | (character >> 12 & 0x3F));
            text[length++] = (char)(0x80 | (character >> 6 & 0x3F));
            text[length++] = (char)(0x80 | (character & 0x3F));
        }
    }
    uint32_t end = device->info.strings_size;
    device->strings = realloc(device->strings, end + length + 2);
    device->strings[end] = index;
    memcpy(device->strings + end + 1, text, length);
    device->strings[end + 1 + length] = '\0';
    device->info.strings_size = end + (uint32_t)length + 2;
}

static void read_strings(usb_device *device) {
    bool wanted[256] = {};
    for (size_t field = 14; field < 17; ++field) {
        wanted[device->info.descriptor[field]] = true;
    }
    const usb_descriptor *item = nullptr;
    while ((item = usb_next_descriptor(device->configurations, device->info.configurations_size, item))) {
        if (item->type == DESCRIPTOR_CONFIGURATION && item->length >= sizeof(usb_configuration_descriptor)) {
            wanted[((const usb_configuration_descriptor *)item)->string] = true;
        } else if (item->type == DESCRIPTOR_INTERFACE && item->length >= sizeof(usb_interface_descriptor)) {
            wanted[((const usb_interface_descriptor *)item)->string] = true;
        }
    }
    uint8_t languages[255];
    if (control(device, ENDPOINT_IN, GET_DESCRIPTOR, DESCRIPTOR_STRING << 8, 0, languages, sizeof(languages)) < 4) {
        return;
    }
    uint16_t language = (uint16_t)(languages[2] | languages[3] << 8);
    dispatch_group_t group = dispatch_group_create();
    for (int index = 1; index < 256; ++index) {
        if (!wanted[index]) {
            continue;
        }
        dispatch_group_enter(group);
        dispatch_async(device->usb->queue, ^{
            usb_control(device, ENDPOINT_IN, GET_DESCRIPTOR, (uint16_t)(DESCRIPTOR_STRING << 8 | index), language,
                        nullptr, 255, ^(usb_result result) {
                            if (!result.status) {
                                add_string(device, (uint8_t)index, result.buffer + USB_HEADROOM, result.length);
                            }
                            free(result.buffer);
                            dispatch_group_leave(group);
                        });
        });
    }
    dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
    dispatch_release(group);
}

static int enumerate(usb_device *device) {
    int count = control(device, ENDPOINT_IN, GET_DESCRIPTOR, DESCRIPTOR_DEVICE << 8, 0, device->info.descriptor,
                        sizeof(device->info.descriptor));
    if (count < (int)sizeof(device->info.descriptor)) {
        return count < 0 ? -count : EPROTO;
    }
    int error = read_configurations(device);
    if (error) {
        return error;
    }
    read_strings(device);
    uint8_t first = ((const usb_configuration_descriptor *)device->configurations)->value;
    count = control(device, 0, SET_CONFIGURATION, first, 0, nullptr, 0);
    if (count < 0) {
        return -count;
    }
    device->info.configuration = first;
    return 0;
}

// MARK: - Attaching

// Returns one of kUSBDeviceSpeed* for a speed as USB/IP numbers them, where 4 is wireless.
static uint8_t speed_of(uint32_t speed) {
    static const uint8_t speeds[] = {1, 0, 1, 2, 2, 3, 4};
    return speed < sizeof(speeds) ? speeds[speed] : 1;
}

// macOS encodes the bus in the first byte and one port of a hub in each of the digits that follow.
static uint32_t free_location(const darwin_usb *usb) {
    for (uint32_t position = 0;; ++position) {
        uint32_t location = 0x20000000 | (position % 15 + 1) << 20 | (position / 15) << 16;
        const usb_device *device = usb->devices;
        while (device && device->info.location != location) {
            device = device->next;
        }
        if (!device) {
            return location;
        }
    }
}

int swipterm_darwin_usb_attach(darwin_container *container, int fd, uint32_t remote, uint32_t speed, void *context,
                               uint32_t *id) {
    darwin_usb *usb = container->usb;
    int enabled = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
    usb_device *device = calloc(1, sizeof(*device));
    device->usb = usb;
    // One for the reader and one for the list of devices.
    device->references = 2;
    device->fd = fd;
    device->remote = remote;
    device->context = context;
    device->info.speed = speed_of(speed);
    device->reader = dispatch_queue_create("swipterm.darwin.usb.device", DISPATCH_QUEUE_SERIAL);
    device->writer = dispatch_queue_create("swipterm.darwin.usb.device.write", DISPATCH_QUEUE_SERIAL);
    dispatch_group_enter(usb->group);
    dispatch_async(device->reader, ^{ read_device(device); });
    int error = enumerate(device);
    __block bool attached = false;
    dispatch_sync(usb->queue, ^{
        if (error || device->lost || usb->stopping) {
            return;
        }
        attached = true;
        device->attachment = ++usb->next_attachment;
        device->info.device = ++usb->next_device;
        device->info.location = free_location(usb);
        device->info.address = (uint8_t)(device->info.device % 127 + 1);
        device->info.session = mach_absolute_time();
        device->next = usb->devices;
        usb->devices = device;
        serial_ports_create(device);
        usb_announce(device);
        *id = device->attachment;
    });
    if (!attached) {
        shutdown(fd, SHUT_RDWR);
        usb_device_release(device);
        return error ?: ENODEV;
    }
    return 0;
}

int swipterm_darwin_usb_detach(darwin_container *container, uint32_t id) {
    __block int error = ENOENT;
    dispatch_sync(container->usb->queue, ^{
        for (usb_device *device = container->usb->devices; device; device = device->next) {
            if (device->attachment == id) {
                error = 0;
                lose(device);
                break;
            }
        }
    });
    return error;
}

int darwin_usb_start(darwin_container *container, char **error_message) {
    darwin_usb *usb = calloc(1, sizeof(*usb));
    usb->container = container;
    usb->queue = dispatch_queue_create("swipterm.darwin.usb", DISPATCH_QUEUE_SERIAL);
    usb->group = dispatch_group_create();
    int error = usb_clients_start(usb, error_message);
    if (error) {
        dispatch_release(usb->queue);
        dispatch_release(usb->group);
        free(usb);
        return error;
    }
    container->usb = usb;
    return 0;
}

void darwin_usb_stop(darwin_container *container) {
    darwin_usb *usb = container->usb;
    if (!usb) {
        return;
    }
    dispatch_sync(usb->queue, ^{
        usb->stopping = true;
        dispatch_source_cancel(usb->listener);
        while (usb->clients) {
            usb_client_close(usb->clients);
        }
        while (usb->devices) {
            lose(usb->devices);
        }
    });
    dispatch_group_wait(usb->group, DISPATCH_TIME_FOREVER);
}

void darwin_usb_free(darwin_container *container) {
    darwin_usb *usb = container->usb;
    if (!usb) {
        return;
    }
    dispatch_sync(usb->queue, ^{});
    dispatch_release(usb->listener);
    dispatch_release(usb->group);
    dispatch_release(usb->queue);
    free(usb);
    container->usb = nullptr;
}
