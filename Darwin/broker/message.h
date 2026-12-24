#pragma once

#include <mach/mach.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    BROKER_READ_MAX = 16384,
    BROKER_BUFFER_SIZE = BROKER_READ_MAX + 512,
};

typedef struct {
    mach_msg_id_t kind;
    int error;
    uint64_t request;
    mach_port_t local;
    mach_port_t reply;
    const void *data;
    size_t size;
    const void *tail;
    size_t tail_size;
    mach_port_t *ports;
    size_t port_count;
} broker_message;

typedef struct {
    broker_message message;
    vm_address_t mapping;
    vm_size_t mapping_size;
    _Alignas(8) uint8_t buffer[BROKER_BUFFER_SIZE];
} broker_packet;

typedef struct {
    mach_port_t port;
    mach_msg_type_name_t type;
    // Receives the reply through a send-once right when it is not null.
    mach_port_t reply_to;
    // MACH_MSG_TYPE_MOVE_SEND or MACH_MSG_TYPE_COPY_SEND
    mach_msg_type_name_t port_type;
    bool wait;
} broker_destination;

kern_return_t broker_send(broker_destination destination, const broker_message *message);
// Adds text, which may be NULL, after the data of a message.
void broker_message_add_text(broker_message *message, const char *text);
// Returns the text after `size` bytes of data, which the caller frees, or NULL without one.
char *broker_message_copy_text(const broker_message *message, size_t size);
kern_return_t broker_receive(mach_port_t port, mach_msg_option_t options, broker_packet *packet);
void broker_packet_dispose(broker_packet *packet);
