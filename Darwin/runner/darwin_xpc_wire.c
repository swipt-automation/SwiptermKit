#include "darwin_xpc_wire.h"

#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/task_special_ports.h>
#include <mach/vm_map.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern const struct _xpc_type_s _xpc_type_mach_send;
extern const struct _xpc_type_s _xpc_type_mach_recv;
extern const struct _xpc_type_s _xpc_type_mach_send_once;

extern size_t xpc_shmem_get_length(xpc_object_t xshmem);
extern mach_port_t _xpc_shmem_get_mach_port(xpc_object_t xshmem);
extern xpc_object_t xpc_shmem_create_readonly(const void *region, size_t length);

extern mach_port_t xpc_mach_send_get_right(xpc_object_t xsend);
extern xpc_object_t xpc_mach_send_create_with_disposition(mach_port_t right, unsigned int disposition);

extern mach_port_t xpc_mach_recv_extract_right(xpc_object_t xrecv);
extern xpc_object_t xpc_mach_recv_create(mach_port_t recv);

extern mach_port_t xpc_mach_send_once_extract_right(xpc_object_t xsend_once);
extern xpc_object_t xpc_mach_send_once_create(mach_port_t send_once);

extern void *xpc_make_serialization(xpc_object_t object, size_t *length);
extern xpc_object_t xpc_create_from_serialization(const void *bytes, size_t length);

typedef enum : uint8_t {
    VALUE_NULL,
    VALUE_FALSE,
    VALUE_TRUE,
    VALUE_SIGNED,
    VALUE_UNSIGNED,
    VALUE_DOUBLE,
    VALUE_DATE,
    VALUE_STRING,
    VALUE_DATA,
    VALUE_UUID,
    VALUE_FD,
    VALUE_ENDPOINT,
    VALUE_SHMEM,
    VALUE_MACH_SEND,
    VALUE_MACH_RECV,
    VALUE_MACH_SEND_ONCE,
    VALUE_RICH_ERROR,
    VALUE_ARRAY,
    VALUE_DICTIONARY,
} value_kind;

static xpc_type_t rich_error_type(void) {
    static xpc_type_t cached;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        cached = dlsym(RTLD_DEFAULT, "_xpc_type_rich_error");
    });
    return cached;
}

static mach_port_t relay_port(void) {
    static pid_t cached_pid;
    static mach_port_t cached = MACH_PORT_NULL;
    pid_t pid = getpid();
    pthread_mutex_lock(&darwin_locks.xpc);
    if (cached_pid != pid) {
        cached = MACH_PORT_NULL;
        task_get_special_port(mach_task_self(), TASK_DEBUG_CONTROL_PORT, &cached);
        cached_pid = pid;
    }
    mach_port_t port = cached;
    pthread_mutex_unlock(&darwin_locks.xpc);
    return port;
}

static bool relay_put(darwin_xpc_wire *wire, mach_port_t port, mach_msg_type_name_t disposition, bool allow_dead,
                      uint64_t *token_out) {
    if (port == MACH_PORT_NULL) {
        *token_out = 0;
        return true;
    }
    if (port == MACH_PORT_DEAD) {
        if (!allow_dead) {
            return false;
        }
        *token_out = 1;
        return true;
    }
    mach_port_t relay = relay_port();
    if (!MACH_PORT_VALID(relay)) {
        return false;
    }
    uint64_t token;
    do {
        arc4random_buf(&token, sizeof(token));
    } while (token < 2);
    mach_port_t reply = MACH_PORT_NULL;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply) != KERN_SUCCESS) {
        return false;
    }
    port_relay_complex request = {
        .header = {
            .msgh_bits = MACH_MSGH_BITS_COMPLEX |
                         MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
            .msgh_size = sizeof(request),
            .msgh_remote_port = relay,
            .msgh_local_port = reply,
            .msgh_id = PORT_RELAY_PUT,
        },
        .body = {.msgh_descriptor_count = 1},
        .port = {.name = port, .disposition = disposition, .type = MACH_MSG_PORT_DESCRIPTOR},
        .token = token,
    };
    port_relay_buffer response = {};
    kern_return_t kr = mach_msg(&request.header, MACH_SEND_MSG | MACH_RCV_MSG, sizeof(request), sizeof(response),
                                reply, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
    if (kr == MACH_SEND_INVALID_RIGHT && allow_dead) {
        *token_out = 1;
        return true;
    }
    if (kr != KERN_SUCCESS) {
        return false;
    }
    if (response.header.msgh_id != PORT_RELAY_PUT) {
        mach_msg_destroy(&response.header);
        return false;
    }
    uint64_t *ports = realloc(wire->ports, (wire->port_count + 1) * sizeof(*ports));
    if (!ports) {
        port_relay_simple drop = {
            .header = {
                .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
                .msgh_size = sizeof(drop),
                .msgh_remote_port = relay,
                .msgh_id = PORT_RELAY_DROP,
            },
            .token = token,
        };
        mach_msg(&drop.header, MACH_SEND_MSG, sizeof(drop), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
        return false;
    }
    wire->ports = ports;
    wire->ports[wire->port_count++] = token;
    *token_out = token;
    return true;
}

static bool relay_get(uint64_t token, mach_port_t *port_out) {
    if (token == 0) {
        *port_out = MACH_PORT_NULL;
        return true;
    }
    if (token == 1) {
        *port_out = MACH_PORT_DEAD;
        return true;
    }
    mach_port_t relay = relay_port();
    if (!MACH_PORT_VALID(relay)) {
        return false;
    }
    mach_port_t reply = MACH_PORT_NULL;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply) != KERN_SUCCESS) {
        return false;
    }
    port_relay_simple request = {
        .header = {
            .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
            .msgh_size = sizeof(request),
            .msgh_remote_port = relay,
            .msgh_local_port = reply,
            .msgh_id = PORT_RELAY_GET,
        },
        .token = token,
    };
    port_relay_buffer response = {};
    kern_return_t kr = mach_msg(&request.header, MACH_SEND_MSG | MACH_RCV_MSG, sizeof(request), sizeof(response),
                                reply, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
    if (kr != KERN_SUCCESS) {
        return false;
    }
    if (response.header.msgh_id == PORT_RELAY_GET && (response.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) != 0 &&
        response.header.msgh_size == sizeof(port_relay_complex) &&
        response.in_complex.complex.body.msgh_descriptor_count == 1 &&
        response.in_complex.complex.port.type == MACH_MSG_PORT_DESCRIPTOR) {
        *port_out = response.in_complex.complex.port.name;
        return true;
    }
    if (response.header.msgh_id == PORT_RELAY_GET && (response.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) == 0 &&
        response.header.msgh_size == sizeof(port_relay_simple) && response.in_simple.simple.token == 1) {
        *port_out = MACH_PORT_DEAD;
        return true;
    }
    mach_msg_destroy(&response.header);
    return false;
}

void darwin_xpc_wire_dispose(darwin_xpc_wire *wire, bool drop_ports) {
    if (drop_ports && wire->port_count > 0) {
        mach_port_t relay = relay_port();
        if (MACH_PORT_VALID(relay)) {
            for (size_t index = 0; index < wire->port_count; ++index) {
                port_relay_simple drop = {
                    .header = {
                        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
                        .msgh_size = sizeof(drop),
                        .msgh_remote_port = relay,
                        .msgh_id = PORT_RELAY_DROP,
                    },
                    .token = wire->ports[index],
                };
                mach_msg(&drop.header, MACH_SEND_MSG, sizeof(drop), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
            }
        }
    }
    free(wire->ports);
    ipc_dispose(&wire->packet);
    *wire = (darwin_xpc_wire){};
}

static void tag(ipc_packet *packet, value_kind kind) {
    ipc_append(packet, &kind, sizeof(kind));
}

bool darwin_xpc_encode(darwin_xpc_wire *wire, xpc_object_t value, bool *invalid) {
    ipc_packet *packet = &wire->packet;
    xpc_type_t type = xpc_get_type(value);
    if (type == XPC_TYPE_NULL) {
        tag(packet, VALUE_NULL);
    } else if (type == XPC_TYPE_BOOL) {
        tag(packet, xpc_bool_get_value(value) ? VALUE_TRUE : VALUE_FALSE);
    } else if (type == XPC_TYPE_INT64) {
        int64_t number = xpc_int64_get_value(value);
        tag(packet, VALUE_SIGNED);
        ipc_append(packet, &number, sizeof(number));
    } else if (type == XPC_TYPE_UINT64) {
        uint64_t number = xpc_uint64_get_value(value);
        tag(packet, VALUE_UNSIGNED);
        ipc_append(packet, &number, sizeof(number));
    } else if (type == XPC_TYPE_DOUBLE) {
        double number = xpc_double_get_value(value);
        tag(packet, VALUE_DOUBLE);
        ipc_append(packet, &number, sizeof(number));
    } else if (type == XPC_TYPE_DATE) {
        int64_t date = xpc_date_get_value(value);
        tag(packet, VALUE_DATE);
        ipc_append(packet, &date, sizeof(date));
    } else if (type == XPC_TYPE_STRING) {
        tag(packet, VALUE_STRING);
        ipc_add_string(packet, xpc_string_get_string_ptr(value));
    } else if (type == XPC_TYPE_DATA) {
        size_t length = xpc_data_get_length(value);
        tag(packet, VALUE_DATA);
        ipc_append(packet, &length, sizeof(length));
        ipc_append(packet, xpc_data_get_bytes_ptr(value), length);
    } else if (type == XPC_TYPE_UUID) {
        tag(packet, VALUE_UUID);
        ipc_append(packet, xpc_uuid_get_bytes(value), sizeof(uuid_t));
    } else if (type == XPC_TYPE_FD) {
        int fd = xpc_fd_dup(value);
        if (fd < 0 || (fd = darwin_fd_private(fd)) < 0) {
            return false;
        }
        tag(packet, VALUE_FD);
        ipc_add_fd(packet, fd);
    } else if (type == XPC_TYPE_ENDPOINT || type == XPC_TYPE_CONNECTION) {
        char *path = darwin_xpc_endpoint_path(value);
        if (!path) {
            if (type == XPC_TYPE_CONNECTION) {
                *invalid = true;
            }
            return false;
        }
        tag(packet, VALUE_ENDPOINT);
        ipc_add_string(packet, path);
        free(path);
    } else if (type == XPC_TYPE_SHMEM) {
        size_t length = xpc_shmem_get_length(value);
        mach_port_t port = _xpc_shmem_get_mach_port(value);
        uint64_t token;
        if (!MACH_PORT_VALID(port) || !length || !relay_put(wire, port, MACH_MSG_TYPE_COPY_SEND, false, &token)) {
            return false;
        }
        tag(packet, VALUE_SHMEM);
        ipc_append(packet, &token, sizeof(token));
        ipc_append(packet, &length, sizeof(length));
    } else if (type == &_xpc_type_mach_send) {
        uint64_t token;
        if (!relay_put(wire, xpc_mach_send_get_right(value), MACH_MSG_TYPE_COPY_SEND, true, &token)) {
            return false;
        }
        tag(packet, VALUE_MACH_SEND);
        ipc_append(packet, &token, sizeof(token));
    } else if (type == &_xpc_type_mach_recv) {
        mach_port_t port = xpc_mach_recv_extract_right(value);
        uint64_t token;
        if (!relay_put(wire, port, MACH_MSG_TYPE_MOVE_RECEIVE, true, &token)) {
            if (MACH_PORT_VALID(port)) {
                mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
            }
            return false;
        }
        tag(packet, VALUE_MACH_RECV);
        ipc_append(packet, &token, sizeof(token));
    } else if (type == &_xpc_type_mach_send_once) {
        mach_port_t port = xpc_mach_send_once_extract_right(value);
        uint64_t token;
        if (!relay_put(wire, port, MACH_MSG_TYPE_MOVE_SEND_ONCE, true, &token)) {
            if (MACH_PORT_VALID(port)) {
                mach_port_deallocate(mach_task_self(), port);
            }
            return false;
        }
        tag(packet, VALUE_MACH_SEND_ONCE);
        ipc_append(packet, &token, sizeof(token));
    } else if (rich_error_type() != nullptr && type == rich_error_type()) {
        size_t length = 0;
        void *bytes = xpc_make_serialization(value, &length);
        if (!bytes) {
            return false;
        }
        tag(packet, VALUE_RICH_ERROR);
        ipc_append(packet, &length, sizeof(length));
        ipc_append(packet, bytes, length);
        free(bytes);
    } else if (type == XPC_TYPE_ARRAY) {
        size_t count = xpc_array_get_count(value);
        tag(packet, VALUE_ARRAY);
        ipc_append(packet, &count, sizeof(count));
        return xpc_array_apply(value, ^bool(size_t index, xpc_object_t element) {
            (void)index;
            return darwin_xpc_encode(wire, element, invalid);
        });
    } else if (type == XPC_TYPE_DICTIONARY) {
        size_t count = xpc_dictionary_get_count(value);
        tag(packet, VALUE_DICTIONARY);
        ipc_append(packet, &count, sizeof(count));
        return xpc_dictionary_apply(value, ^bool(const char *key, xpc_object_t element) {
            ipc_add_string(packet, key);
            return darwin_xpc_encode(wire, element, invalid);
        });
    } else {
        *invalid = true;
        return false;
    }
    return !packet->failed;
}

static xpc_object_t decode_shmem(uint64_t token, size_t length) {
    mach_port_t port;
    if (token < 2 || !length || !relay_get(token, &port)) {
        return nullptr;
    }
    if (!MACH_PORT_VALID(port)) {
        return nullptr;
    }
    vm_address_t address = 0;
    xpc_object_t shmem = nullptr;
    if (vm_map(mach_task_self(), &address, length, 0, VM_FLAGS_ANYWHERE, port, 0, FALSE,
               VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE) == KERN_SUCCESS) {
        shmem = xpc_shmem_create((void *)address, length);
        vm_deallocate(mach_task_self(), address, length);
    } else if (vm_map(mach_task_self(), &address, length, 0, VM_FLAGS_ANYWHERE, port, 0, FALSE, VM_PROT_READ,
                      VM_PROT_READ, VM_INHERIT_NONE) == KERN_SUCCESS) {
        shmem = xpc_shmem_create_readonly((const void *)address, length);
        vm_deallocate(mach_task_self(), address, length);
    }
    mach_port_deallocate(mach_task_self(), port);
    return shmem;
}

static xpc_object_t decode_value(ipc_packet *packet, size_t *fd_index) {
    const value_kind *kind = ipc_take(packet, sizeof(*kind));
    if (!kind) {
        return nullptr;
    }
    switch (*kind) {
    case VALUE_NULL:
        return xpc_null_create();
    case VALUE_FALSE:
    case VALUE_TRUE:
        return xpc_bool_create(*kind == VALUE_TRUE);
    case VALUE_STRING: {
        const char *string = ipc_string(packet);
        return string ? xpc_string_create(string) : nullptr;
    }
    case VALUE_UUID: {
        const void *uuid = ipc_take(packet, sizeof(uuid_t));
        return uuid ? xpc_uuid_create(uuid) : nullptr;
    }
    case VALUE_FD:
        return *fd_index < packet->count ? xpc_fd_create(packet->fds[(*fd_index)++]) : nullptr;
    case VALUE_ENDPOINT: {
        const char *path = ipc_string(packet);
        return path ? darwin_xpc_endpoint(path) : nullptr;
    }
    default:
        break;
    }
    union {
        uint64_t u;
        int64_t i;
        double d;
        size_t count;
    } value;
    const void *bytes = ipc_take(packet, sizeof(value));
    if (!bytes) {
        return nullptr;
    }
    memcpy(&value, bytes, sizeof(value));
    switch (*kind) {
    case VALUE_SIGNED:
        return xpc_int64_create(value.i);
    case VALUE_UNSIGNED:
        return xpc_uint64_create(value.u);
    case VALUE_DOUBLE:
        return xpc_double_create(value.d);
    case VALUE_DATE:
        return xpc_date_create(value.i);
    case VALUE_DATA: {
        const void *data = ipc_take(packet, value.count);
        return data ? xpc_data_create(data, value.count) : nullptr;
    }
    case VALUE_SHMEM: {
        size_t length;
        const void *raw = ipc_take(packet, sizeof(length));
        if (!raw) {
            return nullptr;
        }
        memcpy(&length, raw, sizeof(length));
        return decode_shmem(value.u, length);
    }
    case VALUE_MACH_SEND: {
        mach_port_t port;
        return relay_get(value.u, &port) ? xpc_mach_send_create_with_disposition(port, MACH_MSG_TYPE_MOVE_SEND)
                                         : nullptr;
    }
    case VALUE_MACH_RECV: {
        mach_port_t port;
        return relay_get(value.u, &port) ? xpc_mach_recv_create(port) : nullptr;
    }
    case VALUE_MACH_SEND_ONCE: {
        mach_port_t port;
        return relay_get(value.u, &port) ? xpc_mach_send_once_create(port) : nullptr;
    }
    case VALUE_RICH_ERROR: {
        const void *data = ipc_take(packet, value.count);
        return data ? xpc_create_from_serialization(data, value.count) : nullptr;
    }
    case VALUE_ARRAY:
    case VALUE_DICTIONARY: {
        bool dictionary = *kind == VALUE_DICTIONARY;
        xpc_object_t result = dictionary ? xpc_dictionary_create(nullptr, nullptr, 0) : xpc_array_create(nullptr, 0);
        for (size_t index = 0; index < value.count; ++index) {
            const char *key = dictionary ? ipc_string(packet) : nullptr;
            xpc_object_t element = packet->failed ? nullptr : decode_value(packet, fd_index);
            if (!element) {
                xpc_release(result);
                return nullptr;
            }
            if (dictionary) {
                xpc_dictionary_set_value(result, key, element);
            } else {
                xpc_array_append_value(result, element);
            }
            xpc_release(element);
        }
        return result;
    }
    default:
        return nullptr;
    }
}

xpc_object_t darwin_xpc_decode(ipc_packet *packet) {
    size_t index = 0;
    xpc_object_t value = decode_value(packet, &index);
    if (!value) {
        return nullptr;
    }
    if (packet->offset != packet->header.size || index != packet->count || xpc_get_type(value) != XPC_TYPE_DICTIONARY) {
        xpc_release(value);
        return nullptr;
    }
    return value;
}
