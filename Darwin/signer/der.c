#include "signer/der.h"

#include <stdlib.h>
#include <string.h>
#include <sys/param.h>

bool der_next(der_slice *input, der_element *element) {
    if (input->size < 2) {
        return false;
    }
    size_t length = input->bytes[1], header = 2;
    if ((length & 0x80) != 0) {
        size_t count = length & 0x7f;
        if (count == 0 || count > 4 || input->size - header < count) {
            return false;
        }
        length = 0;
        for (size_t i = 0; i < count; ++i) {
            length = length << 8 | input->bytes[header++];
        }
    }
    if (length > input->size - header) {
        return false;
    }
    *element = (der_element){.tag = input->bytes[0],
                             .content = {input->bytes + header, length},
                             .encoding = {input->bytes, header + length}};
    input->bytes += header + length;
    input->size -= header + length;
    return true;
}

bool der_equal(der_slice left, der_slice right) {
    return left.size == right.size && memcmp(left.bytes, right.bytes, left.size) == 0;
}

void der_append(der_buffer *buffer, const void *bytes, size_t size) {
    buffer->bytes = realloc(buffer->bytes, buffer->size + size);
    memcpy(buffer->bytes + buffer->size, bytes, size);
    buffer->size += size;
}

void der_add(der_buffer *buffer, uint8_t tag, const void *bytes, size_t size) {
    size_t start = der_begin(buffer, tag);
    der_append(buffer, bytes, size);
    der_end(buffer, start);
}

size_t der_begin(der_buffer *buffer, uint8_t tag) {
    der_append(buffer, &tag, sizeof(tag));
    return buffer->size;
}

void der_end(der_buffer *buffer, size_t start) {
    size_t length = buffer->size - start;
    uint8_t header[1 + sizeof(length)];
    size_t size = 1;
    if (length < 0x80) {
        header[0] = (uint8_t)length;
    } else {
        size_t count = 0;
        for (size_t rest = length; rest != 0; rest >>= 8) {
            ++count;
        }
        header[0] = (uint8_t)(0x80 | count);
        for (; size <= count; ++size) {
            header[size] = (uint8_t)(length >> (8 * (count - size)));
        }
    }
    der_append(buffer, header, size);
    memmove(buffer->bytes + start + size, buffer->bytes + start, length);
    memcpy(buffer->bytes + start, header, size);
}

static int compare_encodings(const void *left, const void *right) {
    const der_slice *a = left, *b = right;
    int order = memcmp(a->bytes, b->bytes, MIN(a->size, b->size));
    return order != 0 ? order : (a->size > b->size) - (a->size < b->size);
}

void der_end_set(der_buffer *buffer, size_t start) {
    size_t length = buffer->size - start, count = 0;
    uint8_t *copy = malloc(length);
    memcpy(copy, buffer->bytes + start, length);
    der_slice *encodings = nullptr;
    der_element element;
    for (der_slice rest = {copy, length}; der_next(&rest, &element);) {
        encodings = realloc(encodings, (count + 1) * sizeof(*encodings));
        encodings[count++] = element.encoding;
    }
    qsort(encodings, count, sizeof(*encodings), compare_encodings);
    uint8_t *cursor = buffer->bytes + start;
    for (size_t i = 0; i < count; ++i) {
        memcpy(cursor, encodings[i].bytes, encodings[i].size);
        cursor += encodings[i].size;
    }
    free(encodings);
    free(copy);
    der_end(buffer, start);
}
