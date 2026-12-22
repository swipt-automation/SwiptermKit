#pragma once

#include "runner/loader/image.h"

typedef struct {
    const struct load_command *command;
    const struct load_command *next;
    uint32_t remaining;
} darwin_commands;

static inline darwin_commands darwin_image_commands(const struct mach_header_64 *header) {
    return (darwin_commands){.next = (const void *)(header + 1), .remaining = header->ncmds};
}

static inline bool darwin_next_command(darwin_commands *commands) {
    if (commands->remaining == 0) {
        return false;
    }
    --commands->remaining;
    commands->command = commands->next;
    commands->next = (const void *)((const char *)commands->next + commands->next->cmdsize);
    return true;
}

const char *darwin_install_name(const struct mach_header_64 *header);

uint64_t darwin_read_uleb(const uint8_t **cursor, const uint8_t *end);
int64_t darwin_read_sleb(const uint8_t **cursor, const uint8_t *end);

int darwin_check_executable(int fd, void *page, size_t length, size_t file_size);
int darwin_image_read(darwin_image *image, int fd);
bool darwin_image_parse(darwin_image *image, char **error_message);
int darwin_image_map(darwin_image *image, int fd);
