#pragma once

#include "control/backend.h"
#include "control/usb.h"

typedef struct serial_driver serial_driver;

struct serial_port {
    serial_port *next;
    usb_device *device;
    const serial_driver *driver;
    uint32_t references;
    // The port of a chip that has several, from 0.
    uint8_t index;
    // The interface that receives requests, and the one with the endpoints for the data.
    uint8_t control;
    uint8_t data;
    // The addresses of the endpoints. `notification` is 0 without one.
    uint8_t input;
    uint8_t output;
    uint8_t notification;
    uint16_t input_size;
    uint16_t notification_size;
    // What identifies the kind of the chip to its driver.
    uint32_t type;

    darwin_terminal terminal;
    dispatch_source_t reader;
    dispatch_source_t writer;
    dispatch_group_t sources;
    bool reading;
    bool writing;
    char name[96];
    size_t base_length;

    bool removed;
    bool open;
    bool closing;
    uint32_t session;
    struct termios attributes;
    // TIOCM_* bits: what the port sends, and what it receives.
    int lines;
    int status;
    dispatch_group_t requests;
    dispatch_group_t outputs;
    dispatch_group_t inputs;
    dispatch_group_t closed;
    uint32_t output_count;
    uint32_t input_count;
    // What the transfers have not taken yet, and what the terminal had no room for.
    uint8_t *outgoing;
    size_t outgoing_size;
    size_t outgoing_capacity;
    uint8_t *incoming;
    size_t incoming_size;
    // The start of a notification that takes several packets.
    uint8_t notice[16];
    size_t notice_size;
};

struct serial_driver {
    // What the names of the devices start with.
    const char *base;
    // The number of bytes that precede the data of each packet, which `received` gets instead.
    size_t header_size;
    // All of them send requests with serial_request and serial_query. `start` may leave out what `configure` and
    // `set_lines` do, which follow.
    void (*start)(serial_port *port);
    void (*stop)(serial_port *port);
    void (*configure)(serial_port *port);
    void (*set_lines)(serial_port *port);
    void (*set_break)(serial_port *port, bool enabled);
    void (*flush)(serial_port *port, bool input, bool output);
    // Updates `status`. NULL when the device reports changes.
    void (*read_status)(serial_port *port);
    void (*received)(serial_port *port, const uint8_t *header);
    void (*notified)(serial_port *port, const uint8_t *data, size_t size);
};

typedef struct {
    const serial_driver *driver;
    uint8_t control;
    uint8_t data;
    uint32_t type;
} serial_match;

// Finds the serial port whose interface for requests is `interface`.
bool serial_driver_find(const usb_device *device, const usb_interface_descriptor *interface, serial_match *match);

void serial_request(serial_port *port, uint8_t type, uint8_t request, uint16_t value, uint16_t index, const void *data,
                    uint16_t size);
// `handler` gets what the device sent, or 0 bytes after an error.
void serial_query(serial_port *port, uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t size,
                  void (^handler)(const uint8_t *data, size_t size));

// Creates the serial ports of the current configuration.
void serial_ports_create(usb_device *device);
void serial_ports_destroy(usb_device *device);
// Returns the number of ports and writes a usb_serial_info for each unless `out` is NULL.
size_t serial_ports_describe(const usb_device *device, uint8_t *out);
// Tells whether a program has the serial port of the interface open.
bool serial_uses(const usb_device *device, uint8_t interface);

void serial_open(usb_client *client, const usb_message *request, uint32_t terminal);
void serial_control(usb_client *client, const usb_message *request, const usb_serial_control *control);

// Has to be called when there is output, room for input or no process left that uses a terminal of the backend. Returns
// false when the terminal is not the one of a serial port.
bool serial_terminal_changed(darwin_container *container, uint32_t terminal);
