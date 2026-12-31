#include "runner/filesystem/filesystem.h"

#include "runner/runtime.h"
#include "runner/shim.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/xattr.h>
#include <time.h>
#include <uuid/uuid.h>

ssize_t shim_getxattr(const char *path, const char *name, void *value, size_t size, uint32_t position, int options);
ssize_t shim_fgetxattr(int fd, const char *name, void *value, size_t size, uint32_t position, int options);

enum : size_t {
    IDENTIFIER_SIZE = 256,
    METADATA_SIZE = 64,
    LABEL_SIZE = 384,
};

// What libquarantine returns besides the codes of errno.
enum : int {
    NOT_QUARANTINED = -1,
    UNAVAILABLE = -2,
    NO_MATCHER = -3,
};

typedef struct {
    char identifier[IDENTIFIER_SIZE];
    uint8_t metadata[METADATA_SIZE];
    size_t metadata_size;
    uint32_t flags;
} quarantine;

typedef struct {
    quarantine base;
    int64_t timestamp;
} file_quarantine;

typedef struct {
    quarantine base;
    uint8_t tracking[METADATA_SIZE];
    size_t tracking_size;
    char *excluded;
} process_quarantine;

static const char attribute[] = "com.apple.quarantine";
static const char label_name[] = "q";
DARWIN_SHIM_AS(_qtn_xattr_name, attribute)
DARWIN_SHIM_AS(_qtn_label_name, label_name)

// What the program chose for its files instead of its own name.
static char program_identifier[IDENTIFIER_SIZE];

// MARK: - Labels

// Data has this before what the extended attribute contains.
static const char data_prefix[] = "q/";

typedef struct {
    char *buffer;
    size_t capacity;
    // Without the end of the string, and also of what did not fit.
    size_t length;
} label_writer;

static void label_add(label_writer *writer, char character) {
    if (writer->length + 1 < writer->capacity) {
        writer->buffer[writer->length] = character;
        writer->buffer[writer->length + 1] = '\0';
    }
    ++writer->length;
}

static void label_add_string(label_writer *writer, const char *string) {
    while (*string != '\0') {
        label_add(writer, *string++);
    }
}

static void label_encode(label_writer *writer, const void *data, size_t size) {
    const uint8_t *bytes = data;
    for (size_t i = 0; i < size; ++i) {
        if (bytes[i] < 0x80 && isgraph(bytes[i]) && strchr("/,:;{}[]$\"\\", bytes[i]) == nullptr) {
            label_add(writer, (char)bytes[i]);
        } else {
            char escaped[8];
            snprintf(escaped, sizeof(escaped), "\\x%02x", bytes[i]);
            label_add_string(writer, escaped);
        }
    }
}

// Returns SIZE_MAX when it does not fit.
static size_t label_decode(const char *source, size_t length, void *target, size_t capacity) {
    uint8_t *bytes = target;
    size_t count = 0;
    for (size_t i = 0; i < length; ++count) {
        if (count == capacity) {
            return SIZE_MAX;
        }
        unsigned value;
        if (source[i] != '\\') {
            bytes[count] = (uint8_t)source[i++];
        } else if (length - i >= 4 && sscanf(source + i, "\\x%2x", &value) == 1) {
            bytes[count] = (uint8_t)value;
            i += 4;
        } else {
            bytes[count] = '?';
            ++i;
        }
    }
    return count;
}

static size_t file_label(const file_quarantine *state, const char *prefix, char *buffer, size_t capacity) {
    label_writer writer = {.buffer = buffer, .capacity = capacity};
    char start[32];
    snprintf(start, sizeof(start), "%04x;%08llx;", state->base.flags, (unsigned long long)state->timestamp);
    label_add_string(&writer, prefix);
    label_add_string(&writer, start);
    label_encode(&writer, state->base.identifier, strlen(state->base.identifier));
    label_add(&writer, ';');
    label_encode(&writer, state->base.metadata, state->base.metadata_size);
    return writer.length;
}

static int file_parse(file_quarantine *state, const char *text, size_t length) {
    *state = (file_quarantine){.base.flags = 1};
    char label[METADATA_SIZE * 4 + IDENTIFIER_SIZE * 4 + 32];
    if (length >= sizeof(label)) {
        return ERANGE;
    }
    memcpy(label, text, length);
    label[length] = '\0';
    unsigned flags, timestamp;
    int end = 0;
    const char *separator = nullptr;
    if (sscanf(label, "%4x;%8x;%n", &flags, &timestamp, &end) != 2 || end == 0 ||
        (separator = strchr(label + end, ';')) == nullptr) {
        return EINVAL;
    }
    file_quarantine parsed = {.base.flags = flags != 0 ? flags : 1, .timestamp = timestamp};
    const char *identifier = label + end;
    size_t size = label_decode(identifier, (size_t)(separator - identifier), parsed.base.identifier,
                               sizeof(parsed.base.identifier) - 1);
    ++separator;
    parsed.base.metadata_size =
        label_decode(separator, strlen(separator), parsed.base.metadata, sizeof(parsed.base.metadata));
    if (size == SIZE_MAX || parsed.base.metadata_size == SIZE_MAX) {
        return ERANGE;
    }
    *state = parsed;
    return 0;
}

static int copy_identifier(quarantine *state, const char *identifier) {
    if (strlcpy(state->identifier, identifier, sizeof(state->identifier)) < sizeof(state->identifier)) {
        return 0;
    }
    state->identifier[0] = '\0';
    return ERANGE;
}

static int copy_data(void *target, size_t *target_size, const void *data, size_t size) {
    *target_size = 0;
    if (size > METADATA_SIZE) {
        return ERANGE;
    }
    memcpy(target, data, size);
    *target_size = size;
    return 0;
}

static const char *shim__qtn_error(int error) {
    switch (error) {
    case NOT_QUARANTINED:
        return "Item not quarantined";
    case UNAVAILABLE:
        return "Quarantine is unavailable";
    case NO_MATCHER:
        return "Failed to load a compatible version of libMatch";
    default:
        return strerror(error);
    }
}
DARWIN_SHIM(_qtn_error)

// MARK: - Processes

static process_quarantine *shim__qtn_proc_alloc(void) {
    return calloc(1, sizeof(process_quarantine));
}
DARWIN_SHIM(_qtn_proc_alloc)

static void shim__qtn_proc_free(process_quarantine *state) {
    if (state != nullptr) {
        free(state->excluded);
        free(state);
    }
}
DARWIN_SHIM(_qtn_proc_free)

static process_quarantine *shim__qtn_proc_clone(const process_quarantine *state) {
    process_quarantine *clone = malloc(sizeof(*clone));
    if (clone != nullptr) {
        *clone = *state;
        clone->excluded = state->excluded != nullptr ? strdup(state->excluded) : nullptr;
    }
    return clone;
}
DARWIN_SHIM(_qtn_proc_clone)

static int shim__qtn_proc_init(process_quarantine *state) {
    free(state->excluded);
    *state = (process_quarantine){.base.flags = 1};
    return 0;
}
DARWIN_SHIM(_qtn_proc_init)

static int shim__qtn_proc_init_with_self(process_quarantine *state) {
    if (darwin_self->quarantine == 0) {
        errno = ENOATTR;
        return NOT_QUARANTINED;
    }
    state->base.flags = darwin_self->quarantine;
    strlcpy(state->base.identifier, program_identifier[0] != '\0' ? program_identifier : getprogname(),
            sizeof(state->base.identifier));
    return 0;
}
DARWIN_SHIM(_qtn_proc_init_with_self)

static int shim__qtn_proc_init_with_data(process_quarantine *state, const char *data, size_t size) {
    shim__qtn_proc_init(state);
    char label[IDENTIFIER_SIZE * 4 + PATH_MAX];
    if (size >= sizeof(label)) {
        return ERANGE;
    }
    memcpy(label, data, size);
    label[size] = '\0';
    unsigned flags;
    int end = 0;
    const char *separator;
    if (sscanf(label, "q/%4x;%n", &flags, &end) != 1 || end == 0 || flags >> 14 != 0 ||
        (separator = strchr(label + end, ';')) == nullptr) {
        return EINVAL;
    }
    char identifier[IDENTIFIER_SIZE] = {};
    if (label_decode(label + end, (size_t)(separator - label) - (size_t)end, identifier, sizeof(identifier) - 1) ==
        SIZE_MAX) {
        return ERANGE;
    }
    ++separator;
    if (*separator != '\0') {
        size_t length = strlen(separator);
        state->excluded = calloc(1, length + 1);
        if (state->excluded == nullptr) {
            return ENOMEM;
        }
        label_decode(separator, length, state->excluded, length);
    }
    state->base.flags = flags != 0 ? flags : 1;
    memcpy(state->base.identifier, identifier, sizeof(identifier));
    return 0;
}
DARWIN_SHIM(_qtn_proc_init_with_data)

static int shim__qtn_proc_to_data(const process_quarantine *state, char *data, size_t *size) {
    label_writer writer = {.buffer = data, .capacity = *size};
    char start[16];
    snprintf(start, sizeof(start), "q/%04x;", state->base.flags);
    label_add_string(&writer, start);
    label_encode(&writer, state->base.identifier, strlen(state->base.identifier));
    label_add(&writer, ';');
    if (state->excluded != nullptr) {
        label_encode(&writer, state->excluded, strlen(state->excluded));
    }
    int error = writer.length < *size ? 0 : ERANGE;
    *size = writer.length + 1;
    return error;
}
DARWIN_SHIM(_qtn_proc_to_data)

static uint32_t shim__qtn_proc_get_flags(const process_quarantine *state) {
    return state->base.flags;
}
DARWIN_SHIM(_qtn_proc_get_flags)

static int shim__qtn_proc_set_flags(process_quarantine *state, uint32_t flags) {
    if (flags >> 14 != 0) {
        return EINVAL;
    }
    state->base.flags = flags;
    return 0;
}
DARWIN_SHIM(_qtn_proc_set_flags)

static const char *shim__qtn_proc_get_identifier(const process_quarantine *state) {
    return state->base.identifier;
}
DARWIN_SHIM(_qtn_proc_get_identifier)

static int shim__qtn_proc_set_identifier(process_quarantine *state, const char *identifier) {
    return copy_identifier(&state->base, identifier);
}
DARWIN_SHIM(_qtn_proc_set_identifier)

static const void *shim__qtn_proc_get_metadata(const process_quarantine *state) {
    return state->base.metadata;
}
DARWIN_SHIM(_qtn_proc_get_metadata)

static size_t shim__qtn_proc_get_metadata_size(const process_quarantine *state) {
    return state->base.metadata_size;
}
DARWIN_SHIM(_qtn_proc_get_metadata_size)

static int shim__qtn_proc_set_metadata(process_quarantine *state, const void *data, size_t size) {
    return copy_data(state->base.metadata, &state->base.metadata_size, data, size);
}
DARWIN_SHIM(_qtn_proc_set_metadata)

static const void *shim__qtn_proc_get_tracking_data(const process_quarantine *state) {
    return state->tracking;
}
DARWIN_SHIM(_qtn_proc_get_tracking_data)

static size_t shim__qtn_proc_get_tracking_size(const process_quarantine *state) {
    return state->tracking_size;
}
DARWIN_SHIM(_qtn_proc_get_tracking_size)

static int shim__qtn_proc_set_tracking_data(process_quarantine *state, const void *data, size_t size) {
    return copy_data(state->tracking, &state->tracking_size, data, size);
}
DARWIN_SHIM(_qtn_proc_set_tracking_data)

static const char *shim__qtn_proc_get_path_exclusion_pattern(const process_quarantine *state) {
    return state->excluded;
}
DARWIN_SHIM(_qtn_proc_get_path_exclusion_pattern)

static int shim__qtn_proc_set_path_exclusion_pattern(process_quarantine *state, const char *pattern) {
    free(state->excluded);
    state->excluded = strdup(pattern);
    return state->excluded != nullptr ? 0 : ENOMEM;
}
DARWIN_SHIM(_qtn_proc_set_path_exclusion_pattern)

static int shim__qtn_proc_apply_to_self(const process_quarantine *state) {
    darwin_self->quarantine = state != nullptr ? state->base.flags : 0;
    strlcpy(program_identifier, state != nullptr ? state->base.identifier : "", sizeof(program_identifier));
    return 0;
}
DARWIN_SHIM(_qtn_proc_apply_to_self)

// MARK: - Files

void darwin_quarantine_created(int fd) {
    uint32_t flags = darwin_self->quarantine;
    if (flags == 0) {
        return;
    }
    int saved = errno;
    file_quarantine state = {.base.flags = flags, .timestamp = time(nullptr)};
    strlcpy(state.base.identifier, program_identifier[0] != '\0' ? program_identifier : getprogname(),
            sizeof(state.base.identifier));
    uuid_t event;
    uuid_string_t string;
    uuid_generate(event);
    uuid_unparse_upper(event, string);
    copy_data(state.base.metadata, &state.base.metadata_size, string, strlen(string));
    char label[IDENTIFIER_SIZE * 4 + METADATA_SIZE * 4 + 32];
    shim_fsetxattr(fd, attribute, label, file_label(&state, "", label, sizeof(label)), 0, XATTR_CREATE);
    errno = saved;
}

static file_quarantine *shim__qtn_file_alloc(void) {
    return calloc(1, sizeof(file_quarantine));
}
DARWIN_SHIM(_qtn_file_alloc)
DARWIN_SHIM_AS(_qtn_file_free, free)

static file_quarantine *shim__qtn_file_clone(const file_quarantine *state) {
    file_quarantine *clone = malloc(sizeof(*clone));
    if (clone != nullptr) {
        *clone = *state;
    }
    return clone;
}
DARWIN_SHIM(_qtn_file_clone)

static int shim__qtn_file_init(file_quarantine *state) {
    *state = (file_quarantine){.base.flags = 1};
    return 0;
}
DARWIN_SHIM(_qtn_file_init)

static int file_read(file_quarantine *state, ssize_t (^get)(void *value, size_t size)) {
    char label[LABEL_SIZE];
    ssize_t length = get(label, sizeof(label));
    if (length < 0) {
        return errno == ENOATTR ? NOT_QUARANTINED : errno == ENOTSUP ? UNAVAILABLE : errno;
    }
    return file_parse(state, label, strnlen(label, (size_t)length));
}

static int shim__qtn_file_init_with_path(file_quarantine *state, const char *path) {
    return file_read(
        state, ^(void *value, size_t size) { return shim_getxattr(path, attribute, value, size, 0, XATTR_NOFOLLOW); });
}
DARWIN_SHIM(_qtn_file_init_with_path)

static int shim__qtn_file_init_with_fd(file_quarantine *state, int fd) {
    return file_read(state, ^(void *value, size_t size) { return shim_fgetxattr(fd, attribute, value, size, 0, 0); });
}
DARWIN_SHIM(_qtn_file_init_with_fd)

static int shim__qtn_file_init_with_data(file_quarantine *state, const char *data, size_t size) {
    size_t prefix = strlen(data_prefix);
    if (size < prefix || memcmp(data, data_prefix, prefix) != 0) {
        shim__qtn_file_init(state);
        return EINVAL;
    }
    return file_parse(state, data + prefix, strnlen(data + prefix, size - prefix));
}
DARWIN_SHIM(_qtn_file_init_with_data)

static int shim__qtn_file_to_data(const file_quarantine *state, char *data, size_t *size) {
    size_t length = file_label(state, data_prefix, data, *size);
    int error = length < *size ? 0 : ERANGE;
    *size = length + 1;
    return error;
}
DARWIN_SHIM(_qtn_file_to_data)

static uint32_t shim__qtn_file_get_flags(const file_quarantine *state) {
    return state->base.flags;
}
DARWIN_SHIM(_qtn_file_get_flags)

static int shim__qtn_file_set_flags(file_quarantine *state, uint32_t flags) {
    state->base.flags = flags;
    return 0;
}
DARWIN_SHIM(_qtn_file_set_flags)

static const char *shim__qtn_file_get_identifier(const file_quarantine *state) {
    return state->base.identifier;
}
DARWIN_SHIM(_qtn_file_get_identifier)

static int shim__qtn_file_set_identifier(file_quarantine *state, const char *identifier) {
    return copy_identifier(&state->base, identifier);
}
DARWIN_SHIM(_qtn_file_set_identifier)

static int64_t shim__qtn_file_get_timestamp(const file_quarantine *state) {
    return state->timestamp;
}
DARWIN_SHIM(_qtn_file_get_timestamp)

static void shim__qtn_file_set_timestamp(file_quarantine *state, int64_t timestamp) {
    state->timestamp = timestamp;
}
DARWIN_SHIM(_qtn_file_set_timestamp)

static const void *shim__qtn_file_get_metadata(const file_quarantine *state) {
    return state->base.metadata;
}
DARWIN_SHIM(_qtn_file_get_metadata)

static size_t shim__qtn_file_get_metadata_size(const file_quarantine *state) {
    return state->base.metadata_size;
}
DARWIN_SHIM(_qtn_file_get_metadata_size)

static int shim__qtn_file_set_metadata(file_quarantine *state, const void *data, size_t size) {
    return copy_data(state->base.metadata, &state->base.metadata_size, data, size);
}
DARWIN_SHIM(_qtn_file_set_metadata)

static int file_apply(const file_quarantine *state, int (^set)(const char *value, size_t size), int (^remove)(void)) {
    if (state == nullptr) {
        return remove() == 0 || errno == ENOATTR ? 0 : errno;
    }
    char label[LABEL_SIZE];
    size_t length = file_label(state, "", label, sizeof(label));
    if (length >= sizeof(label)) {
        return ERANGE;
    }
    return set(label, length) == 0 ? 0 : errno == ENOTSUP ? UNAVAILABLE : errno;
}

static int shim__qtn_file_apply_to_path(const file_quarantine *state, const char *path) {
    return file_apply(
        state,
        ^(const char *value, size_t size) { return shim_setxattr(path, attribute, value, size, 0, XATTR_NOFOLLOW); },
        ^{ return shim_removexattr(path, attribute, XATTR_NOFOLLOW); });
}
DARWIN_SHIM(_qtn_file_apply_to_path)

static int shim__qtn_file_apply_to_fd(const file_quarantine *state, int fd) {
    return file_apply(
        state, ^(const char *value, size_t size) { return shim_fsetxattr(fd, attribute, value, size, 0, 0); },
        ^{ return shim_fremovexattr(fd, attribute, 0); });
}
DARWIN_SHIM(_qtn_file_apply_to_fd)

// A mount of the container has no quarantine of its own.
static int shim__qtn_file_init_with_mount_point(file_quarantine *, const char *path) {
    struct statfs info;
    return shim_statfs(path, &info) == 0 ? NOT_QUARANTINED : errno;
}
DARWIN_SHIM(_qtn_file_init_with_mount_point)
DARWIN_SHIM_AS(_qtn_file_init_with_disk_image_backing_store, shim__qtn_file_init_with_mount_point)

static int shim__qtn_file_apply_to_mount_point(const file_quarantine *state, const char *path) {
    struct statfs info;
    return shim_statfs(path, &info) != 0 ? errno : state == nullptr ? 0 : UNAVAILABLE;
}
DARWIN_SHIM(_qtn_file_apply_to_mount_point)
