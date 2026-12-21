#include "darwin_xpc_wire.h"

#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

static void tag(ipc_packet *packet, value_kind kind) {
    ipc_append(packet, &kind, sizeof(kind));
}

bool darwin_xpc_encode(ipc_packet *packet, xpc_object_t value, xpc_type_t *unsupported) {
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
                *unsupported = type;
            }
            return false;
        }
        tag(packet, VALUE_ENDPOINT);
        ipc_add_string(packet, path);
        free(path);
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
            return darwin_xpc_encode(packet, element, unsupported);
        });
    } else if (type == XPC_TYPE_DICTIONARY) {
        size_t count = xpc_dictionary_get_count(value);
        tag(packet, VALUE_DICTIONARY);
        ipc_append(packet, &count, sizeof(count));
        return xpc_dictionary_apply(value, ^bool(const char *key, xpc_object_t element) {
            ipc_add_string(packet, key);
            return darwin_xpc_encode(packet, element, unsupported);
        });
    } else {
        *unsupported = type;
        return false;
    }
    return !packet->failed;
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
