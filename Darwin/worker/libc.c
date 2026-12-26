#include "worker/libc.h"

#include "runner/filesystem/filesystem.h"
#include "runner/runtime.h"
#include "runner/system/environment.h"
#include "worker/control.h"
#include "worker/shim.h"

#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <locale.h>
#include <netdb.h>
#include <paths.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <unistd.h>
#include <wchar.h>
#include <xlocale.h>

extern char *_PathLocale;

static libc_state *state(void) {
    return &worker_control->libc;
}

// MARK: - Environment

static bool valid_name(const char *name, size_t length) {
    if (!name || !length || name[length]) {
        errno = EINVAL;
        return false;
    }
    return true;
}

char *guest_getenv(const char *name) {
    size_t length = strcspn(name, "=");
    if (strcmp(name, "TMPDIR") == 0) {
        darwin_environment();
    }
    os_unfair_lock_lock(&state()->lock);
    char **variable = darwin_environment_find(name, length);
    char *value = variable ? *variable + length + 1 : nullptr;
    os_unfair_lock_unlock(&state()->lock);
    return value;
}
WORKER_SHIM_AS(getenv, guest_getenv)

static int append_variable(char *entry) {
    libc_state *libc = state();
    char **environment = *_NSGetEnviron();
    size_t count = 0;
    while (environment && environment[count]) {
        ++count;
    }
    if (environment != libc->owned_environment || count + 2 > libc->environment_capacity) {
        size_t capacity = (count + 2) * 2;
        char **next = guest_malloc(capacity * sizeof(char *));
        if (!next) {
            return -1;
        }
        if (count) {
            memcpy(next, environment, count * sizeof(char *));
        }
        if (environment == libc->owned_environment) {
            guest_free(environment);
        }
        *_NSGetEnviron() = libc->owned_environment = environment = next;
        libc->environment_capacity = capacity;
    }
    environment[count] = entry;
    environment[count + 1] = nullptr;
    return 0;
}

static int shim_setenv(const char *name, const char *value, int overwrite) {
    size_t length = name ? strcspn(name, "=") : 0;
    if (!valid_name(name, length)) {
        return -1;
    }
    int result = 0;
    os_unfair_lock_lock(&state()->lock);
    char **variable = darwin_environment_find(name, length);
    if (!variable || overwrite) {
        size_t size = strlen(value) + 1;
        if (variable && strlen(*variable + length + 1) + 1 >= size) {
            memmove(*variable + length + 1, value, size);
        } else {
            char *entry = guest_malloc(length + 1 + size);
            if (entry) {
                memcpy(entry, name, length);
                entry[length] = '=';
                memcpy(entry + length + 1, value, size);
            }
            if (!entry) {
                result = -1;
            } else if (variable) {
                *variable = entry;
            } else {
                result = append_variable(entry);
            }
        }
    }
    os_unfair_lock_unlock(&state()->lock);
    darwin_environment();
    return result;
}
WORKER_SHIM(setenv)

static int shim_unsetenv(const char *name) {
    size_t length = name ? strcspn(name, "=") : 0;
    if (!valid_name(name, length)) {
        return -1;
    }
    os_unfair_lock_lock(&state()->lock);
    char **variable;
    while ((variable = darwin_environment_find(name, length))) {
        do {
            variable[0] = variable[1];
        } while (*variable++);
    }
    os_unfair_lock_unlock(&state()->lock);
    darwin_environment();
    return 0;
}
WORKER_SHIM(unsetenv)

static int shim_putenv(char *entry) {
    size_t length = strcspn(entry, "=");
    if (!length || !entry[length]) {
        errno = EINVAL;
        return -1;
    }
    int result = 0;
    os_unfair_lock_lock(&state()->lock);
    char **variable = darwin_environment_find(entry, length);
    if (variable) {
        *variable = entry;
    } else {
        result = append_variable(entry);
    }
    os_unfair_lock_unlock(&state()->lock);
    darwin_environment();
    return result;
}
WORKER_SHIM(putenv)

// MARK: - Locale

static void set_locale_path(void) {
    static char paths[2][PATH_MAX];
    static unsigned active;
    static uint64_t default_generation = UINT64_MAX;
    static bool default_valid;
    const char *guest = darwin_cred_current()->sugid ? nullptr : guest_getenv("PATH_LOCALE");
    bool use_default = !guest || !*guest;
    uint64_t generation = atomic_load_explicit(&darwin_runtime.registry->mount_generation, memory_order_acquire);
    if (use_default && generation == default_generation) {
        __atomic_store_n(&_PathLocale, default_valid ? paths[active] : (char *)_PATH_LOCALE, __ATOMIC_RELEASE);
        return;
    }
    if (!use_default) {
        default_generation = UINT64_MAX;
    }
    DARWIN_NODE(node);
    char host[PATH_MAX];
    // Libc appends the names of the encoding and the category to it in a buffer of PATH_MAX.
    // Libc may initialize _PathLocale to a read-only string literal and never frees it.
    if (darwin_node_resolve_at(AT_FDCWD, use_default ? _PATH_LOCALE : guest, true, &node) && node.exists &&
        darwin_node_host_path(&node, host) == 0 && strlen(host) + 64 < sizeof(host)) {
        if (use_default) {
            default_generation = generation;
            default_valid = true;
        }
        if (_PathLocale == paths[active] && strcmp(paths[active], host) == 0) {
            return;
        }
        unsigned next = active ^ 1;
        strlcpy(paths[next], host, sizeof(paths[next]));
        __atomic_store_n(&_PathLocale, paths[next], __ATOMIC_RELEASE);
        active = next;
        return;
    }
    if (use_default) {
        default_generation = generation;
        default_valid = false;
    }
    __atomic_store_n(&_PathLocale, (char *)_PATH_LOCALE, __ATOMIC_RELEASE);
}

static char *shim_setlocale(int category, const char *locale) {
    char *result = setlocale(category, locale);
    if (result && locale) {
        strlcpy(state()->locale, setlocale(LC_ALL, nullptr), sizeof(state()->locale));
        result = setlocale(category, nullptr);
    }
    return result;
}
WORKER_SHIM(setlocale)

// MARK: - Regular expressions

static int shim_regcomp(regex_t *expression, const char *pattern, int flags) {
    int error = regcomp(expression, pattern, flags);
    if (error) {
        return error;
    }
    size_t length = flags & REG_PEND ? (size_t)(expression->re_endp - pattern) : strlen(pattern);
    regex_record *record = guest_malloc(sizeof(*record) + length + 1);
    if (!record) {
        regfree(expression);
        return REG_ESPACE;
    }
    *record = (regex_record){.expression = expression,
                             .compiled = expression->re_g,
                             .pattern = (char *)(record + 1),
                             .length = length,
                             .flags = flags};
    memcpy(record->pattern, pattern, length);
    record->pattern[length] = '\0';
    os_unfair_lock_lock(&state()->lock);
    record->next = state()->expressions;
    state()->expressions = record;
    os_unfair_lock_unlock(&state()->lock);
    return 0;
}
WORKER_SHIM(regcomp)

static void shim_regfree(regex_t *expression) {
    if (!expression || !expression->re_g) {
        return;
    }
    os_unfair_lock_lock(&state()->lock);
    regex_record **link = &state()->expressions;
    while (*link && (*link)->compiled != expression->re_g) {
        link = &(*link)->next;
    }
    regex_record *record = *link;
    if (record) {
        *link = record->next;
    }
    os_unfair_lock_unlock(&state()->lock);
    regfree(expression);
    guest_free(record);
}
WORKER_SHIM(regfree)

static void replay_expressions(void) {
    for (regex_record *record = state()->expressions; record; record = record->next) {
        if (!record->compiled) {
            continue;
        }
        if (record->expression->re_g != record->compiled) {
            record->compiled = nullptr;
            continue;
        }
        regex_t expression = {.re_endp = record->pattern + record->length};
        if (regcomp(&expression, record->pattern, record->flags) == 0) {
            expression.re_endp = record->expression->re_endp;
            *record->expression = expression;
            record->compiled = expression.re_g;
        } else {
            record->expression->re_g = nullptr;
            record->compiled = nullptr;
        }
    }
}

// MARK: - Program state

void libc_start(char **environment) {
    static char *none[] = {nullptr};
    darwin_host_temporary_init();
    *_NSGetEnviron() = environment ?: none;
    darwin_environment();
    const char *locale = setlocale(LC_ALL, nullptr);
    if (!locale || strcmp(locale, "C") != 0) {
        setlocale(LC_ALL, "C");
    }
    strcpy(state()->locale, "C");
    random_reset();
    set_locale_path();
}

void libc_discard(void) {
    static char *none[] = {nullptr};
    static const struct option no_options = {};
    for (regex_record *record = state()->expressions; record; record = record->next) {
        if (record->compiled) {
            regex_t expression = {.re_g = record->compiled};
            regfree(&expression);
        }
    }
    *_NSGetEnviron() = none;
    uselocale(LC_GLOBAL_LOCALE);
    const char *locale = setlocale(LC_ALL, nullptr);
    if (!locale || strcmp(locale, "C") != 0) {
        setlocale(LC_ALL, "C");
    }
    // Reset the separate internal place pointers of getopt(3) and getopt_long(3).
    optind = optreset = 1;
    getopt(0, none, "");
    optind = optreset = 1;
    getopt_long(0, none, "", &no_options, nullptr);
    optind = opterr = optreset = 1;
    optopt = '?';
    optarg = nullptr;
    memset(state(), 0, sizeof(*state()));
}

// Host libraries can call setenv directly and leave both the vector and individual strings on the host heap.
static int capture_environment(libc_state *libc, void **storage) {
    char **environment = *_NSGetEnviron();
    size_t count = 0, bytes = 0;
    for (; environment && environment[count]; ++count) {
        if (!arena_contains(environment[count])) {
            bytes += strlen(environment[count]) + 1;
        }
    }
    if (!environment || (!bytes && arena_contains(environment))) {
        libc->environment = environment;
        return 0;
    }
    char **copy = guest_malloc((count + 1) * sizeof(*copy) + bytes);
    if (!copy) {
        return ENOMEM;
    }
    char *cursor = (char *)&copy[count + 1];
    for (size_t i = 0; i < count; ++i) {
        copy[i] = environment[i];
        if (!arena_contains(copy[i])) {
            copy[i] = cursor;
            cursor = stpcpy(cursor, environment[i]) + 1;
        }
    }
    copy[count] = nullptr;
    libc->environment = copy;
    *storage = copy;
    return 0;
}

int libc_capture(void **storage) {
    libc_state *libc = state();
    libc->argc = *_NSGetArgc();
    libc->argv = *_NSGetArgv();
    libc->progname = *_NSGetProgname();
    os_unfair_lock_lock(&libc->lock);
    int error = capture_environment(libc, storage);
    os_unfair_lock_unlock(&libc->lock);
    libc->getopt = (getopt_state){.option_index = optind,
                                  .option_errors = opterr,
                                  .option_reset = optreset,
                                  .option = optopt,
                                  .option_argument = optarg};
    return error;
}

void libc_restored(void) {
    libc_state *libc = state();
    libc->lock = OS_UNFAIR_LOCK_INIT;
    *_NSGetArgc() = libc->argc;
    *_NSGetArgv() = libc->argv;
    *_NSGetProgname() = libc->progname;
    darwin_host_temporary_init();
    *_NSGetEnviron() = libc->environment;
    optind = libc->getopt.option_index;
    opterr = libc->getopt.option_errors;
    optreset = libc->getopt.option_reset;
    optopt = libc->getopt.option;
    optarg = libc->getopt.option_argument;
    set_locale_path();
    if (strcmp(libc->locale, "C") != 0) {
        setlocale(LC_ALL, libc->locale);
    }
    replay_expressions();
}

// MARK: - Results that the caller frees

static wchar_t *shim_wcsdup(const wchar_t *string) {
    size_t size = (wcslen(string) + 1) * sizeof(wchar_t);
    wchar_t *copy = guest_malloc(size);
    return copy ? memcpy(copy, string, size) : nullptr;
}
WORKER_SHIM(wcsdup)

static void shim_freeaddrinfo(struct addrinfo *list) {
    while (list) {
        struct addrinfo *next = list->ai_next;
        guest_free(list);
        list = next;
    }
}
WORKER_SHIM(freeaddrinfo)

static int shim_getaddrinfo(const char *name, const char *service, const struct addrinfo *hints,
                            struct addrinfo **result) {
    worker_taint();
    struct addrinfo *list;
    int error = getaddrinfo(name, service, hints, &list);
    if (error) {
        return error;
    }
    struct addrinfo *first = nullptr, **link = &first;
    for (const struct addrinfo *item = list; item; item = item->ai_next) {
        size_t name_size = item->ai_canonname ? strlen(item->ai_canonname) + 1 : 0;
        struct addrinfo *copy = guest_malloc(sizeof(*copy) + item->ai_addrlen + name_size);
        if (!copy) {
            shim_freeaddrinfo(first);
            freeaddrinfo(list);
            return EAI_MEMORY;
        }
        *copy = *item;
        copy->ai_next = nullptr;
        uint8_t *data = (uint8_t *)(copy + 1);
        if (item->ai_addr) {
            copy->ai_addr = memcpy(data, item->ai_addr, item->ai_addrlen);
        }
        if (name_size) {
            copy->ai_canonname = memcpy(data + item->ai_addrlen, item->ai_canonname, name_size);
        }
        *link = copy;
        link = &copy->ai_next;
    }
    freeaddrinfo(list);
    *result = first;
    return 0;
}
WORKER_SHIM(getaddrinfo)
