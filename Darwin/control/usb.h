#pragma once

#include "shared/container.h"
#include "shared/usb_protocol.h"

#include <dispatch/dispatch.h>

typedef struct darwin_usb darwin_usb;
typedef struct usb_device usb_device;
typedef struct usb_transfer usb_transfer;
typedef struct usb_client usb_client;
typedef struct serial_port serial_port;

// The devices of a container and the programs that use them. Everything but what moves data happens on `queue`.
struct darwin_usb {
    darwin_container *container;
    dispatch_queue_t queue;
    dispatch_group_t group;
    dispatch_source_t listener;
    usb_device *devices;
    usb_client *clients;
    uint32_t next_device;
    uint32_t next_attachment;
    bool stopping;
};

typedef struct claim {
    struct claim *next;
    const usb_client *client;
    uint32_t owner;
    uint8_t interface;
} claim;

// A device that a USB/IP server exports, and its connection.
struct usb_device {
    usb_device *next;
    darwin_usb *usb;
    _Atomic uint32_t references;
    int fd;
    uint32_t remote;
    uint32_t attachment;
    void *context;
    dispatch_queue_t reader;
    dispatch_queue_t writer;
    uint32_t sequence;
    usb_transfer *transfers;
    bool lost;
    usb_device_info info;
    uint8_t *configurations;
    uint8_t *strings;
    uint8_t alternates[32];
    claim *claims;
    serial_port *ports;
};

struct usb_client {
    usb_client *next;
    darwin_usb *usb;
    _Atomic uint32_t references;
    int fd;
    dispatch_queue_t reader;
    dispatch_queue_t writer;
    bool closed;
    bool watching;
    // A descriptor of the terminal of a serial port that the client is about to open, or -1.
    int terminal;
};

enum : size_t { USB_HEADROOM = sizeof(usb_message) + sizeof(usb_completion) };

typedef struct {
    int32_t status;
    uint32_t length;
    uint32_t packet_count;
    // USB_HEADROOM bytes for the handler to use, the received data and the packets. The handler frees it.
    uint8_t *buffer;
} usb_result;

typedef void (^usb_handler)(usb_result result);

typedef struct {
    uint8_t endpoint;
    uint8_t setup[8];
    uint32_t length;
    uint32_t timeout;
    uint32_t packet_count;
    const uint32_t *packet_lengths;
    const uint8_t *data;
    // Whom usb_abort stops.
    const void *owner;
} usb_request;

typedef struct {
    uint8_t length;
    uint8_t type;
} __attribute__((packed)) usb_descriptor;

typedef struct {
    usb_descriptor header;
    uint16_t total_length;
    uint8_t interface_count;
    uint8_t value;
    uint8_t string;
    uint8_t attributes;
    uint8_t power;
} __attribute__((packed)) usb_configuration_descriptor;

typedef struct {
    usb_descriptor header;
    uint8_t number;
    uint8_t alternate;
    uint8_t endpoint_count;
    uint8_t class;
    uint8_t subclass;
    uint8_t protocol;
    uint8_t string;
} __attribute__((packed)) usb_interface_descriptor;

typedef struct {
    usb_descriptor header;
    uint8_t address;
    uint8_t attributes;
    uint16_t packet_size;
    uint8_t interval;
} __attribute__((packed)) usb_endpoint_descriptor;

enum : uint8_t {
    DESCRIPTOR_DEVICE = 1,
    DESCRIPTOR_CONFIGURATION = 2,
    DESCRIPTOR_STRING = 3,
    DESCRIPTOR_INTERFACE = 4,
    DESCRIPTOR_ENDPOINT = 5,
    DESCRIPTOR_CLASS_INTERFACE = 0x24,

    ENDPOINT_IN = 0x80,
    ENDPOINT_TYPE = 3,
    ENDPOINT_ISOCHRONOUS = 1,
    ENDPOINT_BULK = 2,
    ENDPOINT_INTERRUPT = 3,
};

// The values of IOKit, whose headers for USB the iOS SDK lacks.
enum : int32_t {
    USB_SUCCESS = 0,
    USB_ERROR = (int32_t)0xE00002BC,
    USB_NO_MEMORY = (int32_t)0xE00002BD,
    USB_NO_DEVICE = (int32_t)0xE00002C0,
    USB_BAD_ARGUMENT = (int32_t)0xE00002C2,
    USB_EXCLUSIVE_ACCESS = (int32_t)0xE00002C5,
    USB_UNSUPPORTED = (int32_t)0xE00002C7,
    USB_UNDERRUN = (int32_t)0xE00002E7,
    USB_OVERRUN = (int32_t)0xE00002E8,
    USB_NOT_OPEN = (int32_t)0xE00002CD,
    USB_ABORTED = (int32_t)0xE00002EB,
    USB_NOT_RESPONDING = (int32_t)0xE00002ED,
    USB_STALLED = (int32_t)0xE000404F,
    USB_TIMED_OUT = (int32_t)0xE0004051,
};

int darwin_usb_start(darwin_container *container, char **error_message);
// Detaches all devices. The backend may still report changes of terminals until darwin_usb_free.
void darwin_usb_stop(darwin_container *container);
void darwin_usb_free(darwin_container *container);

usb_device *usb_device_retain(usb_device *device);
void usb_device_release(usb_device *device);
usb_device *usb_find(darwin_usb *usb, uint32_t device);

void usb_submit_request(usb_device *device, const usb_request *request, usb_handler handler);
// Sends or, with ENDPOINT_IN in `type`, receives up to `length` bytes over the default pipe.
void usb_control(usb_device *device, uint8_t type, uint8_t request, uint16_t value, uint16_t index, const void *data,
                 uint16_t length, usb_handler handler);
// Stops the transfers of `owner`, or of all without one, on `endpoint`.
void usb_abort(usb_device *device, uint8_t endpoint, const void *owner);
void usb_abort_interface(usb_device *device, uint8_t interface, const void *owner);
void usb_abort_owner(usb_device *device, const void *owner);
void usb_clear_stall(usb_device *device, uint8_t endpoint, void (^handler)(int32_t status));

const uint8_t *usb_configuration(const usb_device *device, size_t *size);
// Returns the descriptor after `previous`, or the first one.
const usb_descriptor *usb_next_descriptor(const uint8_t *configuration, size_t size, const usb_descriptor *previous);
// Returns the interface that currently has the endpoint, USB_WHOLE_DEVICE for the default pipe, or -1.
int usb_endpoint_interface(const usb_device *device, uint8_t endpoint);
// Returns the text of a string descriptor, or NULL.
const char *usb_string(const usb_device *device, uint8_t index);
bool usb_claimed(const usb_device *device, uint8_t interface);

usb_client *usb_client_retain(usb_client *client);
void usb_client_release(usb_client *client);
// Takes ownership of `buffer`, which holds a complete message.
void usb_client_send(usb_client *client, uint8_t *buffer, size_t size);
void usb_client_reply(usb_client *client, const usb_message *request, const void *reply, size_t size);

int usb_clients_start(darwin_usb *usb, char **error_message);
void usb_client_close(usb_client *client);
void usb_announce(usb_device *device);
void usb_announce_detached(darwin_usb *usb, uint32_t device);

// Sends or receives all bytes.
bool usb_transfer_bytes(int fd, void *data, size_t size, bool sending);
