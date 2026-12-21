#include "codesign.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// MARK: - XML validation

// codesign accepts only entitlements that AMFI's XML reader, a copy of XNU's OSUnserializeXML, can read. This is that
// reader's lexer and grammar; values are taken from CoreFoundation's reading of the same text.

enum {
    TOKEN_END,
    TOKEN_ERROR,
    TOKEN_DICT_OPEN,
    TOKEN_DICT_CLOSE,
    TOKEN_DICT,
    TOKEN_ARRAY_OPEN,
    TOKEN_ARRAY_CLOSE,
    TOKEN_ARRAY,
    TOKEN_SET_OPEN,
    TOKEN_SET_CLOSE,
    TOKEN_SET,
    TOKEN_KEY,
    TOKEN_VALUE,
    TOKEN_IDREF,
};

enum {
    TAG_BAD,
    TAG_START,
    TAG_END,
    TAG_EMPTY,
    TAG_IGNORE,
};

enum : size_t {
    TAG_MAX_LENGTH = 32,
    TAG_MAX_ATTRIBUTES = 32,
};

typedef struct {
    const char *text;
    size_t index;
    int line;
    char *key;
    char *error;
} xml_reader;

static int current(xml_reader *reader) {
    return (unsigned char)reader->text[reader->index];
}

static int next(xml_reader *reader) {
    return (unsigned char)reader->text[++reader->index];
}

static bool is_space(int c) {
    return c == ' ' || c == '\t';
}

static bool is_alpha(int c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static bool is_digit(int c) {
    return c >= '0' && c <= '9';
}

static bool is_alpha_digit(int c) {
    return c >= 'a' && c <= 'f';
}

static bool is_alpha_numeric(int c) {
    return is_alpha(c) || is_digit(c) || c == '-';
}

static int read_tag(xml_reader *reader, char tag[TAG_MAX_LENGTH], int *count,
                    char attributes[TAG_MAX_ATTRIBUTES][TAG_MAX_LENGTH], char values[TAG_MAX_ATTRIBUTES][TAG_MAX_LENGTH]) {
    size_t length = 0;
    int c = current(reader);
    int type = TAG_START;
    *count = 0;
    if (c != '<') {
        return TAG_BAD;
    }
    c = next(reader);
    if (c == '!') {
        c = next(reader);
        bool comment = c == '-' && (c = next(reader)) != 0 && c == '-';
        if (!comment && !is_alpha(c)) {
            return TAG_BAD;
        }
        while (c != 0 && (c = next(reader)) != 0) {
            if (c == '\n') {
                reader->line++;
            }
            if (comment) {
                if (c != '-') {
                    continue;
                }
                c = next(reader);
                if (c != '-') {
                    continue;
                }
                c = next(reader);
            }
            if (c == '>') {
                next(reader);
                return TAG_IGNORE;
            }
            if (comment) {
                break;
            }
        }
        return TAG_BAD;
    }
    if (c == '?') {
        while ((c = next(reader)) != 0) {
            if (c == '\n') {
                reader->line++;
            }
            if (c != '?') {
                continue;
            }
            c = next(reader);
            if (c == 0) {
                return TAG_IGNORE;
            }
            if (c == '>') {
                next(reader);
                return TAG_IGNORE;
            }
        }
        return TAG_BAD;
    }
    if (c == '/') {
        c = next(reader);
        type = TAG_END;
    }
    if (!is_alpha(c)) {
        return TAG_BAD;
    }
    while (is_alpha_numeric(c)) {
        tag[length++] = (char)c;
        c = next(reader);
        if (length >= TAG_MAX_LENGTH - 1) {
            return TAG_BAD;
        }
    }
    tag[length] = '\0';
    while (c != '>' && c != '/') {
        while (is_space(c)) {
            c = next(reader);
        }
        length = 0;
        while (is_alpha_numeric(c)) {
            attributes[*count][length++] = (char)c;
            if (length >= TAG_MAX_LENGTH - 1) {
                return TAG_BAD;
            }
            c = next(reader);
        }
        attributes[*count][length] = '\0';
        while (is_space(c)) {
            c = next(reader);
        }
        if (c != '=') {
            return TAG_BAD;
        }
        c = next(reader);
        while (is_space(c)) {
            c = next(reader);
        }
        if (c != '"') {
            return TAG_BAD;
        }
        c = next(reader);
        length = 0;
        while (c != '"') {
            values[*count][length++] = (char)c;
            if (length >= TAG_MAX_LENGTH - 1) {
                return TAG_BAD;
            }
            c = next(reader);
            if (c == 0) {
                return TAG_BAD;
            }
        }
        values[*count][length] = '\0';
        c = next(reader);
        (*count)++;
        if (*count >= (int)TAG_MAX_ATTRIBUTES) {
            return TAG_BAD;
        }
    }
    if (c == '/') {
        c = next(reader);
        type = TAG_EMPTY;
    }
    if (c != '>') {
        return TAG_BAD;
    }
    next(reader);
    return type;
}

static char *read_string(xml_reader *reader) {
    int c = current(reader);
    size_t start = reader->index;
    while (c != 0) {
        if (c == '\n') {
            reader->line++;
        }
        if (c == '<') {
            break;
        }
        c = next(reader);
    }
    if (c != '<') {
        return nullptr;
    }
    size_t length = reader->index - start;
    const char *text = reader->text + start;
    char *string = malloc(length + 1);
    size_t in = 0;
    size_t out = 0;
    while (in < length) {
        c = (unsigned char)text[in++];
        if (c != '&') {
            string[out++] = (char)c;
            continue;
        }
        if (in + 3 > length) {
            free(string);
            return nullptr;
        }
        c = (unsigned char)text[in++];
        if (c == 'l' || c == 'g') {
            if (text[in++] != 't' || text[in++] != ';') {
                free(string);
                return nullptr;
            }
            string[out++] = c == 'l' ? '<' : '>';
            continue;
        }
        if (in + 3 > length || c != 'a' || text[in++] != 'm' || text[in++] != 'p' || text[in++] != ';') {
            free(string);
            return nullptr;
        }
        string[out++] = '&';
    }
    string[out] = '\0';
    return string;
}

static void skip_number(xml_reader *reader) {
    int c = current(reader);
    bool hex = false;
    if (c == '0') {
        c = next(reader);
        if (c == 'x') {
            hex = true;
            c = next(reader);
        }
    }
    if (!hex) {
        if (c == '-') {
            c = next(reader);
        }
        while (is_digit(c)) {
            c = next(reader);
        }
    } else {
        while (is_digit(c) || is_alpha_digit(c)) {
            c = next(reader);
        }
    }
}

static bool skip_base64(xml_reader *reader) {
    int c = current(reader);
    while (c != '<') {
        c &= 0x7f;
        if (c == 0) {
            return false;
        }
        if (c == '\n') {
            reader->line++;
        }
        c = next(reader);
    }
    return true;
}

static bool skip_hex(xml_reader *reader) {
    int c = current(reader);
    while (c != '<') {
        if (is_space(c)) {
            while ((c = next(reader)) != 0 && is_space(c)) {
            }
        }
        if (c == '\n') {
            reader->line++;
            c = next(reader);
            continue;
        }
        if (!is_digit(c) && !is_alpha_digit(c)) {
            return false;
        }
        c = next(reader);
        if (!is_digit(c) && !is_alpha_digit(c)) {
            return false;
        }
        c = next(reader);
    }
    return true;
}

static int lex(xml_reader *reader) {
    char tag[TAG_MAX_LENGTH];
    char attributes[TAG_MAX_ATTRIBUTES][TAG_MAX_LENGTH];
    char values[TAG_MAX_ATTRIBUTES][TAG_MAX_LENGTH];
    int count;
    for (;;) {
        int c = current(reader);
        if (is_space(c)) {
            while ((c = next(reader)) != 0 && is_space(c)) {
            }
        }
        if (c == '\n') {
            reader->line++;
            next(reader);
            continue;
        }
        if (c == 0) {
            return TOKEN_END;
        }
        int type = read_tag(reader, tag, &count, attributes, values);
        if (type == TAG_BAD) {
            return TOKEN_ERROR;
        }
        if (type == TAG_IGNORE) {
            continue;
        }
        for (int index = 0; index < count; ++index) {
            if (attributes[index][0] == 'I' && attributes[index][1] == 'D') {
                if (strcmp(attributes[index] + 2, "REF") == 0) {
                    return type == TAG_EMPTY ? TOKEN_IDREF : TOKEN_ERROR;
                }
                if (attributes[index][2] != '\0') {
                    return TOKEN_ERROR;
                }
            }
        }
        if (strcmp(tag, "array") == 0) {
            return type == TAG_EMPTY ? TOKEN_ARRAY : type == TAG_START ? TOKEN_ARRAY_OPEN : TOKEN_ARRAY_CLOSE;
        }
        if (strcmp(tag, "dict") == 0) {
            return type == TAG_EMPTY ? TOKEN_DICT : type == TAG_START ? TOKEN_DICT_OPEN : TOKEN_DICT_CLOSE;
        }
        if (strcmp(tag, "set") == 0) {
            return type == TAG_EMPTY ? TOKEN_SET : type == TAG_START ? TOKEN_SET_OPEN : TOKEN_SET_CLOSE;
        }
        if (strcmp(tag, "data") == 0) {
            if (type == TAG_EMPTY) {
                return TOKEN_VALUE;
            }
            bool hex = false;
            for (int index = 0; index < count; ++index) {
                hex |= strcmp(attributes[index], "format") == 0 && strcmp(values[index], "hex") == 0;
            }
            if (!(hex ? skip_hex(reader) : skip_base64(reader))) {
                return TOKEN_ERROR;
            }
            if (read_tag(reader, tag, &count, attributes, values) != TAG_END || strcmp(tag, "data") != 0) {
                return TOKEN_ERROR;
            }
            return TOKEN_VALUE;
        }
        if ((strcmp(tag, "false") == 0 || strcmp(tag, "true") == 0) && type == TAG_EMPTY) {
            return TOKEN_VALUE;
        }
        if (strcmp(tag, "integer") == 0) {
            if (type == TAG_EMPTY) {
                return TOKEN_VALUE;
            }
            skip_number(reader);
            if (read_tag(reader, tag, &count, attributes, values) != TAG_END || strcmp(tag, "integer") != 0) {
                return TOKEN_ERROR;
            }
            return TOKEN_VALUE;
        }
        if (strcmp(tag, "key") == 0 || strcmp(tag, "string") == 0) {
            bool key = tag[0] == 'k';
            if (type == TAG_EMPTY) {
                return key ? TOKEN_ERROR : TOKEN_VALUE;
            }
            char *string = read_string(reader);
            if (string == nullptr) {
                return TOKEN_ERROR;
            }
            char name[TAG_MAX_LENGTH];
            if (read_tag(reader, name, &count, attributes, values) != TAG_END || strcmp(name, tag) != 0) {
                free(string);
                return TOKEN_ERROR;
            }
            if (key) {
                free(reader->key);
                reader->key = string;
                return TOKEN_KEY;
            }
            free(string);
            return TOKEN_VALUE;
        }
        if (strcmp(tag, "plist") == 0) {
            continue;
        }
        return TOKEN_ERROR;
    }
}

static void xml_error(xml_reader *reader, const char *message) {
    if (reader->error == nullptr) {
        asprintf(&reader->error, "AMFIUnserializeXML: %s near line %d\n", message, reader->line);
    }
}

static bool parse_object(xml_reader *reader, int token);

static bool parse_elements(xml_reader *reader, int close) {
    for (;;) {
        int token = lex(reader);
        if (token == close) {
            return true;
        }
        if (!parse_object(reader, token)) {
            return false;
        }
    }
}

typedef struct key_list {
    char *key;
    struct key_list *next;
} key_list;

static bool parse_pairs(xml_reader *reader) {
    key_list *keys = nullptr;
    bool good = true;
    for (;;) {
        int token = lex(reader);
        if (token == TOKEN_DICT_CLOSE) {
            break;
        }
        if (token != TOKEN_KEY) {
            xml_error(reader, "syntax error");
            good = false;
            break;
        }
        char *key = reader->key;
        reader->key = nullptr;
        if (!parse_object(reader, lex(reader))) {
            free(key);
            good = false;
            break;
        }
        for (key_list *other = keys; other != nullptr; other = other->next) {
            if (strcmp(other->key, key) == 0) {
                xml_error(reader, "duplicate dictionary key");
                good = false;
            }
        }
        key_list *entry = malloc(sizeof(*entry));
        *entry = (key_list){key, keys};
        keys = entry;
        if (!good) {
            break;
        }
    }
    while (keys != nullptr) {
        key_list *entry = keys;
        keys = entry->next;
        free(entry->key);
        free(entry);
    }
    return good;
}

static bool parse_object(xml_reader *reader, int token) {
    switch (token) {
    case TOKEN_DICT:
    case TOKEN_ARRAY:
    case TOKEN_SET:
    case TOKEN_VALUE:
    case TOKEN_IDREF:
        return true;
    case TOKEN_DICT_OPEN:
        return parse_pairs(reader);
    case TOKEN_ARRAY_OPEN:
        return parse_elements(reader, TOKEN_ARRAY_CLOSE);
    case TOKEN_SET_OPEN:
        return parse_elements(reader, TOKEN_SET_CLOSE);
    default:
        xml_error(reader, "syntax error");
        return false;
    }
}

CFDictionaryRef entitlements_parse_xml(const uint8_t *data, size_t size, char **error) {
    *error = nullptr;
    CFDataRef bytes = CFDataCreate(kCFAllocatorDefault, data, (CFIndex)size);
    CFPropertyListRef list =
        CFPropertyListCreateWithData(kCFAllocatorDefault, bytes, kCFPropertyListImmutable, nullptr, nullptr);
    CFRelease(bytes);
    if (list == nullptr) {
        return nullptr;
    }
    CFStringRef string = CFStringCreateWithBytes(kCFAllocatorDefault, data, (CFIndex)size, kCFStringEncodingUTF8, false);
    if (string == nullptr) {
        CFRelease(list);
        *error = strdup("Could not create string from entitlements data\n");
        return nullptr;
    }
    CFRelease(string);
    char *text = malloc(size + 1);
    memcpy(text, data, size);
    text[size] = '\0';
    xml_reader reader = {.text = text, .line = 1};
    int token = lex(&reader);
    if (token == TOKEN_END) {
        xml_error(&reader, "unexpected end of buffer");
    } else {
        parse_object(&reader, token);
    }
    free(reader.key);
    free(text);
    if (reader.error != nullptr) {
        asprintf(error, "Failed to parse entitlements: %s\n", reader.error);
        free(reader.error);
        CFRelease(list);
        return nullptr;
    }
    return list;
}

CFDictionaryRef entitlements_values(const uint8_t *blob, size_t size) {
    if (size < 8 || read_be32(blob) != CSMAGIC_EMBEDDED_ENTITLEMENTS || read_be32(blob + 4) != size) {
        return nullptr;
    }
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, blob + 8, (CFIndex)size - 8);
    CFPropertyListRef list =
        CFPropertyListCreateWithData(kCFAllocatorDefault, data, kCFPropertyListImmutable, nullptr, nullptr);
    CFRelease(data);
    if (list != nullptr && CFGetTypeID(list) != CFDictionaryGetTypeID()) {
        CFRelease(list);
        return nullptr;
    }
    return list;
}

// MARK: - DER

static void der_header(buffer *output, uint8_t tag, size_t length) {
    buffer_u8(output, tag);
    if (length < 0x80) {
        buffer_u8(output, (uint8_t)length);
        return;
    }
    uint8_t bytes[8];
    int count = 0;
    for (size_t rest = length; rest != 0; rest >>= 8) {
        bytes[count++] = (uint8_t)rest;
    }
    buffer_u8(output, (uint8_t)(0x80 | count));
    while (count > 0) {
        buffer_u8(output, bytes[--count]);
    }
}

static void der_wrap(buffer *output, uint8_t tag, const buffer *content) {
    der_header(output, tag, content->size);
    buffer_append(output, content->data, content->size);
}

static void der_string(buffer *output, CFStringRef string) {
    CFIndex length = CFStringGetLength(string);
    CFIndex size = 0;
    CFStringGetBytes(string, CFRangeMake(0, length), kCFStringEncodingUTF8, 0, false, nullptr, 0, &size);
    uint8_t *bytes = malloc((size_t)size + 1);
    CFStringGetBytes(string, CFRangeMake(0, length), kCFStringEncodingUTF8, 0, false, bytes, size, nullptr);
    der_header(output, 0x0c, (size_t)size);
    buffer_append(output, bytes, (size_t)size);
    free(bytes);
}

typedef struct {
    CFStringRef key;
    uint8_t *bytes;
    CFIndex size;
    CFTypeRef value;
} der_pair;

static int pair_compare(const void *a, const void *b) {
    const der_pair *left = a;
    const der_pair *right = b;
    CFIndex shorter = left->size < right->size ? left->size : right->size;
    int order = memcmp(left->bytes, right->bytes, (size_t)shorter);
    if (order != 0) {
        return order;
    }
    return left->size < right->size ? -1 : left->size > right->size;
}

static bool der_dictionary(buffer *output, CFDictionaryRef dictionary, uint8_t dictionary_tag) {
    CFIndex count = CFDictionaryGetCount(dictionary);
    const void **keys = calloc((size_t)count + 1, sizeof(void *));
    const void **values = calloc((size_t)count + 1, sizeof(void *));
    CFDictionaryGetKeysAndValues(dictionary, keys, values);
    der_pair *pairs = calloc((size_t)count + 1, sizeof(der_pair));
    bool good = true;
    for (CFIndex index = 0; index < count; ++index) {
        if (CFGetTypeID(keys[index]) != CFStringGetTypeID()) {
            good = false;
            continue;
        }
        CFStringRef key = keys[index];
        CFIndex length = CFStringGetLength(key);
        CFStringGetBytes(key, CFRangeMake(0, length), kCFStringEncodingUTF8, 0, false, nullptr, 0, &pairs[index].size);
        pairs[index].bytes = malloc((size_t)pairs[index].size + 1);
        CFStringGetBytes(key, CFRangeMake(0, length), kCFStringEncodingUTF8, 0, false, pairs[index].bytes,
                         pairs[index].size, nullptr);
        pairs[index].key = key;
        pairs[index].value = values[index];
    }
    if (good) {
        qsort(pairs, (size_t)count, sizeof(der_pair), pair_compare);
    }
    buffer content = {};
    for (CFIndex index = 0; index < count && good; ++index) {
        buffer pair = {};
        der_string(&pair, pairs[index].key);
        good = der_encode(&pair, pairs[index].value, dictionary_tag);
        der_wrap(&content, 0x30, &pair);
        buffer_free(&pair);
    }
    if (good) {
        der_wrap(output, dictionary_tag, &content);
    }
    buffer_free(&content);
    for (CFIndex index = 0; index < count; ++index) {
        free(pairs[index].bytes);
    }
    free(pairs);
    free(keys);
    free(values);
    return good;
}

bool der_encode(buffer *output, CFTypeRef value, uint8_t dictionary_tag) {
    CFTypeID type = CFGetTypeID(value);
    if (type == CFDictionaryGetTypeID()) {
        return der_dictionary(output, value, dictionary_tag);
    }
    if (type == CFArrayGetTypeID()) {
        buffer content = {};
        bool good = true;
        for (CFIndex index = 0, count = CFArrayGetCount(value); index < count && good; ++index) {
            good = der_encode(&content, CFArrayGetValueAtIndex(value, index), dictionary_tag);
        }
        if (good) {
            der_wrap(output, 0x30, &content);
        }
        buffer_free(&content);
        return good;
    }
    if (type == CFStringGetTypeID()) {
        der_string(output, value);
        return true;
    }
    if (type == CFBooleanGetTypeID()) {
        der_header(output, 0x01, 1);
        buffer_u8(output, CFBooleanGetValue(value) ? 0xff : 0x00);
        return true;
    }
    if (type == CFNumberGetTypeID() && !CFNumberIsFloatType(value)) {
        int64_t number = 0;
        CFNumberGetValue(value, kCFNumberSInt64Type, &number);
        uint8_t bytes[8];
        for (int index = 0; index < 8; ++index) {
            bytes[index] = (uint8_t)((uint64_t)number >> (56 - index * 8));
        }
        int start = 0;
        while (start < 7 && ((bytes[start] == 0x00 && (bytes[start + 1] & 0x80) == 0) ||
                             (bytes[start] == 0xff && (bytes[start + 1] & 0x80) != 0))) {
            start++;
        }
        der_header(output, 0x02, (size_t)(8 - start));
        buffer_append(output, bytes + start, (size_t)(8 - start));
        return true;
    }
    return false;
}

bool entitlements_der(CFDictionaryRef entitlements, buffer *output) {
    if (CFGetTypeID(entitlements) != CFDictionaryGetTypeID()) {
        return false;
    }
    buffer content = {};
    der_header(&content, 0x02, 1);
    buffer_u8(&content, 1);
    bool good = der_dictionary(&content, entitlements, DER_DICTIONARY_V1);
    if (good) {
        der_wrap(output, DER_ENTITLEMENTS_V1, &content);
    }
    buffer_free(&content);
    return good;
}

typedef struct {
    const uint8_t *data;
    size_t size;
    bool strict;
} der_cursor;

static bool der_read(der_cursor *cursor, uint8_t *tag, der_cursor *content) {
    if (cursor->size < 2) {
        return false;
    }
    *tag = cursor->data[0];
    size_t length = cursor->data[1];
    size_t header = 2;
    if (length & 0x80) {
        size_t count = length & 0x7f;
        if (count == 0 || count > 8 || cursor->size < 2 + count) {
            return false;
        }
        length = 0;
        for (size_t index = 0; index < count; ++index) {
            length = length << 8 | cursor->data[2 + index];
        }
        if (cursor->strict && (cursor->data[2] == 0 || length < 0x80)) {
            return false;
        }
        header += count;
    }
    if (length > cursor->size - header) {
        return false;
    }
    *content = (der_cursor){cursor->data + header, length, cursor->strict};
    cursor->data += header + length;
    cursor->size -= header + length;
    return true;
}

static CFStringRef der_utf8(der_cursor content) {
    return CFStringCreateWithBytes(kCFAllocatorDefault, content.data, (CFIndex)content.size, kCFStringEncodingUTF8,
                                   false);
}

static CFTypeRef der_decode(uint8_t tag, der_cursor content, uint8_t dictionary_tag, size_t depth) {
    if (depth == 0) {
        return nullptr;
    }
    switch (tag) {
    case 0x01:
        if (content.size != 1 || (content.strict && content.data[0] != 0 && content.data[0] != 0xff)) {
            return nullptr;
        }
        return CFRetain(content.data[0] ? kCFBooleanTrue : kCFBooleanFalse);
    case 0x02: {
        if (content.size == 0 || content.size > 8) {
            return nullptr;
        }
        if (content.strict && content.size > 1 && ((content.data[0] == 0 && content.data[1] < 0x80) ||
                                                  (content.data[0] == 0xff && content.data[1] >= 0x80))) {
            return nullptr;
        }
        int64_t number = (int8_t)content.data[0];
        for (size_t index = 1; index < content.size; ++index) {
            number = (int64_t)((uint64_t)number << 8 | content.data[index]);
        }
        return CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &number);
    }
    case 0x0c:
        return der_utf8(content);
    case 0x30: {
        CFMutableArrayRef array = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
        while (content.size > 0) {
            uint8_t inner;
            der_cursor value;
            CFTypeRef element =
                der_read(&content, &inner, &value) ? der_decode(inner, value, dictionary_tag, depth - 1) : nullptr;
            if (element == nullptr) {
                CFRelease(array);
                return nullptr;
            }
            CFArrayAppendValue(array, element);
            CFRelease(element);
        }
        return array;
    }
    case DER_DICTIONARY_V0:
    case DER_DICTIONARY_V1: {
        if (tag != dictionary_tag) {
            return nullptr;
        }
        CFMutableDictionaryRef dictionary = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        while (content.size > 0) {
            uint8_t inner;
            der_cursor pair;
            der_cursor key;
            der_cursor value;
            uint8_t key_tag;
            uint8_t value_tag;
            if (!der_read(&content, &inner, &pair) || inner != 0x30 || !der_read(&pair, &key_tag, &key) ||
                key_tag != 0x0c || !der_read(&pair, &value_tag, &value) || pair.size != 0) {
                CFRelease(dictionary);
                return nullptr;
            }
            CFStringRef name = der_utf8(key);
            CFTypeRef element = nullptr;
            if (name != nullptr && (!content.strict || !CFDictionaryContainsKey(dictionary, name))) {
                element = der_decode(value_tag, value, dictionary_tag, depth - 1);
            }
            if (element == nullptr) {
                if (name != nullptr) {
                    CFRelease(name);
                }
                CFRelease(dictionary);
                return nullptr;
            }
            CFDictionarySetValue(dictionary, name, element);
            CFRelease(name);
            CFRelease(element);
        }
        return dictionary;
    }
    default:
        return nullptr;
    }
}

static bool der_metadata(der_cursor content, der_cursor *dictionary) {
    der_cursor version;
    uint8_t version_tag;
    uint8_t dictionary_tag;
    return der_read(&content, &version_tag, &version) && version_tag == 0x02 &&
           der_read(&content, &dictionary_tag, dictionary) && dictionary_tag == DER_DICTIONARY_V1 &&
           (!content.strict || (version.size == 1 && version.data[0] == 1 && content.size == 0));
}

CFDictionaryRef entitlements_from_der(const uint8_t *data, size_t size) {
    der_cursor cursor = {data, size, false};
    uint8_t tag;
    der_cursor content;
    der_cursor dictionary;
    if (!der_read(&cursor, &tag, &content) || tag != DER_ENTITLEMENTS_V1 || !der_metadata(content, &dictionary)) {
        return nullptr;
    }
    return der_decode(DER_DICTIONARY_V1, dictionary, DER_DICTIONARY_V1, SIZE_MAX);
}

CFTypeRef der_parse(const uint8_t *data, size_t size, bool raw) {
    der_cursor cursor = {data, size, true};
    uint8_t tag;
    der_cursor content;
    if (!der_read(&cursor, &tag, &content) || cursor.size != 0) {
        return nullptr;
    }
    if (tag == DER_ENTITLEMENTS_V1) {
        der_cursor dictionary;
        if (!der_metadata(content, &dictionary)) {
            return nullptr;
        }
        tag = raw ? 0x30 : DER_DICTIONARY_V1;
        if (!raw) {
            content = dictionary;
        }
    } else if (!raw && tag != DER_DICTIONARY_V0) {
        return nullptr;
    }
    return der_decode(tag, content, tag == DER_DICTIONARY_V0 ? DER_DICTIONARY_V0 : DER_DICTIONARY_V1, 128);
}

// MARK: - Display

static char *utf8(CFStringRef string) {
    CFIndex length = CFStringGetLength(string);
    CFIndex size = 0;
    CFStringGetBytes(string, CFRangeMake(0, length), kCFStringEncodingUTF8, 0, false, nullptr, 0, &size);
    char *text = malloc((size_t)size + 1);
    CFStringGetBytes(string, CFRangeMake(0, length), kCFStringEncodingUTF8, 0, false, (uint8_t *)text, size, nullptr);
    text[size] = '\0';
    return text;
}

typedef struct {
    char *name;
    CFTypeRef value;
} sorted_pair;

static int sorted_compare(const void *a, const void *b) {
    return strcmp(((const sorted_pair *)a)->name, ((const sorted_pair *)b)->name);
}

static sorted_pair *sorted_pairs(CFDictionaryRef dictionary, CFIndex *count) {
    *count = CFDictionaryGetCount(dictionary);
    const void **keys = calloc((size_t)*count + 1, sizeof(void *));
    const void **values = calloc((size_t)*count + 1, sizeof(void *));
    CFDictionaryGetKeysAndValues(dictionary, keys, values);
    sorted_pair *pairs = calloc((size_t)*count + 1, sizeof(sorted_pair));
    for (CFIndex index = 0; index < *count; ++index) {
        pairs[index].name = utf8(keys[index]);
        pairs[index].value = values[index];
    }
    qsort(pairs, (size_t)*count, sizeof(sorted_pair), sorted_compare);
    free(keys);
    free(values);
    return pairs;
}

static void indent(FILE *output, int depth) {
    for (int index = 0; index < depth; ++index) {
        fputc('\t', output);
    }
}

void entitlements_print_brackets(CFTypeRef value, int depth, FILE *output) {
    CFTypeID type = CFGetTypeID(value);
    indent(output, depth);
    if (type == CFDictionaryGetTypeID()) {
        fputs("[Dict]\n", output);
        CFIndex count;
        sorted_pair *pairs = sorted_pairs(value, &count);
        for (CFIndex index = 0; index < count; ++index) {
            indent(output, depth + 1);
            fprintf(output, "[Key] %s\n", pairs[index].name);
            indent(output, depth + 1);
            fputs("[Value]\n", output);
            entitlements_print_brackets(pairs[index].value, depth + 2, output);
            free(pairs[index].name);
        }
        free(pairs);
    } else if (type == CFArrayGetTypeID()) {
        fputs("[Array]\n", output);
        for (CFIndex index = 0, count = CFArrayGetCount(value); index < count; ++index) {
            entitlements_print_brackets(CFArrayGetValueAtIndex(value, index), depth + 1, output);
        }
    } else if (type == CFStringGetTypeID()) {
        char *text = utf8(value);
        fprintf(output, "[String] %s\n", text);
        free(text);
    } else if (type == CFBooleanGetTypeID()) {
        fprintf(output, "[Bool] %s\n", CFBooleanGetValue(value) ? "true" : "false");
    } else {
        int64_t number = 0;
        CFNumberGetValue(value, kCFNumberSInt64Type, &number);
        fprintf(output, "[Int] %lld\n", (long long)number);
    }
}

static void print_escaped(const char *text, FILE *output) {
    for (; *text != '\0'; ++text) {
        switch (*text) {
        case '&':
            fputs("&amp;", output);
            break;
        case '<':
            fputs("&lt;", output);
            break;
        case '>':
            fputs("&gt;", output);
            break;
        case '"':
            fputs("&quot;", output);
            break;
        case '\'':
            fputs("&apos;", output);
            break;
        default:
            fputc(*text, output);
            break;
        }
    }
}

static void print_xml_value(CFTypeRef value, FILE *output) {
    CFTypeID type = CFGetTypeID(value);
    if (type == CFDictionaryGetTypeID()) {
        fputs("<dict>", output);
        CFIndex count;
        sorted_pair *pairs = sorted_pairs(value, &count);
        for (CFIndex index = 0; index < count; ++index) {
            fputs("<key>", output);
            print_escaped(pairs[index].name, output);
            fputs("</key>", output);
            print_xml_value(pairs[index].value, output);
            free(pairs[index].name);
        }
        free(pairs);
        fputs("</dict>", output);
    } else if (type == CFArrayGetTypeID()) {
        fputs("<array>", output);
        for (CFIndex index = 0, count = CFArrayGetCount(value); index < count; ++index) {
            print_xml_value(CFArrayGetValueAtIndex(value, index), output);
        }
        fputs("</array>", output);
    } else if (type == CFStringGetTypeID()) {
        char *text = utf8(value);
        fputs("<string>", output);
        print_escaped(text, output);
        fputs("</string>", output);
        free(text);
    } else if (type == CFBooleanGetTypeID()) {
        fputs(CFBooleanGetValue(value) ? "<true/>" : "<false/>", output);
    } else {
        int64_t number = 0;
        CFNumberGetValue(value, kCFNumberSInt64Type, &number);
        fprintf(output, "<integer>%lld</integer>", (long long)number);
    }
}

void entitlements_print_xml(CFDictionaryRef entitlements, FILE *output) {
    fputs("<?xml version=\"1.0\" encoding=\"UTF-8\"?><!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
          "\"https://www.apple.com/DTDs/PropertyList-1.0.dtd\"><plist version=\"1.0\">",
          output);
    print_xml_value(entitlements, output);
    fputs("</plist>\n", output);
}
