#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// What the files that the process creates get, and who created them. Without flags it is not quarantined.
void darwin_quarantine_set(uint32_t flags, const char *identifier);
uint32_t darwin_quarantine_flags(void);
void darwin_quarantine_identifier(char *identifier, size_t size);

enum : size_t { DARWIN_QUARANTINE_IDENTIFIER_SIZE = 256 };

// Writes the text that describes a quarantine.
typedef struct {
    char *buffer;
    size_t capacity;
    // Without the end of the string, and also of what did not fit.
    size_t length;
} darwin_label_writer;

static inline void darwin_label_add(darwin_label_writer *writer, char character) {
    if (writer->length + 1 < writer->capacity) {
        writer->buffer[writer->length] = character;
        writer->buffer[writer->length + 1] = '\0';
    }
    ++writer->length;
}

static inline void darwin_label_add_string(darwin_label_writer *writer, const char *string) {
    while (*string != '\0') {
        darwin_label_add(writer, *string++);
    }
}

static inline void darwin_label_encode(darwin_label_writer *writer, const void *data, size_t size) {
    const uint8_t *bytes = data;
    for (size_t i = 0; i < size; ++i) {
        if (bytes[i] > ' ' && bytes[i] < 0x7f && strchr("/,:;{}[]$\"\\", bytes[i]) == nullptr) {
            darwin_label_add(writer, (char)bytes[i]);
        } else {
            char escaped[8];
            snprintf(escaped, sizeof(escaped), "\\x%02x", bytes[i]);
            darwin_label_add_string(writer, escaped);
        }
    }
}
