#pragma once

#include "shared/common.h"

enum : uint8_t {
    DER_INTEGER = 0x02,
    DER_OCTET_STRING = 0x04,
    DER_NULL = 0x05,
    DER_OID = 0x06,
    DER_UTC_TIME = 0x17,
    DER_SEQUENCE = 0x30,
    DER_SET = 0x31,
    DER_CONTEXT_0 = 0xa0,
};

typedef struct {
    const uint8_t *bytes;
    size_t size;
} der_slice;

typedef struct {
    uint8_t tag;
    der_slice content;
    der_slice encoding;
} der_element;

typedef struct {
    uint8_t *bytes;
    size_t size;
} der_buffer;

bool der_next(der_slice *input, der_element *element);
bool der_equal(der_slice left, der_slice right);

void der_append(der_buffer *buffer, const void *bytes, size_t size);
void der_add(der_buffer *buffer, uint8_t tag, const void *bytes, size_t size);
size_t der_begin(der_buffer *buffer, uint8_t tag);
void der_end(der_buffer *buffer, size_t start);
void der_end_set(der_buffer *buffer, size_t start);
