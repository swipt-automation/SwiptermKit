#include "codesign.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The requirement language of the Security framework (requirement.h) and its decompiler (reqdumper.cpp).

enum : uint32_t {
    OP_FALSE,
    OP_TRUE,
    OP_IDENT,
    OP_APPLE_ANCHOR,
    OP_ANCHOR_HASH,
    OP_INFO_KEY_VALUE,
    OP_AND,
    OP_OR,
    OP_CDHASH,
    OP_NOT,
    OP_INFO_KEY_FIELD,
    OP_CERT_FIELD,
    OP_TRUSTED_CERT,
    OP_TRUSTED_CERTS,
    OP_CERT_GENERIC,
    OP_APPLE_GENERIC_ANCHOR,
    OP_ENTITLEMENT_FIELD,
    OP_CERT_POLICY,
    OP_NAMED_ANCHOR,
    OP_NAMED_CODE,
    OP_PLATFORM,
    OP_NOTARIZED,
    OP_CERT_FIELD_DATE,
    OP_LEGACY_DEVELOPER_ID,

    OP_FLAG_MASK = 0xff000000,
    OP_GENERIC_FALSE = 0x80000000,
    OP_GENERIC_SKIP = 0x40000000,
};

enum : uint32_t {
    MATCH_EXISTS,
    MATCH_EQUAL,
    MATCH_CONTAINS,
    MATCH_BEGINS_WITH,
    MATCH_ENDS_WITH,
    MATCH_LESS_THAN,
    MATCH_GREATER_THAN,
    MATCH_LESS_EQUAL,
    MATCH_GREATER_EQUAL,
    MATCH_ON,
    MATCH_BEFORE,
    MATCH_AFTER,
    MATCH_ON_OR_BEFORE,
    MATCH_ON_OR_AFTER,
    MATCH_ABSENT,
};

typedef enum {
    LEVEL_PRIMARY,
    LEVEL_AND,
    LEVEL_OR,
    LEVEL_TOP,
} syntax_level;

static const char *const keywords[] = {
    "guest",    "host",      "designated", "library",     "plugin",  "or",      "and",    "always",
    "true",     "never",     "false",      "identifier",  "cdhash",  "platform", "notarized", "legacy",
    "anchor",   "apple",     "generic",    "certificate", "cert",    "trusted", "info",   "entitlement",
    "exists",   "absent",    "leaf",       "root",        "timestamp", "",
};

static const char *const type_names[] = {"invalid", "host", "guest", "designated", "library", "plugin"};

typedef struct {
    const uint8_t *data;
    size_t size;
    size_t pc;
    bool invalid;
    buffer output;
} dumper;

// The decompiler formats each piece into a 256-byte buffer, truncating longer pieces.
static void print(dumper *dumper, const char *format, ...) __attribute__((format(printf, 2, 3)));

static void print(dumper *dumper, const char *format, ...) {
    char text[256];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    buffer_append(&dumper->output, text, strlen(text));
}

static bool check(dumper *dumper, size_t length) {
    if (dumper->invalid || dumper->pc + length < dumper->pc || dumper->pc + length > dumper->size) {
        dumper->invalid = true;
        return false;
    }
    return true;
}

static uint32_t get32(dumper *dumper) {
    if (!check(dumper, 4)) {
        return 0;
    }
    uint32_t value = read_be32(dumper->data + dumper->pc);
    dumper->pc += 4;
    return value;
}

static int64_t get64(dumper *dumper) {
    if (!check(dumper, 8)) {
        return 0;
    }
    uint64_t value = read_be64(dumper->data + dumper->pc);
    dumper->pc += 8;
    return (int64_t)value;
}

static bool get_data(dumper *dumper, const uint8_t **data, size_t *length) {
    *length = get32(dumper);
    if (!check(dumper, *length)) {
        return false;
    }
    *data = dumper->data + dumper->pc;
    dumper->pc += (*length + 3) & ~(size_t)3;
    return true;
}

static void print_bytes(dumper *dumper, const uint8_t *data, size_t length) {
    for (size_t index = 0; index < length; ++index) {
        print(dumper, "%02.2x", data[index]);
    }
}

typedef enum {
    MODE_SIMPLE,
    MODE_PRINTABLE,
    MODE_BINARY,
} print_mode;

static void print_data(dumper *dumper, bool dot_okay) {
    const uint8_t *data;
    size_t length;
    if (!get_data(dumper, &data, &length)) {
        return;
    }
    print_mode mode = MODE_SIMPLE;
    for (size_t index = 0; index < length; ++index) {
        int c = data[index];
        if (isalnum(c) || (c == '.' && dot_okay)) {
            if (index == 0 && isdigit(c)) {
                mode = MODE_PRINTABLE;
            }
        } else if (isgraph(c) || isspace(c)) {
            if (mode == MODE_SIMPLE) {
                mode = MODE_PRINTABLE;
            }
        } else {
            mode = MODE_BINARY;
            break;
        }
    }
    if (mode == MODE_SIMPLE) {
        for (size_t index = 0; index < sizeof(keywords) / sizeof(keywords[0]); ++index) {
            if (strlen(keywords[index]) == length && memcmp(keywords[index], data, length) == 0) {
                mode = MODE_PRINTABLE;
                break;
            }
        }
    }
    switch (mode) {
    case MODE_SIMPLE:
        print(dumper, "%.*s", (int)length, (const char *)data);
        break;
    case MODE_PRINTABLE:
        print(dumper, "\"");
        for (size_t index = 0; index < length; ++index) {
            if (data[index] == '\\' || data[index] == '"') {
                print(dumper, "\\%c", data[index]);
            } else {
                print(dumper, "%c", data[index]);
            }
        }
        print(dumper, "\"");
        break;
    case MODE_BINARY:
        print(dumper, "0x");
        print_bytes(dumper, data, length);
        break;
    }
}

static void print_hash(dumper *dumper) {
    const uint8_t *data;
    size_t length;
    print(dumper, "H\"");
    if (get_data(dumper, &data, &length)) {
        print_bytes(dumper, data, length);
    }
    print(dumper, "\"");
}

static unsigned long oid_component(const uint8_t *data, size_t length, size_t *position) {
    unsigned long value = 0;
    do {
        value = value * 128 + (data[*position] & ~0x80u);
    } while (*position < length && data[(*position)++] & 0x80);
    return value;
}

static void print_oid(dumper *dumper, const char *prefix) {
    const uint8_t *data;
    size_t length;
    if (!get_data(dumper, &data, &length)) {
        return;
    }
    print(dumper, "%s", prefix);
    if (length == 0) {
        return;
    }
    size_t position = 0;
    unsigned long first = oid_component(data, length, &position);
    unsigned long high = first / 40 < 2 ? first / 40 : 2;
    print(dumper, "%lu.%lu", high, first - high * 40);
    while (position < length) {
        print(dumper, ".%lu", oid_component(data, length, &position));
    }
}

static void print_timestamp(dumper *dumper) {
    CFDateRef date = CFDateCreate(kCFAllocatorDefault, (CFAbsoluteTime)get64(dumper));
    CFStringRef description = CFCopyDescription(date);
    char text[256];
    CFStringGetCString(description, text, sizeof(text), kCFStringEncodingUTF8);
    print(dumper, "<%s>", text);
    CFRelease(description);
    CFRelease(date);
}

static void cert_slot(dumper *dumper) {
    int32_t slot = (int32_t)get32(dumper);
    if (slot == -1) {
        print(dumper, " root");
    } else if (slot == 0) {
        print(dumper, " leaf");
    } else {
        print(dumper, " %d", slot);
    }
}

static void match(dumper *dumper) {
    uint32_t operation = get32(dumper);
    switch (operation) {
    case MATCH_EXISTS:
        print(dumper, " /* exists */");
        break;
    case MATCH_ABSENT:
        print(dumper, " absent ");
        break;
    case MATCH_EQUAL:
        print(dumper, " = ");
        print_data(dumper, false);
        break;
    case MATCH_CONTAINS:
        print(dumper, " ~ ");
        print_data(dumper, false);
        break;
    case MATCH_BEGINS_WITH:
        print(dumper, " = ");
        print_data(dumper, false);
        print(dumper, "*");
        break;
    case MATCH_ENDS_WITH:
        print(dumper, " = *");
        print_data(dumper, false);
        break;
    case MATCH_LESS_THAN:
        print(dumper, " < ");
        print_data(dumper, false);
        break;
    case MATCH_GREATER_EQUAL:
        print(dumper, " >= ");
        print_data(dumper, false);
        break;
    case MATCH_LESS_EQUAL:
        print(dumper, " <= ");
        print_data(dumper, false);
        break;
    case MATCH_GREATER_THAN:
        print(dumper, " > ");
        print_data(dumper, false);
        break;
    case MATCH_ON:
        print(dumper, " = ");
        print_timestamp(dumper);
        break;
    case MATCH_BEFORE:
        print(dumper, " < ");
        print_timestamp(dumper);
        break;
    case MATCH_AFTER:
        print(dumper, " > ");
        print_timestamp(dumper);
        break;
    case MATCH_ON_OR_BEFORE:
        print(dumper, " <= ");
        print_timestamp(dumper);
        break;
    case MATCH_ON_OR_AFTER:
        print(dumper, " >= ");
        print_timestamp(dumper);
        break;
    default:
        print(dumper, "MATCH OPCODE %d NOT UNDERSTOOD", operation);
        break;
    }
}

static void expression(dumper *dumper, syntax_level level) {
    if (dumper->invalid) {
        return;
    }
    uint32_t operation = get32(dumper);
    if (dumper->invalid) {
        return;
    }
    switch (operation & ~OP_FLAG_MASK) {
    case OP_FALSE:
        print(dumper, "never");
        break;
    case OP_TRUE:
        print(dumper, "always");
        break;
    case OP_IDENT:
        print(dumper, "identifier ");
        print_data(dumper, false);
        break;
    case OP_APPLE_ANCHOR:
        print(dumper, "anchor apple");
        break;
    case OP_APPLE_GENERIC_ANCHOR:
        print(dumper, "anchor apple generic");
        break;
    case OP_ANCHOR_HASH:
        print(dumper, "certificate");
        cert_slot(dumper);
        print(dumper, " = ");
        print_hash(dumper);
        break;
    case OP_INFO_KEY_VALUE:
        print(dumper, "info[");
        print_data(dumper, true);
        print(dumper, "] = ");
        print_data(dumper, false);
        break;
    case OP_AND:
    case OP_OR: {
        syntax_level inner = (operation & ~OP_FLAG_MASK) == OP_AND ? LEVEL_AND : LEVEL_OR;
        if (level < inner) {
            print(dumper, "(");
        }
        expression(dumper, inner);
        print(dumper, inner == LEVEL_AND ? " and " : " or ");
        expression(dumper, inner);
        if (level < inner) {
            print(dumper, ")");
        }
        break;
    }
    case OP_NOT:
        print(dumper, "! ");
        expression(dumper, LEVEL_PRIMARY);
        break;
    case OP_CDHASH:
        print(dumper, "cdhash ");
        print_hash(dumper);
        break;
    case OP_INFO_KEY_FIELD:
        print(dumper, "info[");
        print_data(dumper, true);
        print(dumper, "]");
        match(dumper);
        break;
    case OP_ENTITLEMENT_FIELD:
        print(dumper, "entitlement[");
        print_data(dumper, true);
        print(dumper, "]");
        match(dumper);
        break;
    case OP_CERT_FIELD:
        print(dumper, "certificate");
        cert_slot(dumper);
        print(dumper, "[");
        print_data(dumper, true);
        print(dumper, "]");
        match(dumper);
        break;
    case OP_CERT_FIELD_DATE:
    case OP_CERT_GENERIC:
    case OP_CERT_POLICY: {
        uint32_t kind = operation & ~OP_FLAG_MASK;
        print(dumper, "certificate");
        cert_slot(dumper);
        print(dumper, "[");
        print_oid(dumper, kind == OP_CERT_FIELD_DATE ? "timestamp." : kind == OP_CERT_GENERIC ? "field." : "policy.");
        print(dumper, "]");
        match(dumper);
        break;
    }
    case OP_TRUSTED_CERT:
        print(dumper, "certificate");
        cert_slot(dumper);
        print(dumper, "trusted");
        break;
    case OP_TRUSTED_CERTS:
        print(dumper, "anchor trusted");
        break;
    case OP_NAMED_ANCHOR:
        print(dumper, "anchor apple ");
        print_data(dumper, false);
        break;
    case OP_NAMED_CODE:
        print(dumper, "(");
        print_data(dumper, false);
        print(dumper, ")");
        break;
    case OP_PLATFORM:
        print(dumper, "platform = %d", (int32_t)get32(dumper));
        break;
    case OP_NOTARIZED:
        print(dumper, "notarized");
        break;
    case OP_LEGACY_DEVELOPER_ID:
        print(dumper, "legacy");
        break;
    default:
        if (operation & OP_GENERIC_FALSE) {
            print(dumper, " false /* opcode %d */", operation & ~OP_FLAG_MASK);
        } else if (operation & OP_GENERIC_SKIP) {
            print(dumper, " /* opcode %d */", operation & ~OP_FLAG_MASK);
        } else {
            print(dumper, "OPCODE %d NOT UNDERSTOOD (ending print)", operation);
        }
        break;
    }
}

static char *dump(const uint8_t *data, size_t size, bool trim) {
    if (size < 12 || read_be32(data) != CSMAGIC_REQUIREMENT || read_be32(data + 4) > size) {
        return nullptr;
    }
    dumper dumper = {.data = data, .size = read_be32(data + 4), .pc = 12};
    expression(&dumper, LEVEL_TOP);
    if (dumper.invalid) {
        buffer_free(&dumper.output);
        return nullptr;
    }
    buffer_u8(&dumper.output, 0);
    char *text = (char *)dumper.output.data;
    if (trim && text[0] == ' ') {
        memmove(text, text + 1, strlen(text));
    }
    return text;
}

char *requirement_text(const uint8_t *data, size_t size) {
    return dump(data, size, true);
}

char *requirements_text(const uint8_t *data, size_t size) {
    if (size >= 8 && read_be32(data) == CSMAGIC_REQUIREMENT) {
        char *single = requirement_text(data, size);
        if (single == nullptr) {
            return nullptr;
        }
        char *text = nullptr;
        asprintf(&text, "%s\n", single);
        free(single);
        return text;
    }
    if (size < 12 || read_be32(data) != CSMAGIC_REQUIREMENTS || read_be32(data + 4) > size) {
        return nullptr;
    }
    uint32_t length = read_be32(data + 4);
    uint32_t count = read_be32(data + 8);
    if (length < 12 || count > (length - 12) / 8) {
        return nullptr;
    }
    buffer output = {};
    for (uint32_t index = 0; index < count; ++index) {
        uint32_t type = read_be32(data + 12 + index * 8);
        uint32_t offset = read_be32(data + 16 + index * 8);
        if (offset < 12 || offset > length - 8 || read_be32(data + offset + 4) > length - offset) {
            buffer_free(&output);
            return nullptr;
        }
        char *text = dump(data + offset, length - offset, false);
        if (text == nullptr) {
            buffer_free(&output);
            return nullptr;
        }
        char prefix[200];
        if (type < sizeof(type_names) / sizeof(type_names[0])) {
            snprintf(prefix, sizeof(prefix), "%s => ", type_names[type]);
        } else {
            snprintf(prefix, sizeof(prefix), "/*unknown type*/ %d => ", type);
        }
        buffer_append(&output, prefix, strlen(prefix));
        buffer_append(&output, text, strlen(text));
        buffer_u8(&output, '\n');
        free(text);
    }
    buffer_u8(&output, 0);
    return (char *)output.data;
}
