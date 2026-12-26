#pragma once

#include "runner/loader/image.h"
#include "shared/jit_traits.h"
#ifdef DARWIN_WORKER
#include "worker/arena.h"
#endif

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
uint32_t darwin_library_version(const struct mach_header_64 *header);

uint64_t darwin_read_uleb(const uint8_t **cursor, const uint8_t *end);
int64_t darwin_read_sleb(const uint8_t **cursor, const uint8_t *end);

int darwin_check_executable(int fd, void *page, size_t length, size_t file_size, darwin_jit_traits *jit);
int darwin_image_read(darwin_image *image, int fd);
bool darwin_image_parse(darwin_image *image, char **error_message);
int darwin_image_map(darwin_image *image, int fd, char **error_message);

typedef struct {
    int fd;
    off_t slice_offset;
    bool allow_anonymous;
#ifdef DARWIN_WORKER
    int source_fd;
    off_t source_slice_offset;
    uint64_t image_id;
    uintptr_t slot_base;
    size_t slot_size;
    bool exec_cached;
    arena_source_key source_key;
#endif
} darwin_mapping;

// Supplies the file whose signature is already registered with the kernel to map in place of `source_fd`. The loader
// closes a descriptor other than `source_fd`. Returns an errno value.
typedef int (*darwin_mapping_prepare_fn)(const darwin_image *image, int source_fd, darwin_mapping *out,
                                         char **error_message);
extern darwin_mapping_prepare_fn darwin_mapping_prepare;
