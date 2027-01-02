#include "broker/message.h"

#include "shared/allocation.h"
#include "shared/gate.h"

#include <string.h>

typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t ports[];
} wire_message;

typedef struct {
    uint64_t request;
    int32_t error;
    uint32_t size;
} wire_payload;

static size_t payload_offset(size_t port_count) {
    size_t end = sizeof(wire_message) + port_count * sizeof(mach_msg_port_descriptor_t);
    return (end + 7) & ~(size_t)7;
}

kern_return_t broker_send(broker_destination destination, const broker_message *message) {
    size_t offset = payload_offset(message->port_count);
    size_t payload = message->size + message->tail_size;
    size_t size = (offset + sizeof(wire_payload) + payload + 3) & ~(size_t)3;
    if (size > UINT32_MAX) {
        return KERN_NO_SPACE;
    }
    _Alignas(8) uint8_t buffer[BROKER_BUFFER_SIZE];
    vm_address_t mapping = 0;
    wire_message *wire = (wire_message *)buffer;
    if (size > sizeof(buffer)) {
        kern_return_t result = vm_allocate(mach_task_self(), &mapping, size, VM_FLAGS_ANYWHERE);
        if (result != KERN_SUCCESS) {
            return result;
        }
        wire = (wire_message *)mapping;
    } else {
        memset(buffer, 0, offset);
        memset(buffer + size - 4, 0, 4);
    }
    wire->header = (mach_msg_header_t){
        .msgh_bits = MACH_MSGH_BITS_COMPLEX |
                     MACH_MSGH_BITS(destination.type, destination.reply_to ? MACH_MSG_TYPE_MAKE_SEND_ONCE : 0),
        .msgh_size = (mach_msg_size_t)size,
        .msgh_remote_port = destination.port,
        .msgh_local_port = destination.reply_to,
        .msgh_id = message->kind,
    };
    wire->body.msgh_descriptor_count = (mach_msg_size_t)message->port_count;
    for (size_t index = 0; index < message->port_count; ++index) {
        wire->ports[index] = (mach_msg_port_descriptor_t){
            .name = message->ports[index],
            .disposition = destination.port_type,
            .type = MACH_MSG_PORT_DESCRIPTOR,
        };
    }
    wire_payload *head = (wire_payload *)((uint8_t *)wire + offset);
    *head = (wire_payload){.request = message->request, .error = message->error, .size = (uint32_t)payload};
    uint8_t *data = (uint8_t *)(head + 1);
    if (message->size) {
        memcpy(data, message->data, message->size);
    }
    if (message->tail_size) {
        memcpy(data + message->size, message->tail, message->tail_size);
    }
    kern_return_t result = mach_msg(&wire->header, MACH_SEND_MSG | (destination.wait ? 0 : MACH_SEND_TIMEOUT),
                                    wire->header.msgh_size, 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    if (result != MACH_MSG_SUCCESS) {
        mach_msg_destroy(&wire->header);
    }
    if (mapping) {
        vm_deallocate(mach_task_self(), mapping, size);
    }
    return result;
}

// Since iOS 16, and in no header of the SDK (xnu-12377.1.9, osfmk/mach/message.h).
extern mach_msg_return_t mach_msg2_trap(void *data, uint64_t options, uint64_t bits_and_send_size,
                                        uint64_t remote_and_local_port, uint64_t voucher_and_id,
                                        uint64_t descriptor_count_and_receive_name, uint64_t receive_size_and_priority,
                                        uint64_t timeout) __attribute__((weak_import));

static kern_return_t receive_interruptibly(mach_port_t port, mach_msg_option_t options, wire_message *wire,
                                           size_t capacity) {
    // The numbers of mach_msg_trap and mach_msg2_trap (xnu-12377.1.9, osfmk/mach/syscall_sw.h). The kernel of iOS has
    // the first no more (IPC_HAS_LEGACY_MACH_MSG_TRAP in osfmk/ipc/ipc_policy.h). The second takes the port in the high
    // half of an argument and the capacity in the low half of the next (mach_msg2 in osfmk/mach/message.h).
    enum { MESSAGE_TRAP = -31, MESSAGE2_TRAP = -47 };

    const darwin_gate *gate = darwin_gate_current();
    kern_return_t result;
    do {
        if (mach_msg2_trap) {
            result = (kern_return_t)gate_wait((uintptr_t)wire, (uintptr_t)options, 0, 0, 0, (uint64_t)port << 32,
                                              capacity, MACH_MSG_TIMEOUT_NONE, MESSAGE2_TRAP);
        } else {
            result = (kern_return_t)gate_wait((uintptr_t)wire, (uintptr_t)options, 0, capacity, port,
                                              MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL, 0, MESSAGE_TRAP);
        }
    } while (result == MACH_RCV_INTERRUPTED && gate && !gate_was_interrupted(gate));
    return result == KERN_ABORTED ? MACH_RCV_INTERRUPTED : result;
}

kern_return_t broker_receive(mach_port_t port, mach_msg_option_t options, broker_packet *packet) {
    packet->message = (broker_message){};
    packet->mapping = 0;
    wire_message *wire = (wire_message *)packet->buffer;
    size_t capacity = sizeof(packet->buffer);
    kern_return_t result;
    for (;;) {
        result = options & MACH_RCV_INTERRUPT
                     ? receive_interruptibly(port, MACH_RCV_MSG | MACH_RCV_LARGE | options, wire, capacity)
                     : mach_msg(&wire->header, MACH_RCV_MSG | MACH_RCV_LARGE | options, 0, (mach_msg_size_t)capacity,
                                port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
        if (result != MACH_RCV_TOO_LARGE) {
            break;
        }
        size_t required = wire->header.msgh_size + sizeof(mach_msg_max_trailer_t);
        broker_packet_dispose(packet);
        result = vm_allocate(mach_task_self(), &packet->mapping, required, VM_FLAGS_ANYWHERE);
        if (result != KERN_SUCCESS) {
            packet->mapping = 0;
            return result;
        }
        packet->mapping_size = capacity = required;
        wire = (wire_message *)packet->mapping;
    }
    if (result != MACH_MSG_SUCCESS) {
        broker_packet_dispose(packet);
        return result;
    }
    broker_message *message = &packet->message;
    message->kind = wire->header.msgh_id;
    message->local = wire->header.msgh_local_port;
    if (message->kind == MACH_NOTIFY_DEAD_NAME) {
        message->reply = ((mach_dead_name_notification_t *)wire)->not_port;
        return MACH_MSG_SUCCESS;
    }
    if (!(wire->header.msgh_bits & MACH_MSGH_BITS_COMPLEX)) {
        return MACH_MSG_SUCCESS;
    }
    message->reply = wire->header.msgh_remote_port;
    message->port_count = wire->body.msgh_descriptor_count;
    const wire_payload *head = (const wire_payload *)((uint8_t *)wire + payload_offset(message->port_count));
    message->request = head->request;
    message->error = head->error;
    message->data = head + 1;
    message->size = head->size;
    message->ports = (mach_port_t *)wire->ports;
    for (size_t index = 0; index < message->port_count; ++index) {
        mach_port_t name = wire->ports[index].name;
        message->ports[index] = name;
    }
    return MACH_MSG_SUCCESS;
}
DARWIN_ENTRY(broker_receive)

void broker_message_add_text(broker_message *message, const char *text) {
    message->tail = text;
    message->tail_size = text ? strlen(text) : 0;
}

char *broker_message_copy_text(const broker_message *message, size_t size) {
    return message->size > size ? process_strndup((const char *)message->data + size, message->size - size) : nullptr;
}

void broker_packet_dispose(broker_packet *packet) {
    if (packet->mapping) {
        vm_deallocate(mach_task_self(), packet->mapping, packet->mapping_size);
        packet->mapping = 0;
    }
}
DARWIN_ENTRY(broker_packet_dispose)
