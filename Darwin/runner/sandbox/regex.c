#include "runner/sandbox/regex.h"

#include "shared/allocation.h"

#include <limits.h>
#include <stdint.h>
#include <string.h>

typedef enum : uint8_t {
    STEP_CHARACTER,
    // Goes on at both targets, which are relative to the step.
    STEP_SPLIT,
    STEP_START,
    STEP_END,
    STEP_MATCH,
} step_kind;

typedef struct {
    step_kind kind;
    int32_t targets[2];
    uint32_t characters[8];
} step;

struct darwin_regex {
    step *steps;
    size_t count;
    size_t capacity;
};

enum : size_t { STEPS_MAX = 1 << 16 };

typedef struct {
    const char *cursor;
    darwin_regex *regex;
    unsigned depth;
    bool failed;
} regex_parser;

static void insert(regex_parser *parser, size_t index, const step *added, size_t count) {
    darwin_regex *regex = parser->regex;
    if (parser->failed || regex->count + count > STEPS_MAX) {
        parser->failed = true;
        return;
    }
    if (regex->count + count > regex->capacity) {
        size_t capacity = (regex->count + count) * 2;
        step *grown = runtime_realloc(regex->steps, capacity * sizeof(*grown));
        if (!grown) {
            parser->failed = true;
            return;
        }
        regex->steps = grown;
        regex->capacity = capacity;
    }
    memmove(regex->steps + index + count, regex->steps + index, (regex->count - index) * sizeof(step));
    memcpy(regex->steps + index, added, count * sizeof(step));
    regex->count += count;
}

static void append(regex_parser *parser, step added) {
    insert(parser, parser->regex->count, &added, 1);
}

static step split(size_t first, size_t second) {
    return (step){.kind = STEP_SPLIT, .targets = {(int32_t)first, (int32_t)second}};
}

static void step_add(step *step, unsigned char character) {
    step->characters[character / 32] |= 1u << character % 32;
}

static bool step_takes(const step *step, unsigned char character) {
    return step->characters[character / 32] >> character % 32 & 1;
}

static bool class_has(const char *name, size_t length, unsigned char character) {
    bool upper = character >= 'A' && character <= 'Z', lower = character >= 'a' && character <= 'z';
    bool digit = character >= '0' && character <= '9', graph = character > ' ' && character < 0x7f;

    const struct {
        const char *name;
        bool has;
    } classes[] = {
        {"alnum", upper || lower || digit},
        {"alpha", upper || lower},
        {"blank", character == ' ' || character == '\t'},
        {"cntrl", character < ' ' || character == 0x7f},
        {"digit", digit},
        {"graph", graph},
        {"lower", lower},
        {"print", graph || character == ' '},
        {"punct", graph && !upper && !lower && !digit},
        {"space", character == ' ' || (character >= '\t' && character <= '\r')},
        {"upper", upper},
        {"xdigit", digit || (character >= 'A' && character <= 'F') || (character >= 'a' && character <= 'f')},
    };

    for (size_t index = 0; index < sizeof(classes) / sizeof(*classes); ++index) {
        if (strlen(classes[index].name) == length && memcmp(classes[index].name, name, length) == 0) {
            return classes[index].has;
        }
    }
    return false;
}

// What follows "[", with the "]".
static void parse_bracket(regex_parser *parser) {
    step set = {.kind = STEP_CHARACTER};
    bool inverted = *parser->cursor == '^';
    parser->cursor += inverted;
    for (bool first = true; first || *parser->cursor != ']'; first = false) {
        const char *cursor = parser->cursor;
        if (*cursor == '\0') {
            parser->failed = true;
            return;
        }
        if (*cursor == '[' && (cursor[1] == ':' || cursor[1] == '=' || cursor[1] == '.')) {
            const char end[] = {cursor[1], ']', '\0'};
            const char *name = cursor + 2;
            const char *close = strstr(name, end);
            size_t length = close ? (size_t)(close - name) : 0;
            if (length == 0 || (cursor[1] != ':' && length != 1)) {
                parser->failed = true;
                return;
            }
            parser->cursor = close + 2;
            if (cursor[1] != ':') {
                step_add(&set, (unsigned char)*name);
                continue;
            }
            for (unsigned character = 1; character <= UCHAR_MAX; ++character) {
                if (class_has(name, length, (unsigned char)character)) {
                    step_add(&set, (unsigned char)character);
                }
            }
            continue;
        }
        unsigned low = (unsigned char)*cursor, high = low;
        ++parser->cursor;
        if (cursor[1] == '-' && cursor[2] != ']' && cursor[2] != '\0') {
            high = (unsigned char)cursor[2];
            parser->cursor += 2;
        }
        if (high < low) {
            parser->failed = true;
            return;
        }
        for (unsigned character = low; character <= high; ++character) {
            step_add(&set, (unsigned char)character);
        }
    }
    ++parser->cursor;
    for (size_t index = 0; inverted && index < sizeof(set.characters) / sizeof(*set.characters); ++index) {
        set.characters[index] = ~set.characters[index];
    }
    append(parser, set);
}

static void parse_alternatives(regex_parser *parser);

// Returns false for something that no repetition may follow.
static bool parse_atom(regex_parser *parser) {
    char character = *parser->cursor++;
    step single = {.kind = STEP_CHARACTER};
    switch (character) {
    case '(':
        // Limits the recursion.
        if (++parser->depth > RE_DUP_MAX) {
            parser->failed = true;
            return false;
        }
        parse_alternatives(parser);
        --parser->depth;
        parser->failed |= *parser->cursor != ')';
        ++parser->cursor;
        return true;
    case '[':
        parse_bracket(parser);
        return true;
    case '^':
    case '$':
        append(parser, (step){.kind = character == '^' ? STEP_START : STEP_END});
        return false;
    case '*':
    case '+':
    case '?':
        parser->failed = true;
        return false;
    case '.':
        memset(single.characters, UCHAR_MAX, sizeof(single.characters));
        break;
    case '\\':
        character = *parser->cursor++;
        if (character == '\0') {
            parser->failed = true;
            return false;
        }
        [[fallthrough]];
    default:
        step_add(&single, (unsigned char)character);
    }
    append(parser, single);
    return true;
}

static unsigned parse_count(regex_parser *parser) {
    unsigned count = 0;
    while (*parser->cursor >= '0' && *parser->cursor <= '9') {
        count = count * 10 + (unsigned)(*parser->cursor++ - '0');
        if (count > RE_DUP_MAX) {
            parser->failed = true;
            return 0;
        }
    }
    return count;
}

// Repeats the steps from `start` on. Nothing limits it with a `maximum` of UINT_MAX.
static void repeat(regex_parser *parser, size_t start, unsigned minimum, unsigned maximum) {
    darwin_regex *regex = parser->regex;
    size_t length = regex->count - start;
    step *body = runtime_malloc((length + 1) * sizeof(*body));
    if (!body || parser->failed) {
        parser->failed = true;
        runtime_free(body);
        return;
    }
    memcpy(body, regex->steps + start, length * sizeof(*body));
    regex->count = start;
    for (unsigned index = 0; index < minimum && !parser->failed; ++index) {
        insert(parser, regex->count, body, length);
    }
    if (maximum == UINT_MAX) {
        append(parser, split(1, length + 2));
        insert(parser, regex->count, body, length);
        step back = split(0, 0);
        back.targets[0] = back.targets[1] = -(int32_t)(length + 1);
        append(parser, back);
    } else {
        for (unsigned index = minimum; index < maximum && !parser->failed; ++index) {
            append(parser, split(1, length + 1));
            insert(parser, regex->count, body, length);
        }
    }
    runtime_free(body);
}

static void parse_sequence(regex_parser *parser) {
    while (!parser->failed && *parser->cursor != '\0' && *parser->cursor != '|' &&
           (*parser->cursor != ')' || parser->depth == 0)) {
        size_t start = parser->regex->count;
        bool repeatable = parse_atom(parser);
        while (repeatable && !parser->failed) {
            char operator = *parser->cursor;
            if (operator == '*' || operator == '+') {
                ++parser->cursor;
                repeat(parser, start, operator == '+', UINT_MAX);
            } else if (operator == '?') {
                ++parser->cursor;
                repeat(parser, start, 0, 1);
            } else if (operator == '{' && parser->cursor[1] >= '0' && parser->cursor[1] <= '9') {
                ++parser->cursor;
                unsigned minimum = parse_count(parser), maximum = minimum;
                if (*parser->cursor == ',') {
                    ++parser->cursor;
                    maximum = *parser->cursor == '}' ? UINT_MAX : parse_count(parser);
                }
                parser->failed |= *parser->cursor++ != '}' || maximum < minimum;
                if (!parser->failed) {
                    repeat(parser, start, minimum, maximum);
                }
            } else {
                break;
            }
        }
    }
}

static void parse_alternatives(regex_parser *parser) {
    size_t start = parser->regex->count;
    parse_sequence(parser);
    while (!parser->failed && *parser->cursor == '|') {
        ++parser->cursor;
        step fork = split(1, parser->regex->count - start + 2);
        insert(parser, start, &fork, 1);
        size_t end = parser->regex->count;
        append(parser, split(0, 0));
        parse_sequence(parser);
        if (!parser->failed) {
            size_t length = parser->regex->count - end;
            parser->regex->steps[end] = split(length, length);
        }
    }
}

darwin_regex *darwin_regex_compile(const char *pattern) {
    darwin_regex *regex = runtime_calloc(1, sizeof(*regex));
    if (!regex) {
        return nullptr;
    }
    regex_parser parser = {.cursor = pattern, .regex = regex};
    parse_alternatives(&parser);
    append(&parser, (step){.kind = STEP_MATCH});
    if (parser.failed) {
        darwin_regex_free(regex);
        return nullptr;
    }
    return regex;
}

void darwin_regex_free(darwin_regex *regex) {
    if (regex) {
        runtime_free(regex->steps);
        runtime_free(regex);
    }
}

bool darwin_regex_matches(const darwin_regex *regex, const char *text) {
    // The steps that wait for a character at one position, those for the next one, and the ones left to look at.
    uint32_t *memory = runtime_malloc(regex->count * 5 * sizeof(*memory));
    if (!memory) {
        return false;
    }
    uint32_t *current = memory, *next = memory + regex->count, *pending = memory + 2 * regex->count;
    size_t *seen = runtime_calloc(regex->count, sizeof(*seen));
    size_t waiting = 0;
    bool matches = false;
    for (size_t position = 0; seen && !matches; ++position) {
        // The expression can start at every position.
        size_t left = 0, taken = 0;
        pending[left++] = 0;
        for (size_t index = 0; index < waiting; ++index) {
            pending[left++] = current[index];
        }
        while (left && !matches) {
            uint32_t index = pending[--left];
            const step *step = &regex->steps[index];
            if (seen[index] == position + 1) {
                continue;
            }
            seen[index] = position + 1;
            switch (step->kind) {
            case STEP_CHARACTER:
                if (text[position] != '\0' && step_takes(step, (unsigned char)text[position])) {
                    next[taken++] = index + 1;
                }
                break;
            case STEP_SPLIT:
                pending[left++] = (uint32_t)((int32_t)index + step->targets[0]);
                pending[left++] = (uint32_t)((int32_t)index + step->targets[1]);
                break;
            case STEP_START:
            case STEP_END:
                if (step->kind == STEP_START ? position == 0 : text[position] == '\0') {
                    pending[left++] = index + 1;
                }
                break;
            case STEP_MATCH:
                matches = true;
                break;
            }
        }
        if (text[position] == '\0') {
            break;
        }
        uint32_t *previous = current;
        current = next;
        next = previous;
        waiting = taken;
    }
    runtime_free(seen);
    runtime_free(memory);
    return matches;
}
