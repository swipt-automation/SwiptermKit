#include "darwin_internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <regex.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// The part of Seatbelt that the runtime enforces: the file write operations of SBPL profiles. Every other operation is
// allowed, so a profile limits where a process may write and nothing else.

// MARK: - Profiles

typedef enum {
    FILTER_LITERAL,
    FILTER_SUBPATH,
    FILTER_PREFIX,
    FILTER_REGEX,
    FILTER_ANY,
    FILTER_ALL,
    FILTER_NOT,
    // A filter on something other than the path, such as a vnode type or a Mach service.
    FILTER_OTHER,
} filter_kind;

typedef struct filter {
    filter_kind kind;
    char *path;
    regex_t regex;
    struct filter **children;
    size_t count;
} filter;

typedef struct {
    bool allow;
    char *operation;
    // nullptr when the rule applies to every path.
    filter *filter;
} rule;

typedef struct darwin_sandbox darwin_sandbox;
static _Atomic(darwin_sandbox *) active;

struct darwin_sandbox {
    char *profile;
    rule *rules;
    size_t count;
    // A profile applied earlier, which keeps restricting the process.
    darwin_sandbox *outer;
};

static void filter_free(filter *filter) {
    if (filter == nullptr) {
        return;
    }
    for (size_t index = 0; index < filter->count; ++index) {
        filter_free(filter->children[index]);
    }
    if (filter->kind == FILTER_REGEX) {
        regfree(&filter->regex);
    }
    free(filter->children);
    free(filter->path);
    free(filter);
}

static void sandbox_free(darwin_sandbox *sandbox) {
    if (sandbox == nullptr) {
        return;
    }
    for (size_t index = 0; index < sandbox->count; ++index) {
        free(sandbox->rules[index].operation);
        // Rules of one form share their filter, which the first of them owns.
        if (index == 0 || sandbox->rules[index].filter != sandbox->rules[index - 1].filter) {
            filter_free(sandbox->rules[index].filter);
        }
    }
    free(sandbox->profile);
    free(sandbox->rules);
    sandbox_free(sandbox->outer);
    free(sandbox);
}

// MARK: - Parsing

typedef enum {
    NODE_LIST,
    NODE_SYMBOL,
    NODE_STRING,
} node_kind;

typedef struct node {
    node_kind kind;
    char *text;
    struct node **items;
    size_t count;
} node;

typedef struct {
    const char *cursor;
    const char *const *parameters;
    char *error;
} parser;

static void node_free(node *node) {
    if (node == nullptr) {
        return;
    }
    for (size_t index = 0; index < node->count; ++index) {
        node_free(node->items[index]);
    }
    free(node->items);
    free(node->text);
    free(node);
}

static void parse_fail(parser *parser, const char *format, ...) {
    if (parser->error != nullptr) {
        return;
    }
    va_list arguments;
    va_start(arguments, format);
    if (vasprintf(&parser->error, format, arguments) < 0) {
        parser->error = strdup("invalid profile");
    }
    va_end(arguments);
}

static void skip_space(parser *parser) {
    for (;;) {
        while (isspace((unsigned char)*parser->cursor)) {
            ++parser->cursor;
        }
        if (*parser->cursor != ';') {
            return;
        }
        while (*parser->cursor != '\0' && *parser->cursor != '\n') {
            ++parser->cursor;
        }
    }
}

static node *node_create(node_kind kind, char *text) {
    node *created = calloc(1, sizeof(*created));
    created->kind = kind;
    created->text = text;
    return created;
}

// A "string" with backslash escapes, or a #"string" whose backslashes are literal, as SBPL writes regular expressions.
static node *parse_string(parser *parser, bool raw) {
    size_t capacity = 64;
    size_t length = 0;
    char *text = malloc(capacity);
    for (;;) {
        char character = *parser->cursor++;
        if (character == '\0') {
            free(text);
            parse_fail(parser, "unterminated string");
            return nullptr;
        }
        if (character == '"') {
            break;
        }
        if (character == '\\' && !raw) {
            character = *parser->cursor++;
            if (character == '\0') {
                free(text);
                parse_fail(parser, "unterminated string");
                return nullptr;
            }
            character = character == 'n' ? '\n' : character == 't' ? '\t' : character;
        }
        if (length + 2 > capacity) {
            capacity *= 2;
            text = realloc(text, capacity);
        }
        text[length++] = character;
    }
    text[length] = '\0';
    return node_create(NODE_STRING, text);
}

static node *parse_node(parser *parser) {
    skip_space(parser);
    char character = *parser->cursor;
    if (character == '\0') {
        parse_fail(parser, "unexpected end of profile");
        return nullptr;
    }
    if (character == ')') {
        parse_fail(parser, "unexpected )");
        return nullptr;
    }
    if (character == '(') {
        ++parser->cursor;
        node *list = node_create(NODE_LIST, nullptr);
        for (;;) {
            skip_space(parser);
            if (*parser->cursor == ')') {
                ++parser->cursor;
                return list;
            }
            node *item = parse_node(parser);
            if (item == nullptr) {
                node_free(list);
                return nullptr;
            }
            list->items = realloc(list->items, (list->count + 1) * sizeof(node *));
            list->items[list->count++] = item;
        }
    }
    if (character == '"') {
        ++parser->cursor;
        return parse_string(parser, false);
    }
    if (character == '#' && parser->cursor[1] == '"') {
        parser->cursor += 2;
        return parse_string(parser, true);
    }
    const char *start = parser->cursor;
    while (*parser->cursor != '\0' && !isspace((unsigned char)*parser->cursor) && *parser->cursor != '(' &&
           *parser->cursor != ')' && *parser->cursor != ';') {
        ++parser->cursor;
    }
    return node_create(NODE_SYMBOL, strndup(start, (size_t)(parser->cursor - start)));
}

static bool node_is(const node *node, const char *symbol) {
    return node->kind == NODE_SYMBOL && strcmp(node->text, symbol) == 0;
}

static bool list_headed(const node *node, const char *symbol) {
    return node->kind == NODE_LIST && node->count > 0 && node_is(node->items[0], symbol);
}

// Evaluates a string expression: a literal, (param "NAME") or (string-append ...).
static char *evaluate_string(parser *parser, const node *expression) {
    if (expression->kind == NODE_STRING) {
        return strdup(expression->text);
    }
    if (list_headed(expression, "param") && expression->count == 2 && expression->items[1]->kind == NODE_STRING) {
        const char *name = expression->items[1]->text;
        for (const char *const *parameter = parser->parameters; parameter != nullptr && parameter[0] != nullptr;
             parameter += 2) {
            if (strcmp(parameter[0], name) == 0) {
                return strdup(parameter[1] == nullptr ? "" : parameter[1]);
            }
        }
        parse_fail(parser, "undefined parameter %s", name);
        return nullptr;
    }
    if (list_headed(expression, "string-append")) {
        char *joined = strdup("");
        for (size_t index = 1; index < expression->count; ++index) {
            char *part = evaluate_string(parser, expression->items[index]);
            if (part == nullptr) {
                free(joined);
                return nullptr;
            }
            char *next;
            asprintf(&next, "%s%s", joined, part);
            free(joined);
            free(part);
            joined = next;
        }
        return joined;
    }
    parse_fail(parser, "expected a string");
    return nullptr;
}

static filter *filter_create(filter_kind kind) {
    filter *created = calloc(1, sizeof(*created));
    created->kind = kind;
    return created;
}

static void filter_add(filter *parent, filter *child) {
    parent->children = realloc(parent->children, (parent->count + 1) * sizeof(filter *));
    parent->children[parent->count++] = child;
}

static filter *parse_filter(parser *parser, const node *expression);

// The filters of `expression` from `first` on, which a path matches by matching any of them.
static filter *parse_filters(parser *parser, const node *expression, size_t first, filter_kind kind) {
    filter *combined = filter_create(kind);
    for (size_t index = first; index < expression->count; ++index) {
        filter *child = parse_filter(parser, expression->items[index]);
        if (child == nullptr) {
            filter_free(combined);
            return nullptr;
        }
        filter_add(combined, child);
    }
    return combined;
}

static filter *parse_single_path(parser *parser, const node *item, filter_kind kind) {
    char *path = evaluate_string(parser, item);
    if (path == nullptr) {
        return nullptr;
    }
    size_t length = strlen(path);
    while (kind == FILTER_SUBPATH && length > 1 && path[length - 1] == '/') {
        path[--length] = '\0';
    }
    filter *created = filter_create(kind);
    created->path = path;
    return created;
}

static filter *parse_path_filter(parser *parser, const node *expression, filter_kind kind) {
    if (expression->count < 2) {
        parse_fail(parser, "%s needs a path", expression->items[0]->text);
        return nullptr;
    }
    if (expression->count == 2) {
        return parse_single_path(parser, expression->items[1], kind);
    }
    filter *any = filter_create(FILTER_ANY);
    for (size_t index = 1; index < expression->count; ++index) {
        filter *created = parse_single_path(parser, expression->items[index], kind);
        if (created == nullptr) {
            filter_free(any);
            return nullptr;
        }
        filter_add(any, created);
    }
    return any;
}

static filter *parse_regex(parser *parser, const node *expression) {
    filter *any = filter_create(FILTER_ANY);
    for (size_t index = 1; index < expression->count; ++index) {
        char *pattern = evaluate_string(parser, expression->items[index]);
        if (pattern == nullptr) {
            filter_free(any);
            return nullptr;
        }
        filter *created = filter_create(FILTER_REGEX);
        int error = regcomp(&created->regex, pattern, REG_EXTENDED | REG_NOSUB);
        if (error != 0) {
            parse_fail(parser, "invalid regular expression %s", pattern);
            free(pattern);
            free(created);
            filter_free(any);
            return nullptr;
        }
        created->path = pattern;
        filter_add(any, created);
    }
    return any;
}

static filter *parse_filter(parser *parser, const node *expression) {
    if (expression->kind != NODE_LIST || expression->count == 0 || expression->items[0]->kind != NODE_SYMBOL) {
        parse_fail(parser, "expected a filter");
        return nullptr;
    }
    const char *name = expression->items[0]->text;
    if (strcmp(name, "literal") == 0 || strcmp(name, "path") == 0) {
        return parse_path_filter(parser, expression, FILTER_LITERAL);
    }
    if (strcmp(name, "subpath") == 0) {
        return parse_path_filter(parser, expression, FILTER_SUBPATH);
    }
    if (strcmp(name, "prefix") == 0 || strcmp(name, "path-prefix") == 0) {
        return parse_path_filter(parser, expression, FILTER_PREFIX);
    }
    if (strcmp(name, "regex") == 0 || strcmp(name, "path-regex") == 0) {
        return parse_regex(parser, expression);
    }
    if (strcmp(name, "require-any") == 0) {
        return parse_filters(parser, expression, 1, FILTER_ANY);
    }
    if (strcmp(name, "require-all") == 0) {
        return parse_filters(parser, expression, 1, FILTER_ALL);
    }
    if (strcmp(name, "require-not") == 0) {
        if (expression->count != 2) {
            parse_fail(parser, "require-not takes one filter");
            return nullptr;
        }
        return parse_filters(parser, expression, 1, FILTER_NOT);
    }
    return filter_create(FILTER_OTHER);
}

static void sandbox_add(darwin_sandbox *sandbox, bool allow, const char *operation, filter *filter) {
    sandbox->rules = realloc(sandbox->rules, (sandbox->count + 1) * sizeof(rule));
    sandbox->rules[sandbox->count++] = (rule){.allow = allow, .operation = strdup(operation), .filter = filter};
}

static bool operation_relevant(const char *rule_operation) {
    if (strcmp(rule_operation, "default") == 0 || strncmp(rule_operation, "file-write", 10) == 0) {
        return true;
    }
    size_t length = strlen(rule_operation);
    return length > 0 && rule_operation[length - 1] == '*' && length - 1 <= 10 &&
           strncmp("file-write", rule_operation, length - 1) == 0;
}

// (allow|deny operation... filter... (with modifier...)): several filters match a path that matches any of them.
static bool parse_rule(parser *parser, darwin_sandbox *sandbox, const node *form, bool allow) {
    size_t index = 1;
    size_t first_operation = index;
    bool relevant = false;
    while (index < form->count && form->items[index]->kind == NODE_SYMBOL) {
        relevant |= operation_relevant(form->items[index]->text);
        ++index;
    }
    if (index == first_operation) {
        parse_fail(parser, "%s needs an operation", allow ? "allow" : "deny");
        return false;
    }
    if (!relevant) {
        return true;
    }
    size_t operation_end = index;
    filter *filters = filter_create(FILTER_ANY);
    for (; index < form->count; ++index) {
        const node *item = form->items[index];
        if (list_headed(item, "with")) {
            continue;
        }
        filter *child = parse_filter(parser, item);
        if (child == nullptr) {
            filter_free(filters);
            return false;
        }
        filter_add(filters, child);
    }
    if (filters->count == 0) {
        filter_free(filters);
        filters = nullptr;
    }
    for (index = first_operation; index < operation_end; ++index) {
        if (operation_relevant(form->items[index]->text)) {
            sandbox_add(sandbox, allow, form->items[index]->text, filters);
        }
    }
    return true;
}

static darwin_sandbox *compile(const char *profile, const char *const *parameters, char **error) {
    parser parser = {.cursor = profile, .parameters = parameters};
    darwin_sandbox *sandbox = calloc(1, sizeof(*sandbox));
    for (;;) {
        skip_space(&parser);
        if (*parser.cursor == '\0') {
            break;
        }
        node *form = parse_node(&parser);
        if (form == nullptr) {
            break;
        }
        bool parsed = true;
        if (list_headed(form, "allow") || list_headed(form, "deny")) {
            parsed = parse_rule(&parser, sandbox, form, node_is(form->items[0], "allow"));
        } else if (form->kind != NODE_LIST) {
            parse_fail(&parser, "expected a form");
            parsed = false;
        }
        node_free(form);
        if (!parsed) {
            break;
        }
    }
    if (parser.error != nullptr) {
        sandbox_free(sandbox);
        *error = parser.error;
        return nullptr;
    }
    return sandbox;
}

// The profiles of sandbox_init(3)'s SANDBOX_NAMED, as far as they restrict writes.
static const struct {
    const char *name;
    const char *profile;
} named_profiles[] = {
    {"no-internet", "(version 1) (allow default)"},
    {"no-network", "(version 1) (allow default)"},
    {"no-write", "(version 1) (allow default) (deny file-write*)"},
    {"no-write-except-temporary", "(version 1) (allow default) (deny file-write*) "
                                  "(allow file-write* (subpath \"/private/tmp\") (subpath \"/private/var/tmp\") "
                                  "(regex #\"^/private/var/folders/[^/]+/[^/]+/(C|T)/\"))"},
    {"pure-computation", "(version 1) (allow default) (deny file-write*)"},
};

// MARK: - Evaluation

static bool filter_matches(const filter *filter, const char *path) {
    switch (filter->kind) {
    case FILTER_LITERAL:
        return strcmp(path, filter->path) == 0;
    case FILTER_SUBPATH: {
        size_t length = strlen(filter->path);
        return strcmp(filter->path, "/") == 0 ||
               (strncmp(path, filter->path, length) == 0 && (path[length] == '\0' || path[length] == '/'));
    }
    case FILTER_PREFIX:
        return strncmp(path, filter->path, strlen(filter->path)) == 0;
    case FILTER_REGEX:
        return regexec(&filter->regex, path, 0, nullptr, 0) == 0;
    case FILTER_ANY:
        for (size_t index = 0; index < filter->count; ++index) {
            if (filter_matches(filter->children[index], path)) {
                return true;
            }
        }
        return false;
    case FILTER_ALL:
        for (size_t index = 0; index < filter->count; ++index) {
            if (!filter_matches(filter->children[index], path)) {
                return false;
            }
        }
        return true;
    case FILTER_NOT:
        return !filter_matches(filter->children[0], path);
    case FILTER_OTHER:
        return false;
    }
    return false;
}

// How far the operation of a rule is from `operation`: 0 when it names it, more for wildcards that cover it, SIZE_MAX
// when it does not apply.
static size_t operation_distance(const char *rule_operation, const char *operation) {
    if (strcmp(rule_operation, operation) == 0) {
        return 0;
    }
    if (strcmp(rule_operation, "default") == 0) {
        return SIZE_MAX / 2;
    }
    size_t length = strlen(rule_operation);
    if (length > 0 && rule_operation[length - 1] == '*' && strncmp(operation, rule_operation, length - 1) == 0) {
        return strlen(operation) - (length - 1) + 1;
    }
    return SIZE_MAX;
}

// Seatbelt decides an operation with the rules that name it, falling back to the wildcards that cover it from the
// narrowest, and then to the default. At each of these steps the last rule whose filter matches decides, and only
// then the last rule without a filter. An operation that no rule decides is denied.
static bool sandbox_allows(const darwin_sandbox *sandbox, const char *operation, const char *path) {
    for (; sandbox != nullptr; sandbox = sandbox->outer) {
        size_t best = SIZE_MAX;
        bool allow = false;
        for (size_t index = sandbox->count; index-- > 0;) {
            const rule *entry = &sandbox->rules[index];
            size_t distance = operation_distance(entry->operation, operation);
            if (distance == SIZE_MAX) {
                continue;
            }
            size_t rank = distance * 2 + (entry->filter == nullptr ? 1 : 0);
            if (rank < best && (entry->filter == nullptr || filter_matches(entry->filter, path))) {
                best = rank;
                allow = entry->allow;
            }
        }
        if (!allow) {
            return false;
        }
    }
    return true;
}

bool darwin_sandbox_permits(const char *operation, const char *guest) {
    darwin_sandbox *sandbox = atomic_load_explicit(&active, memory_order_acquire);
    if (sandbox == nullptr || sandbox_allows(sandbox, operation, guest[0] == '\0' ? "/" : guest)) {
        return true;
    }
    errno = EPERM;
    return false;
}

// MARK: - libSystem

enum : uint64_t {
    SANDBOX_NAMED = 0x0001,
    SANDBOX_NAMED_BUILTIN = 0x0002,
    SANDBOX_NAMED_EXTERNAL = 0x0003,
    SANDBOX_NAMED_KERNEL = 0x0004,
    SANDBOX_NAMED_MASK = 0x000f,
};

enum : int {
    SANDBOX_FILTER_PATH = 1,
    SANDBOX_FILTER_TYPE_MASK = 0xffff,
};

static void error_set(char **errorbuf, const char *message) {
    if (errorbuf != nullptr) {
        *errorbuf = strdup(message);
    }
}

static char *read_guest_profile(const char *guest_path) {
    int fd = shim_open(guest_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return nullptr;
    }
    struct stat info;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0) {
        int saved = errno ? errno : EINVAL;
        close(fd);
        errno = saved;
        return nullptr;
    }
    size_t size = (size_t)info.st_size;
    char *content = malloc(size + 1);
    if (content == nullptr) {
        close(fd);
        errno = ENOMEM;
        return nullptr;
    }
    size_t offset = 0;
    while (offset < size) {
        ssize_t count = read(fd, content + offset, size - offset);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            int saved = errno;
            free(content);
            close(fd);
            errno = saved;
            return nullptr;
        }
        if (count == 0) {
            break;
        }
        offset += (size_t)count;
    }
    close(fd);
    content[offset] = '\0';
    return content;
}

static const char *lookup_named_profile(const char *profile, char **allocated) {
    for (size_t index = 0; index < sizeof(named_profiles) / sizeof(named_profiles[0]); ++index) {
        if (strcmp(profile, named_profiles[index].name) == 0) {
            return named_profiles[index].profile;
        }
    }
    static const char *const directories[] = {"/System/Library/Sandbox/Profiles", "/usr/share/sandbox"};
    bool has_extension = strlen(profile) > 3 && strcmp(profile + strlen(profile) - 3, ".sb") == 0;
    for (size_t index = 0; index < sizeof(directories) / sizeof(directories[0]); ++index) {
        char candidate[DARWIN_PATH_MAX];
        if (snprintf(candidate, sizeof(candidate), "%s/%s%s", directories[index], profile,
                     has_extension ? "" : ".sb") < (int)sizeof(candidate)) {
            *allocated = read_guest_profile(candidate);
            if (*allocated != nullptr) {
                return *allocated;
            }
        }
    }
    return "(version 1) (allow default)";
}

int shim_sandbox_init_with_parameters(const char *profile, uint64_t flags, const char *const parameters[],
                                      char **errorbuf) {
    if (errorbuf != nullptr) {
        *errorbuf = nullptr;
    }
    char *loaded = nullptr;
    const char *source = profile;
    uint64_t kind = flags & SANDBOX_NAMED_MASK;
    if (kind == SANDBOX_NAMED || kind == SANDBOX_NAMED_BUILTIN || kind == SANDBOX_NAMED_KERNEL) {
        source = lookup_named_profile(profile, &loaded);
    } else if (kind == SANDBOX_NAMED_EXTERNAL) {
        if (strchr(profile, '/') != nullptr) {
            loaded = read_guest_profile(profile);
            if (loaded == nullptr) {
                int saved = errno;
                error_set(errorbuf, strerror(saved));
                errno = saved;
                return -1;
            }
            source = loaded;
        } else {
            source = lookup_named_profile(profile, &loaded);
        }
    } else if (kind != 0) {
        error_set(errorbuf, "unsupported profile source");
        errno = EINVAL;
        return -1;
    }
    char *error = nullptr;
    darwin_sandbox *sandbox = compile(source, parameters, &error);
    if (sandbox == nullptr) {
        free(loaded);
        if (errorbuf != nullptr) {
            *errorbuf = error;
        } else {
            free(error);
        }
        errno = EINVAL;
        return -1;
    }
    size_t count = 0;
    while (parameters != nullptr && parameters[count] != nullptr) {
        ++count;
    }
    size_t length;
    FILE *stream = open_memstream(&sandbox->profile, &length);
    if (!stream) {
        free(loaded);
        sandbox_free(sandbox);
        return -1;
    }
    pthread_mutex_lock(&darwin_locks.exec);
    sandbox->outer = atomic_load(&active);
    if (sandbox->outer) {
        fputs(sandbox->outer->profile, stream);
    }
    fprintf(stream, "%zu:%zu:%s", count, strlen(source), source);
    free(loaded);
    for (size_t i = 0; i < count; ++i) {
        fprintf(stream, "%zu:%s", strlen(parameters[i]), parameters[i]);
    }
    darwin_program program = {};
    int code = fclose(stream) == 0 ? darwin_program_read(&darwin_runtime, darwin_self, &program) : errno;
    if (!code) {
        program.sandbox = sandbox->profile;
        code = darwin_program_write(&darwin_runtime, darwin_self, &program);
        darwin_program_free(&program);
    }
    if (!code) {
        atomic_store(&active, sandbox);
    }
    pthread_mutex_unlock(&darwin_locks.exec);
    if (code) {
        sandbox->outer = nullptr;
        sandbox_free(sandbox);
        error_set(errorbuf, strerror(code));
        errno = code;
        return -1;
    }
    return 0;
}
DARWIN_SHIM(sandbox_init_with_parameters)

static size_t read_size(const char **cursor) {
    char *end;
    size_t size = strtoul(*cursor, &end, 10);
    *cursor = end + 1;
    return size;
}

static char *read_text(const char **cursor) {
    size_t length = read_size(cursor);
    const char *text = *cursor;
    *cursor += length;
    return strndup(text, length);
}

static darwin_sandbox *decode(const char *profile) {
    const char *cursor = profile;
    darwin_sandbox *sandbox = nullptr;
    while (*cursor != '\0') {
        size_t count = read_size(&cursor);
        char *source = read_text(&cursor);
        char **parameters = calloc(count + 1, sizeof(char *));
        for (size_t i = 0; i < count; ++i) {
            parameters[i] = read_text(&cursor);
        }
        char *error = nullptr;
        darwin_sandbox *next = compile(source, (const char *const *)parameters, &error);
        free(source);
        for (size_t i = 0; i < count; ++i) {
            free(parameters[i]);
        }
        free(parameters);
        if (next == nullptr) {
            free(error);
            sandbox_free(sandbox);
            return nullptr;
        }
        next->outer = sandbox;
        sandbox = next;
    }
    if (sandbox != nullptr) {
        sandbox->profile = strdup(profile);
    }
    return sandbox;
}

int darwin_sandbox_load(const char *profile) {
    if (profile == nullptr) {
        return 0;
    }
    darwin_sandbox *sandbox = decode(profile);
    if (sandbox == nullptr) {
        return EINVAL;
    }
    atomic_store(&active, sandbox);
    return 0;
}

const char *darwin_sandbox_profile(void) {
    const darwin_sandbox *sandbox = atomic_load(&active);
    return sandbox == nullptr ? nullptr : sandbox->profile;
}

int shim_sandbox_init(const char *profile, uint64_t flags, char **errorbuf) {
    return shim_sandbox_init_with_parameters(profile, flags, nullptr, errorbuf);
}
DARWIN_SHIM(sandbox_init)

void shim_sandbox_free_error(char *errorbuf) {
    free(errorbuf);
}
DARWIN_SHIM(sandbox_free_error)

// sandbox_check(3): 1 when `pid`'s sandbox denies `operation`, or with no operation when `pid` has a sandbox.
int shim_sandbox_check(pid_t pid, const char *operation, int type, ...) {
    darwin_sandbox *sandbox = atomic_load(&active);
    if (pid != getpid()) {
        darwin_slot *slot = darwin_member(darwin_runtime.registry, pid);
        darwin_program program = {};
        if (slot == nullptr || darwin_program_read(&darwin_runtime, slot, &program) != 0) {
            errno = ESRCH;
            return -1;
        }
        sandbox = program.sandbox == nullptr ? nullptr : decode(program.sandbox);
        darwin_program_free(&program);
    }
    int result = 0;
    if (sandbox != nullptr && operation == nullptr) {
        result = 1;
    } else if (sandbox != nullptr && strncmp(operation, "file-write", strlen("file-write")) == 0 &&
               (type & SANDBOX_FILTER_TYPE_MASK) == SANDBOX_FILTER_PATH) {
        va_list arguments;
        va_start(arguments, type);
        const char *path = va_arg(arguments, const char *);
        va_end(arguments);
        DARWIN_NODE(node);
        bool resolved = darwin_node_resolve_at(AT_FDCWD, path, true, &node);
        result = sandbox_allows(sandbox, operation, !resolved || node.guest[0] == '\0' ? path : node.guest) ? 0 : 1;
    }
    if (pid != getpid()) {
        sandbox_free(sandbox);
    }
    return result;
}
DARWIN_SHIM(sandbox_check)
