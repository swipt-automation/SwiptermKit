#include "runner/sandbox/profile.h"

#include "runner/sandbox/regex.h"
#include "shared/allocation.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    FILTER_LITERAL,
    FILTER_SUBPATH,
    FILTER_PREFIX,
    FILTER_REGEX,
    FILTER_ANY,
    FILTER_ALL,
    FILTER_NOT,
    FILTER_VNODE_TYPE,
    FILTER_PTY,
    FILTER_LOCAL,
    FILTER_REMOTE,
    FILTER_OTHER,
} filter_kind;

typedef enum : uint32_t {
    ENDPOINT_IPV4 = 1 << 0,
    ENDPOINT_IPV6 = 1 << 1,
    ENDPOINT_TCP = 1 << 2,
    ENDPOINT_UDP = 1 << 3,
    ENDPOINT_UNIX = 1 << 4,
    ENDPOINT_LOCALHOST = 1 << 5,
} endpoint_traits;

typedef struct filter {
    filter_kind kind;
    char *path;
    darwin_regex *regex;
    darwin_vnode_types types;
    // Of an endpoint, whose port is 0 for all of them. Its children are what the path of a socket has to match.
    endpoint_traits traits;
    uint16_t port;
    struct filter **children;
    size_t count;
} filter;

typedef struct darwin_profile_rule {
    bool allow;
    char *operation;
    filter *filter;
} rule;

static void filter_free(filter *filter) {
    if (filter == nullptr) {
        return;
    }
    for (size_t index = 0; index < filter->count; ++index) {
        filter_free(filter->children[index]);
    }
    darwin_regex_free(filter->regex);
    runtime_free(filter->children);
    runtime_free(filter->path);
    runtime_free(filter);
}

void darwin_profile_free(darwin_profile *profile) {
    if (profile == nullptr) {
        return;
    }
    for (size_t index = 0; index < profile->count; ++index) {
        runtime_free(profile->rules[index].operation);
        if (index == 0 || profile->rules[index].filter != profile->rules[index - 1].filter) {
            filter_free(profile->rules[index].filter);
        }
    }
    runtime_free(profile->encoded);
    runtime_free(profile->rules);
    darwin_profile_free(profile->outer);
    runtime_free(profile);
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
    runtime_free(node->items);
    runtime_free(node->text);
    runtime_free(node);
}

static void parse_fail(parser *parser, const char *format, ...) {
    if (parser->error != nullptr) {
        return;
    }
    va_list arguments;
    va_start(arguments, format);
    if (runtime_vasprintf(&parser->error, format, arguments) < 0) {
        parser->error = runtime_strdup("invalid profile");
    }
    va_end(arguments);
}

static bool space(char character) {
    return character == ' ' || (character >= '\t' && character <= '\r');
}

static void skip_space(parser *parser) {
    for (;;) {
        while (space(*parser->cursor)) {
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
    node *created = runtime_calloc(1, sizeof(*created));
    created->kind = kind;
    created->text = text;
    return created;
}

// A "string" with backslash escapes, or a #"string" whose backslashes are literal, as SBPL writes regular expressions.
static node *parse_string(parser *parser, bool raw) {
    size_t capacity = 64;
    size_t length = 0;
    char *text = runtime_malloc(capacity);
    for (;;) {
        char character = *parser->cursor++;
        if (character == '\0') {
            runtime_free(text);
            parse_fail(parser, "unterminated string");
            return nullptr;
        }
        if (character == '"') {
            break;
        }
        if (character == '\\' && !raw) {
            character = *parser->cursor++;
            if (character == '\0') {
                runtime_free(text);
                parse_fail(parser, "unterminated string");
                return nullptr;
            }
            character = character == 'n' ? '\n' : character == 't' ? '\t' : character;
        }
        if (length + 2 > capacity) {
            capacity *= 2;
            text = runtime_realloc(text, capacity);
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
            list->items = runtime_realloc(list->items, (list->count + 1) * sizeof(node *));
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
    while (*parser->cursor != '\0' && !space(*parser->cursor) && *parser->cursor != '(' && *parser->cursor != ')' &&
           *parser->cursor != ';') {
        ++parser->cursor;
    }
    return node_create(NODE_SYMBOL, runtime_strndup(start, (size_t)(parser->cursor - start)));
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
        return runtime_strdup(expression->text);
    }
    if (list_headed(expression, "param") && expression->count == 2 && expression->items[1]->kind == NODE_STRING) {
        const char *name = expression->items[1]->text;
        for (const char *const *parameter = parser->parameters; parameter != nullptr && parameter[0] != nullptr;
             parameter += 2) {
            if (strcmp(parameter[0], name) == 0) {
                return runtime_strdup(parameter[1] == nullptr ? "" : parameter[1]);
            }
        }
        parse_fail(parser, "undefined parameter %s", name);
        return nullptr;
    }
    if (list_headed(expression, "string-append")) {
        char *joined = runtime_strdup("");
        for (size_t index = 1; index < expression->count; ++index) {
            char *part = evaluate_string(parser, expression->items[index]);
            if (part == nullptr) {
                runtime_free(joined);
                return nullptr;
            }
            char *next;
            runtime_asprintf(&next, "%s%s", joined, part);
            runtime_free(joined);
            runtime_free(part);
            joined = next;
        }
        return joined;
    }
    parse_fail(parser, "expected a string");
    return nullptr;
}

static filter *filter_create(filter_kind kind) {
    filter *created = runtime_calloc(1, sizeof(*created));
    created->kind = kind;
    return created;
}

static void filter_add(filter *parent, filter *child) {
    parent->children = runtime_realloc(parent->children, (parent->count + 1) * sizeof(filter *));
    parent->children[parent->count++] = child;
}

static filter *parse_filter(parser *parser, const node *expression);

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
        created->path = pattern;
        created->regex = darwin_regex_compile(pattern);
        if (created->regex == nullptr) {
            parse_fail(parser, "invalid regular expression %s", pattern);
            filter_free(created);
            filter_free(any);
            return nullptr;
        }
        filter_add(any, created);
    }
    return any;
}

static filter *parse_vnode_type(parser *parser, const node *expression) {
    static const struct {
        const char *name;
        darwin_vnode_types type;
    } names[] = {
        {"REGULAR-FILE", DARWIN_VNODE_REGULAR_FILE},
        {"DIRECTORY", DARWIN_VNODE_DIRECTORY},
        {"BLOCK-DEVICE", DARWIN_VNODE_BLOCK_DEVICE},
        {"CHARACTER-DEVICE", DARWIN_VNODE_CHARACTER_DEVICE},
        {"SYMLINK", DARWIN_VNODE_SYMLINK},
        {"SOCKET", DARWIN_VNODE_SOCKET},
        {"FIFO", DARWIN_VNODE_FIFO},
        {"TTY", DARWIN_VNODE_TTY},
    };

    if (expression->count < 2) {
        parse_fail(parser, "vnode-type needs a type");
        return nullptr;
    }
    darwin_vnode_types types = DARWIN_VNODE_NONE;
    for (size_t index = 1; index < expression->count; ++index) {
        const node *item = expression->items[index];
        darwin_vnode_types type = DARWIN_VNODE_NONE;
        for (size_t name = 0; name < sizeof(names) / sizeof(names[0]); ++name) {
            if (node_is(item, names[name].name)) {
                type = names[name].type;
                break;
            }
        }
        if (type == DARWIN_VNODE_NONE) {
            parse_fail(parser, "invalid vnode-type %s", item->text == nullptr ? "()" : item->text);
            return nullptr;
        }
        types |= type;
    }
    filter *created = filter_create(FILTER_VNODE_TYPE);
    created->types = types;
    return created;
}

static filter *parse_extension(parser *parser, const node *expression) {
    filter_kind kind = FILTER_OTHER;
    for (size_t index = 1; index < expression->count; ++index) {
        char *class = evaluate_string(parser, expression->items[index]);
        if (class == nullptr) {
            return nullptr;
        }
        if (strcmp(class, "com.apple.sandbox.pty") == 0) {
            kind = FILTER_PTY;
        }
        runtime_free(class);
    }
    return filter_create(kind);
}

// (remote ip "localhost:*") and the like. The host is either localhost or *.
static filter *parse_endpoint(parser *parser, const node *expression, filter_kind kind) {
    static const struct {
        const char *name;
        endpoint_traits traits;
    } names[] = {
        {"ip", ENDPOINT_IPV4 | ENDPOINT_IPV6},
        {"ip4", ENDPOINT_IPV4},
        {"ip6", ENDPOINT_IPV6},
        {"tcp", ENDPOINT_IPV4 | ENDPOINT_IPV6 | ENDPOINT_TCP},
        {"tcp4", ENDPOINT_IPV4 | ENDPOINT_TCP},
        {"tcp6", ENDPOINT_IPV6 | ENDPOINT_TCP},
        {"udp", ENDPOINT_IPV4 | ENDPOINT_IPV6 | ENDPOINT_UDP},
        {"udp4", ENDPOINT_IPV4 | ENDPOINT_UDP},
        {"udp6", ENDPOINT_IPV6 | ENDPOINT_UDP},
        {"unix", ENDPOINT_UNIX},
        {"unix-socket", ENDPOINT_UNIX},
    };

    endpoint_traits traits = 0;
    for (size_t index = 0; expression->count > 1 && index < sizeof(names) / sizeof(*names); ++index) {
        if (node_is(expression->items[1], names[index].name)) {
            traits = names[index].traits;
        }
    }
    if (traits == 0) {
        return filter_create(FILTER_OTHER);
    }
    if (traits & ENDPOINT_UNIX) {
        filter *created = parse_filters(parser, expression, 2, kind);
        if (created != nullptr) {
            created->traits = traits;
        }
        return created;
    }
    unsigned long port = 0;
    if (expression->count > 2) {
        char *address = evaluate_string(parser, expression->items[2]);
        if (address == nullptr) {
            return nullptr;
        }
        char *separator = strrchr(address, ':'), *end = nullptr;
        bool valid = separator != nullptr;
        if (valid) {
            *separator++ = '\0';
            bool any = strcmp(separator, "*") == 0;
            port = any ? 0 : strtoul(separator, &end, 10);
            valid = any || (port > 0 && port <= UINT16_MAX && *end == '\0');
        }
        if (valid && strcmp(address, "localhost") == 0) {
            traits |= ENDPOINT_LOCALHOST;
        } else if (strcmp(address, "*") != 0) {
            valid = false;
        }
        runtime_free(address);
        if (!valid) {
            parse_fail(parser, "host must be * or localhost in network address");
            return nullptr;
        }
    }
    filter *created = filter_create(kind);
    created->traits = traits;
    created->port = (uint16_t)port;
    return created;
}

static filter *parse_filter(parser *parser, const node *expression) {
    if (expression->kind != NODE_LIST || expression->count == 0 || expression->items[0]->kind != NODE_SYMBOL) {
        parse_fail(parser, "expected a filter");
        return nullptr;
    }
    const char *name = expression->items[0]->text;
    if (strcmp(name, "literal") == 0 || strcmp(name, "path") == 0 || strcmp(name, "path-literal") == 0) {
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
    if (strcmp(name, "vnode-type") == 0) {
        return parse_vnode_type(parser, expression);
    }
    if (strcmp(name, "extension") == 0) {
        return parse_extension(parser, expression);
    }
    if (strcmp(name, "local") == 0 || strcmp(name, "from") == 0) {
        return parse_endpoint(parser, expression, FILTER_LOCAL);
    }
    if (strcmp(name, "remote") == 0 || strcmp(name, "to") == 0) {
        return parse_endpoint(parser, expression, FILTER_REMOTE);
    }
    return filter_create(FILTER_OTHER);
}

static void rule_add(darwin_profile *profile, bool allow, const char *operation, filter *filter) {
    profile->rules = runtime_realloc(profile->rules, (profile->count + 1) * sizeof(rule));
    profile->rules[profile->count++] = (rule){.allow = allow, .operation = runtime_strdup(operation), .filter = filter};
}

static bool operation_relevant(const char *rule_operation) {
    if (strcmp(rule_operation, "default") == 0 || strcmp(rule_operation, "pseudo-tty") == 0 ||
        strncmp(rule_operation, "file-write", 10) == 0 || strncmp(rule_operation, "network", 7) == 0) {
        return true;
    }
    size_t length = strlen(rule_operation);
    return length > 0 && rule_operation[length - 1] == '*' &&
           (strncmp("file-write", rule_operation, length - 1) == 0 ||
            strncmp("network", rule_operation, length - 1) == 0);
}

// (allow|deny operation... filter... (with modifier...)): several filters match a path that matches any of them.
static void parse_rule(parser *parser, darwin_profile *profile, const node *form, bool allow) {
    size_t index = 1;
    size_t first_operation = index;
    bool relevant = false;
    while (index < form->count && form->items[index]->kind == NODE_SYMBOL) {
        relevant |= operation_relevant(form->items[index]->text);
        ++index;
    }
    if (index == first_operation) {
        parse_fail(parser, "%s needs an operation", allow ? "allow" : "deny");
        return;
    }
    if (!relevant) {
        return;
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
            return;
        }
        filter_add(filters, child);
    }
    if (filters->count == 0) {
        filter_free(filters);
        filters = nullptr;
    }
    for (index = first_operation; index < operation_end; ++index) {
        if (operation_relevant(form->items[index]->text)) {
            rule_add(profile, allow, form->items[index]->text, filters);
        }
    }
}

static void parse_forms(parser *parser, darwin_profile *profile);

// The writes and connections that the system.sb of macOS allows. Profiles that deny everything else import it.
static const char system_profile[] =
    "(allow file-write-data (literal \"/dev/null\") (literal \"/dev/zero\") (subpath \"/dev/fd\"))"
    "(allow network-outbound (literal \"/private/var/run/syslog\"))";

static void parse_import(darwin_profile *profile, const node *form) {
    if (form->count == 2 && form->items[1]->kind == NODE_STRING && strcmp(form->items[1]->text, "system.sb") == 0) {
        parse_forms(&(parser){.cursor = system_profile}, profile);
    }
}

static void parse_forms(parser *parser, darwin_profile *profile) {
    while (parser->error == nullptr) {
        skip_space(parser);
        if (*parser->cursor == '\0') {
            break;
        }
        node *form = parse_node(parser);
        if (form == nullptr) {
            break;
        }
        if (list_headed(form, "allow") || list_headed(form, "deny")) {
            parse_rule(parser, profile, form, node_is(form->items[0], "allow"));
        } else if (list_headed(form, "import")) {
            parse_import(profile, form);
        } else if (form->kind != NODE_LIST) {
            parse_fail(parser, "expected a form");
        }
        node_free(form);
    }
}

darwin_profile *darwin_profile_compile(const char *source, const char *const *parameters, char **error) {
    parser parser = {.cursor = source, .parameters = parameters};
    darwin_profile *profile = runtime_calloc(1, sizeof(*profile));
    parse_forms(&parser, profile);
    if (parser.error != nullptr) {
        darwin_profile_free(profile);
        *error = parser.error;
        return nullptr;
    }
    return profile;
}

// MARK: - Evaluation

static bool filter_matches(const filter *filter, const darwin_profile_target *target);

static bool endpoint_matches(const filter *filter, const darwin_profile_target *target,
                             const struct sockaddr *address) {
    if (address == nullptr) {
        return false;
    }
    if (filter->traits & ENDPOINT_UNIX) {
        bool matches = filter->count == 0;
        for (size_t index = 0; index < filter->count && !matches; ++index) {
            matches = filter_matches(filter->children[index], target);
        }
        return address->sa_family == AF_UNIX && matches;
    }
    uint16_t port;
    bool localhost;
    if (address->sa_family == AF_INET && (filter->traits & ENDPOINT_IPV4)) {
        const struct sockaddr_in *in = (const struct sockaddr_in *)address;
        port = ntohs(in->sin_port);
        localhost = ntohl(in->sin_addr.s_addr) >> IN_CLASSA_NSHIFT == IN_LOOPBACKNET;
    } else if (address->sa_family == AF_INET6 && (filter->traits & ENDPOINT_IPV6)) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)address;
        port = ntohs(in6->sin6_port);
        localhost = IN6_IS_ADDR_LOOPBACK(&in6->sin6_addr) ||
                    (IN6_IS_ADDR_V4MAPPED(&in6->sin6_addr) && in6->sin6_addr.s6_addr[12] == IN_LOOPBACKNET);
    } else {
        return false;
    }
    return (!(filter->traits & ENDPOINT_TCP) || target->protocol == IPPROTO_TCP) &&
           (!(filter->traits & ENDPOINT_UDP) || target->protocol == IPPROTO_UDP) &&
           (!(filter->traits & ENDPOINT_LOCALHOST) || localhost) && (filter->port == 0 || filter->port == port);
}

static bool filter_matches(const filter *filter, const darwin_profile_target *target) {
    const char *path = target->path;
    if (filter->path != nullptr && path == nullptr) {
        return false;
    }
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
        return darwin_regex_matches(filter->regex, path);
    case FILTER_ANY:
        for (size_t index = 0; index < filter->count; ++index) {
            if (filter_matches(filter->children[index], target)) {
                return true;
            }
        }
        return false;
    case FILTER_ALL:
        for (size_t index = 0; index < filter->count; ++index) {
            if (!filter_matches(filter->children[index], target)) {
                return false;
            }
        }
        return true;
    case FILTER_NOT:
        return !filter_matches(filter->children[0], target);
    case FILTER_VNODE_TYPE:
        return (filter->types & target->types) != 0;
    case FILTER_PTY:
        return target->pty;
    case FILTER_LOCAL:
        return endpoint_matches(filter, target, target->local);
    case FILTER_REMOTE:
        return endpoint_matches(filter, target, target->remote);
    case FILTER_OTHER:
        return false;
    }
    return false;
}

static size_t operation_distance(const char *rule_operation, const char *operation) {
    if (strcmp(rule_operation, operation) == 0) {
        return 0;
    }
    if (strcmp(rule_operation, "default") == 0) {
        return strlen(operation) + 2;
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
bool darwin_profile_allows(const darwin_profile *profile, const char *operation, const darwin_profile_target *target) {
    for (; profile != nullptr; profile = profile->outer) {
        size_t best = SIZE_MAX;
        bool allow = false;
        for (size_t index = profile->count; index-- > 0;) {
            const rule *entry = &profile->rules[index];
            size_t distance = operation_distance(entry->operation, operation);
            if (distance == SIZE_MAX) {
                continue;
            }
            size_t rank = distance * 2 + (entry->filter == nullptr ? 1 : 0);
            if (rank < best && (entry->filter == nullptr || filter_matches(entry->filter, target))) {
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
