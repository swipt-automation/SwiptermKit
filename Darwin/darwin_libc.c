#include "darwin_libc.h"

#include <Block.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <locale.h>
#include <mach-o/loader.h>
#include <malloc/malloc.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wchar.h>
#include <wordexp.h>
#include <xlocale.h>

// MARK: - Memory

void *darwin_malloc(size_t size) {
    void *pointer = darwin_heap_alloc(darwin_domain_current(), size, 16);
    if (pointer == nullptr) {
        errno = ENOMEM;
    }
    return pointer;
}

void darwin_free(void *pointer) {
    if (pointer == nullptr) {
        return;
    }
    darwin_domain *domain = darwin_domain_current();
    if (darwin_heap_contains(domain, pointer)) {
        darwin_heap_free(domain, pointer);
    } else {
        free(pointer);
    }
}

void *shim_malloc(size_t size) {
    return darwin_malloc(size);
}
DARWIN_SHIM(malloc)

void shim_free(void *pointer) {
    darwin_free(pointer);
}
DARWIN_SHIM(free)

void *shim_calloc(size_t count, size_t size) {
    size_t total;
    if (__builtin_mul_overflow(count, size, &total)) {
        errno = ENOMEM;
        return nullptr;
    }
    void *pointer = darwin_malloc(total);
    if (pointer != nullptr) {
        memset(pointer, 0, total);
    }
    return pointer;
}
DARWIN_SHIM(calloc)

void *shim_realloc(void *pointer, size_t size) {
    if (pointer == nullptr) {
        return darwin_malloc(size);
    }
    darwin_domain *domain = darwin_domain_current();
    if (!darwin_heap_contains(domain, pointer)) {
        return realloc(pointer, size);
    }
    size_t capacity = darwin_heap_size(domain, pointer);
    if (size <= capacity && size > capacity / 4) {
        return pointer;
    }
    void *grown = darwin_malloc(size);
    if (grown == nullptr) {
        return nullptr;
    }
    memcpy(grown, pointer, size < capacity ? size : capacity);
    darwin_heap_free(domain, pointer);
    return grown;
}
DARWIN_SHIM(realloc)

void *shim_reallocf(void *pointer, size_t size) {
    void *grown = shim_realloc(pointer, size);
    if (grown == nullptr && size != 0) {
        darwin_free(pointer);
    }
    return grown;
}
DARWIN_SHIM(reallocf)

int shim_posix_memalign(void **result, size_t alignment, size_t size) {
    if (alignment < sizeof(void *) || (alignment & (alignment - 1)) != 0) {
        return EINVAL;
    }
    void *pointer = darwin_heap_alloc(darwin_domain_current(), size, alignment);
    if (pointer == nullptr) {
        return ENOMEM;
    }
    *result = pointer;
    return 0;
}
DARWIN_SHIM(posix_memalign)

void *shim_aligned_alloc(size_t alignment, size_t size) {
    void *pointer = nullptr;
    int error = shim_posix_memalign(&pointer, alignment, size);
    if (error != 0) {
        errno = error;
    }
    return pointer;
}
DARWIN_SHIM(aligned_alloc)

void *shim_valloc(size_t size) {
    return shim_aligned_alloc(DARWIN_PAGE_SIZE, size);
}
DARWIN_SHIM(valloc)

size_t shim_malloc_size(const void *pointer) {
    darwin_domain *domain = darwin_domain_current();
    if (!darwin_heap_contains(domain, pointer)) {
        return malloc_size(pointer);
    }
    return darwin_heap_size(domain, pointer);
}
DARWIN_SHIM(malloc_size)

size_t shim_malloc_good_size(size_t size) {
    return size <= 16 ? 16 : (size + 15) & ~(size_t)15;
}
DARWIN_SHIM(malloc_good_size)

// MARK: - Malloc zones

// Every zone is the domain heap, which also frees the host allocations that guests receive.
static malloc_zone_t guest_zone = {.zone_name = "DefaultMallocZone"};

malloc_zone_t *shim_malloc_zone_from_ptr(const void *pointer) {
    return darwin_heap_contains(darwin_domain_current(), pointer) || malloc_zone_from_ptr(pointer) != nullptr
               ? &guest_zone
               : nullptr;
}
DARWIN_SHIM(malloc_zone_from_ptr)

void shim_malloc_zone_free(malloc_zone_t *zone, void *pointer) {
    (void)zone;
    darwin_free(pointer);
}
DARWIN_SHIM(malloc_zone_free)

void *shim_malloc_type_malloc(size_t size, uint64_t type) {
    (void)type;
    return darwin_malloc(size);
}
DARWIN_SHIM(malloc_type_malloc)

void *shim_malloc_type_calloc(size_t count, size_t size, uint64_t type) {
    (void)type;
    return shim_calloc(count, size);
}
DARWIN_SHIM(malloc_type_calloc)

void *shim_malloc_type_realloc(void *pointer, size_t size, uint64_t type) {
    (void)type;
    return shim_realloc(pointer, size);
}
DARWIN_SHIM(malloc_type_realloc)

void *shim_malloc_type_valloc(size_t size, uint64_t type) {
    (void)type;
    return shim_valloc(size);
}
DARWIN_SHIM(malloc_type_valloc)

void *shim_malloc_type_aligned_alloc(size_t alignment, size_t size, uint64_t type) {
    (void)type;
    return shim_aligned_alloc(alignment, size);
}
DARWIN_SHIM(malloc_type_aligned_alloc)

int shim_malloc_type_posix_memalign(void **result, size_t alignment, size_t size, uint64_t type) {
    (void)type;
    return shim_posix_memalign(result, alignment, size);
}
DARWIN_SHIM(malloc_type_posix_memalign)

char *darwin_strdup(const char *string) {
    if (string == nullptr) {
        return nullptr;
    }
    size_t length = strlen(string) + 1;
    char *copy = darwin_malloc(length);
    if (copy != nullptr) {
        memcpy(copy, string, length);
    }
    return copy;
}

char *shim_strdup(const char *string) {
    return darwin_strdup(string);
}
DARWIN_SHIM(strdup)

char *shim_strndup(const char *string, size_t limit) {
    size_t length = strnlen(string, limit);
    char *copy = darwin_malloc(length + 1);
    if (copy != nullptr) {
        memcpy(copy, string, length);
        copy[length] = '\0';
    }
    return copy;
}
DARWIN_SHIM(strndup)

wchar_t *shim_wcsdup(const wchar_t *string) {
    size_t size = (wcslen(string) + 1) * sizeof(wchar_t);
    wchar_t *copy = darwin_malloc(size);
    if (copy != nullptr) {
        memcpy(copy, string, size);
    }
    return copy;
}
DARWIN_SHIM(wcsdup)

int shim_vasprintf_l(char **result, locale_t locale, const char *format, va_list arguments) {
    va_list copy;
    va_copy(copy, arguments);
    int length = vsnprintf_l(nullptr, 0, locale, format, copy);
    va_end(copy);
    if (length < 0) {
        *result = nullptr;
        return -1;
    }
    *result = darwin_malloc((size_t)length + 1);
    if (*result == nullptr) {
        return -1;
    }
    vsnprintf_l(*result, (size_t)length + 1, locale, format, arguments);
    return length;
}
DARWIN_SHIM(vasprintf_l)

int shim_vasprintf(char **result, const char *format, va_list arguments) {
    return shim_vasprintf_l(result, uselocale(nullptr), format, arguments);
}
DARWIN_SHIM(vasprintf)

int shim_asprintf_l(char **result, locale_t locale, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int length = shim_vasprintf_l(result, locale, format, arguments);
    va_end(arguments);
    return length;
}
DARWIN_SHIM(asprintf_l)

int shim_asprintf(char **result, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int length = shim_vasprintf(result, format, arguments);
    va_end(arguments);
    return length;
}
DARWIN_SHIM(asprintf)

// MARK: - Environment

const char *darwin_getenv(const char *name) {
    darwin_libc *libc = darwin_libc_current();
    size_t length = strlen(name);
    for (char **entry = libc->environ; entry != nullptr && *entry != nullptr; ++entry) {
        if (strncmp(*entry, name, length) == 0 && (*entry)[length] == '=') {
            return *entry + length + 1;
        }
    }
    return nullptr;
}

char *shim_getenv(const char *name) {
    return (char *)darwin_getenv(name);
}
DARWIN_SHIM(getenv)

static int environ_find(char **variables, const char *name, size_t length) {
    for (int index = 0; variables != nullptr && variables[index] != nullptr; ++index) {
        if (strncmp(variables[index], name, length) == 0 && variables[index][length] == '=') {
            return index;
        }
    }
    return -1;
}

static int environ_put(char ***variables, char *entry, size_t name_length) {
    int index = environ_find(*variables, entry, name_length);
    if (index >= 0) {
        (*variables)[index] = entry;
        return 0;
    }
    int count = 0;
    while (*variables != nullptr && (*variables)[count] != nullptr) {
        count++;
    }
    char **grown = darwin_malloc((size_t)(count + 2) * sizeof(char *));
    if (grown == nullptr) {
        return -1;
    }
    if (count > 0) {
        memcpy(grown, *variables, (size_t)count * sizeof(char *));
    }
    grown[count] = entry;
    grown[count + 1] = nullptr;
    *variables = grown;
    return 0;
}

static bool environ_name_valid(const char *name) {
    if (name == nullptr || *name == '\0' || strchr(name, '=') != nullptr) {
        errno = EINVAL;
        return false;
    }
    return true;
}

char **shim__copyenv(char **variables) {
    size_t count = 0;
    while (variables != nullptr && variables[count] != nullptr) {
        count++;
    }
    char **copy = darwin_malloc((count + 1) * sizeof(char *));
    if (copy != nullptr) {
        memcpy(copy, variables, count * sizeof(char *));
        copy[count] = nullptr;
    }
    return copy;
}
DARWIN_SHIM(_copyenv)

int shim__setenvp(const char *name, const char *value, int overwrite, char ***variables, void *state) {
    (void)state;
    size_t length = strcspn(name, "=");
    if (!overwrite && environ_find(*variables, name, length) >= 0) {
        return 0;
    }
    size_t value_length = strlen(value);
    char *entry = darwin_malloc(length + value_length + 2);
    if (entry == nullptr) {
        return -1;
    }
    memcpy(entry, name, length);
    entry[length] = '=';
    memcpy(entry + length + 1, value, value_length + 1);
    return environ_put(variables, entry, length);
}
DARWIN_SHIM(_setenvp)

int shim__unsetenvp(const char *name, char ***variables, void *state) {
    (void)state;
    size_t length = strcspn(name, "=");
    int index;
    while ((index = environ_find(*variables, name, length)) >= 0) {
        for (int move = index; (*variables)[move] != nullptr; ++move) {
            (*variables)[move] = (*variables)[move + 1];
        }
    }
    return 0;
}
DARWIN_SHIM(_unsetenvp)

int shim_setenv(const char *name, const char *value, int overwrite) {
    if (!environ_name_valid(name)) {
        return -1;
    }
    return shim__setenvp(name, value, overwrite, &darwin_libc_current()->environ, nullptr);
}
DARWIN_SHIM(setenv)

int shim_putenv(char *string) {
    char *equals = strchr(string, '=');
    if (equals == nullptr) {
        errno = EINVAL;
        return -1;
    }
    return environ_put(&darwin_libc_current()->environ, string, (size_t)(equals - string));
}
DARWIN_SHIM(putenv)

int shim_unsetenv(const char *name) {
    if (!environ_name_valid(name)) {
        return -1;
    }
    return shim__unsetenvp(name, &darwin_libc_current()->environ, nullptr);
}
DARWIN_SHIM(unsetenv)

char ***shim__NSGetEnviron(void) {
    return &darwin_libc_current()->environ;
}
DARWIN_SHIM(_NSGetEnviron)

int *shim__NSGetArgc(void) {
    return &darwin_libc_current()->argc;
}
DARWIN_SHIM(_NSGetArgc)

char ***shim__NSGetArgv(void) {
    return &darwin_libc_current()->argv;
}
DARWIN_SHIM(_NSGetArgv)

char **shim__NSGetProgname(void) {
    return (char **)&darwin_libc_current()->progname;
}
DARWIN_SHIM(_NSGetProgname)

const struct mach_header *shim__NSGetMachExecuteHeader(void) {
    return (const struct mach_header *)darwin_domain_current()->main_image->base;
}
DARWIN_SHIM(_NSGetMachExecuteHeader)

int shim__NSGetExecutablePath(char *buffer, uint32_t *size) {
    const char *path = darwin_libc_current()->executable_path;
    uint32_t length = (uint32_t)strlen(path) + 1;
    if (*size < length) {
        *size = length;
        return -1;
    }
    memcpy(buffer, path, length);
    return 0;
}
DARWIN_SHIM(_NSGetExecutablePath)

const char *shim_getprogname(void) {
    return darwin_libc_current()->progname;
}
DARWIN_SHIM(getprogname)

void shim_setprogname(const char *name) {
    const char *slash = strrchr(name, '/');
    darwin_libc_current()->progname = slash == nullptr ? name : slash + 1;
}
DARWIN_SHIM(setprogname)

const void *darwin_libc_program_vars(darwin_domain *domain) {
    return &domain->libc->vars;
}

void darwin_libc_init(darwin_domain *domain, const char *path, int argc, char **argv, char **envp) {
    darwin_libc *libc = domain->libc;
    libc->environ = envp;
    libc->argc = argc;
    libc->argv = argv;
    size_t length = strlen(path) + 1;
    libc->executable_path = darwin_heap_alloc(domain, length, 1);
    memcpy(libc->executable_path, path, length);
    libc->exec_argc = argc;
    libc->exec_argv = argv;
    libc->exec_envp = envp;
    libc->exec_serial = domain->owner->serial;
    const char *name = argc > 0 && argv[0] != nullptr ? argv[0] : path;
    const char *slash = strrchr(name, '/');
    libc->progname = slash == nullptr ? name : slash + 1;
    libc->optind = 1;
    libc->opterr = 1;
    libc->optopt = '?';
    libc->log_mask = 0xff;
    libc->rand_state = 1;
    strcpy(libc->locale, "C");
    libc->vars = (darwin_program_vars){
        .mh = (const struct mach_header *)domain->main_image->base,
        .argc = &libc->argc,
        .argv = &libc->argv,
        .environ = &libc->environ,
        .progname = &libc->progname,
    };
    darwin_stdio_init(domain);
    darwin_cxxabi_init();
}

// MARK: - C++ runtime handlers

typedef void (*cxx_handler)(void);

static cxx_handler cxx_handler_set(cxx_handler *slot, cxx_handler handler, cxx_handler fallback) {
    cxx_handler previous = __atomic_exchange_n(slot, handler == fallback ? nullptr : handler, __ATOMIC_ACQ_REL);
    return previous == nullptr ? fallback : previous;
}

static cxx_handler cxx_handler_get(cxx_handler *slot, cxx_handler fallback) {
    cxx_handler handler = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    return handler == nullptr ? fallback : handler;
}

static cxx_handler guest_set_terminate(cxx_handler handler) {
    return cxx_handler_set(&darwin_libc_current()->terminate_handler, handler, darwin_cxxabi_default_terminate);
}
DARWIN_OVERRIDE("/usr/lib/libc++abi.dylib", "__ZSt13set_terminatePFvvE", guest_set_terminate)

static cxx_handler guest_get_terminate(void) {
    return cxx_handler_get(&darwin_libc_current()->terminate_handler, darwin_cxxabi_default_terminate);
}
DARWIN_OVERRIDE("/usr/lib/libc++abi.dylib", "__ZSt13get_terminatev", guest_get_terminate)

static cxx_handler guest_set_unexpected(cxx_handler handler) {
    return cxx_handler_set(&darwin_libc_current()->unexpected_handler, handler, darwin_cxxabi_default_unexpected);
}
DARWIN_OVERRIDE("/usr/lib/libc++abi.dylib", "__ZSt14set_unexpectedPFvvE", guest_set_unexpected)

static cxx_handler guest_get_unexpected(void) {
    return cxx_handler_get(&darwin_libc_current()->unexpected_handler, darwin_cxxabi_default_unexpected);
}
DARWIN_OVERRIDE("/usr/lib/libc++abi.dylib", "__ZSt14get_unexpectedv", guest_get_unexpected)

static cxx_handler guest_set_new_handler(cxx_handler handler) {
    return cxx_handler_set(&darwin_libc_current()->new_handler, handler, nullptr);
}
DARWIN_OVERRIDE("/usr/lib/libc++abi.dylib", "__ZSt15set_new_handlerPFvvE", guest_set_new_handler)

static cxx_handler guest_get_new_handler(void) {
    return cxx_handler_get(&darwin_libc_current()->new_handler, nullptr);
}
DARWIN_OVERRIDE("/usr/lib/libc++abi.dylib", "__ZSt15get_new_handlerv", guest_get_new_handler)

// MARK: - Compatibility modes

bool shim_compat_mode(const char *function, const char *mode) {
    const char *setting = darwin_getenv("COMMAND_MODE");
    bool legacy = setting != nullptr && strcasecmp(setting, "legacy") == 0;
    if (strcasecmp(mode, "unix2003") == 0) {
        return !legacy;
    }
    if (strcasecmp(mode, "legacy") == 0) {
        return legacy;
    }
    if (strcasecmp(mode, "bootstrap") == 0) {
        return false;
    }
    if (strcasecmp(mode, "error") == 0) {
        return setting != nullptr && !legacy && strcasecmp(setting, "unix2003") != 0;
    }
    const char *operator = strpbrk(mode, "!^&|");
    if (operator != nullptr && *operator == '!' && operator == mode) {
        return !shim_compat_mode(function, mode + 1);
    }
    if (operator != nullptr && *operator != '!') {
        char *left_mode = strndup(mode, (size_t)(operator - mode));
        bool left = shim_compat_mode(function, left_mode);
        free(left_mode);
        bool right = shim_compat_mode(function, operator + 1);
        return *operator == '^' ? left != right : *operator == '&' ? left && right : left || right;
    }
    shim_fprintf(darwin_libc_current()->stderr_file, "invalid mode %s (while checking for %s)\n", mode, function);
    return false;
}
DARWIN_SHIM(compat_mode)

// MARK: - Symbolic file modes

// The command list that libc's getmode(3) interprets, as libc's setmode(3) builds it.
typedef struct {
    char command;
    char copy;
    mode_t bits;
} mode_command;

enum : char {
    MODE_COPY_CLEAR = 0x01,
    MODE_COPY_SET = 0x02,
    MODE_COPY_GROUP = 0x04,
    MODE_COPY_OTHER = 0x08,
    MODE_COPY_USER = 0x10,
};

static constexpr mode_t mode_standard_bits = S_ISUID | S_ISGID | S_IRWXU | S_IRWXG | S_IRWXO | S_ISTXT;

static mode_command *mode_add(mode_command *set, char operation, mode_t who, int argument, mode_t mask) {
    switch (operation) {
    case '=':
        *set++ = (mode_command){'-', 0, who != 0 ? who : mode_standard_bits};
        operation = '+';
        [[fallthrough]];
    case '+':
    case '-':
    case 'X':
        *set = (mode_command){operation, 0, (who != 0 ? who : mask) & (mode_t)argument};
        break;
    default: {
        char copy = who == 0 ? MODE_COPY_USER | MODE_COPY_GROUP | MODE_COPY_OTHER
                             : ((who & S_IRUSR) != 0 ? MODE_COPY_USER : 0) |
                                   ((who & S_IRGRP) != 0 ? MODE_COPY_GROUP : 0) |
                                   ((who & S_IROTH) != 0 ? MODE_COPY_OTHER : 0);
        copy |= argument == '+' ? MODE_COPY_SET : argument == '-' ? MODE_COPY_CLEAR : MODE_COPY_SET | MODE_COPY_CLEAR;
        *set = (mode_command){operation, copy, who != 0 ? (mode_t)~0 : mask};
        break;
    }
    }
    return set + 1;
}

void *shim_setmode(const char *text) {
    if (*text == '\0') {
        return nullptr;
    }
    mode_t mask = ~darwin_process_current()->umask;
    mode_command *commands = darwin_malloc((4 * strlen(text) + 1) * sizeof(mode_command));
    if (commands == nullptr) {
        return nullptr;
    }
    mode_command *set = commands;
    if (isdigit((unsigned char)*text)) {
        char *end;
        long value = strtol(text, &end, 8);
        if (*end != '\0' || value < 0 || (value & ~(long)mode_standard_bits) != 0) {
            darwin_free(commands);
            return nullptr;
        }
        set = mode_add(set, '=', mode_standard_bits, (int)value, mask);
        set->command = '\0';
        return commands;
    }
    const char *p = text;
    for (;;) {
        mode_t who = 0;
        for (;; ++p) {
            if (*p == 'a') {
                who |= mode_standard_bits;
            } else if (*p == 'u') {
                who |= S_ISUID | S_IRWXU;
            } else if (*p == 'g') {
                who |= S_ISGID | S_IRWXG;
            } else if (*p == 'o') {
                who |= S_IRWXO;
            } else {
                break;
            }
        }
        for (;;) {
            char operation = *p++;
            if (operation != '+' && operation != '-' && operation != '=') {
                darwin_free(commands);
                return nullptr;
            }
            bool assigned = false;
            mode_t permissions = 0;
            mode_t conditional = 0;
            for (;; ++p) {
                if (*p == 'r') {
                    permissions |= S_IRUSR | S_IRGRP | S_IROTH;
                } else if (*p == 'w') {
                    permissions |= S_IWUSR | S_IWGRP | S_IWOTH;
                } else if (*p == 'x') {
                    permissions |= S_IXUSR | S_IXGRP | S_IXOTH;
                } else if (*p == 'X') {
                    conditional = S_IXUSR | S_IXGRP | S_IXOTH;
                } else if (*p == 's') {
                    if (who == 0 || (who & ~S_IRWXO) != 0) {
                        permissions |= S_ISUID | S_ISGID;
                    }
                } else if (*p == 't') {
                    if (who == 0 || (who & ~S_IRWXO) != 0) {
                        permissions |= S_ISTXT;
                    }
                } else if (*p == 'u' || *p == 'g' || *p == 'o') {
                    if (permissions != 0) {
                        set = mode_add(set, operation, who, (int)permissions, mask);
                        permissions = 0;
                    }
                    if (operation == '=') {
                        assigned = true;
                    }
                    if (operation == '+' && conditional != 0) {
                        set = mode_add(set, 'X', who, (int)conditional, mask);
                        conditional = 0;
                    }
                    set = mode_add(set, *p, who, operation, mask);
                } else {
                    break;
                }
            }
            if (permissions != 0 || (operation == '=' && !assigned)) {
                set = mode_add(set, operation, who, (int)permissions, mask);
            }
            if (conditional != 0) {
                set = mode_add(set, 'X', who, (int)conditional, mask);
            }
            if (*p != '+' && *p != '-' && *p != '=') {
                break;
            }
        }
        if (*p == '\0') {
            break;
        }
        if (*p++ != ',') {
            darwin_free(commands);
            return nullptr;
        }
    }
    set->command = '\0';
    return commands;
}
DARWIN_SHIM(setmode)

// MARK: - Exit

int shim_atexit(void (*function)(void)) {
    darwin_libc *libc = darwin_libc_current();
    if (libc->atexit_count == libc->atexit_capacity) {
        size_t capacity = libc->atexit_capacity == 0 ? 32 : libc->atexit_capacity * 2;
        darwin_atexit *grown = darwin_malloc(capacity * sizeof(darwin_atexit));
        if (grown == nullptr) {
            return -1;
        }
        if (libc->atexit_count > 0) {
            memcpy(grown, libc->atexits, libc->atexit_count * sizeof(darwin_atexit));
        }
        darwin_free(libc->atexits);
        libc->atexits = grown;
        libc->atexit_capacity = capacity;
    }
    libc->atexits[libc->atexit_count++] = (darwin_atexit){.function = (void (*)(void *))function};
    return 0;
}
DARWIN_SHIM(atexit)

int shim___cxa_atexit(void (*function)(void *), void *argument, void *dso) {
    if (shim_atexit((void (*)(void))function) != 0) {
        return -1;
    }
    darwin_libc *libc = darwin_libc_current();
    libc->atexits[libc->atexit_count - 1].argument = argument;
    libc->atexits[libc->atexit_count - 1].dso = dso;
    libc->atexits[libc->atexit_count - 1].cxa = true;
    return 0;
}
DARWIN_SHIM(__cxa_atexit)

// Whether the handler belongs to an image that other processes hold at the same time.
static bool atexit_outlives_process(const darwin_atexit *entry) {
    uintptr_t owner = entry->dso != nullptr ? (uintptr_t)entry->dso : (uintptr_t)entry->function;
    darwin_image *image = darwin_image_containing(darwin_domain_current(), owner);
    return image != nullptr && darwin_image_is_shared(image);
}

// Runs the handlers registered for `dso`, or at exit (nullptr) those of every image that goes with the process.
static void run_atexits(void *dso) {
    darwin_libc *libc = darwin_libc_current();
    for (size_t index = libc->atexit_count; index > 0; --index) {
        darwin_atexit *entry = &libc->atexits[index - 1];
        if (entry->function == nullptr || (dso != nullptr && entry->dso != dso) ||
            (dso == nullptr && atexit_outlives_process(entry))) {
            continue;
        }
        darwin_atexit current = *entry;
        entry->function = nullptr;
        if (current.cxa) {
            darwin_guest_call_function(current.function, current.argument);
        } else {
            DARWIN_GUEST_CALL(void (*)(void (*)(void *)))(current.function);
        }
        index = index > libc->atexit_count ? libc->atexit_count + 1 : index;
    }
}

void shim___cxa_finalize(void *dso) {
    run_atexits(dso);
}
DARWIN_SHIM(__cxa_finalize)

static void run_exit_block(void *block) {
    darwin_guest_call_block(block);
}

int shim_atexit_b(void (^block)(void)) {
    return shim___cxa_atexit(run_exit_block, Block_copy(block), nullptr);
}
DARWIN_SHIM(atexit_b)

int shim_at_quick_exit(void (*function)(void)) {
    darwin_libc *libc = darwin_libc_current();
    if (libc->quick_exit_count == sizeof(libc->quick_exits) / sizeof(libc->quick_exits[0])) {
        return -1;
    }
    libc->quick_exits[libc->quick_exit_count++] = function;
    return 0;
}
DARWIN_SHIM(at_quick_exit)

[[noreturn]] void shim_quick_exit(int status) {
    darwin_libc *libc = darwin_libc_current();
    while (libc->quick_exit_count > 0) {
        libc->quick_exits[--libc->quick_exit_count]();
    }
    shim__exit(status);
}
DARWIN_SHIM(quick_exit)

void darwin_libc_exit(void) {
    darwin_libc *libc = darwin_libc_current();
    if (!libc->exiting) {
        libc->exiting = true;
        run_atexits(nullptr);
    }
    darwin_stdio_flush_all();
}

[[noreturn]] void shim___stack_chk_fail(void) {
    darwin_process_terminate(SIGABRT, "darwin: stack buffer overflow detected");
}
DARWIN_SHIM(__stack_chk_fail)

[[noreturn]] void shim___assert_rtn(const char *function, const char *file, int line, const char *expression) {
    darwin_libc *libc = darwin_libc_current();
    shim_fflush(libc->stdout_file);
    shim_fprintf(libc->stderr_file, "Assertion failed: (%s), function %s, file %s, line %d.\n", expression,
                 function == nullptr ? "?" : function, file, line);
    shim_abort();
}
DARWIN_SHIM(__assert_rtn)

// MARK: - Misc state

char *shim_strtok(char *string, const char *separators) {
    return strtok_r(string, separators, &darwin_libc_current()->strtok_last);
}
DARWIN_SHIM(strtok)

int shim_rand(void) {
    return rand_r(&darwin_libc_current()->rand_state);
}
DARWIN_SHIM(rand)

void shim_srand(unsigned int seed) {
    darwin_libc_current()->rand_state = seed;
}
DARWIN_SHIM(srand)

// The guest supports the C locale and UTF-8 locales, reported as en_US.UTF-8. iOS ships no named locales, only
// /usr/share/locale/UTF-8/LC_CTYPE, so a UTF-8 locale is that character type with every other category C.
static const char *guest_locale_name(const char *locale) {
    if (*locale == '\0') {
        const char *variables[] = {"LC_ALL", "LC_CTYPE", "LANG"};
        locale = "C";
        for (size_t index = 0; index < 3; ++index) {
            const char *value = darwin_getenv(variables[index]);
            if (value != nullptr && *value != '\0') {
                locale = value;
                break;
            }
        }
    }
    if (strcasestr(locale, "UTF-8") != nullptr || strcasestr(locale, "UTF8") != nullptr) {
        return "en_US.UTF-8";
    }
    return strcmp(locale, "C") == 0 || strcmp(locale, "POSIX") == 0 ? "C" : nullptr;
}

static locale_t host_locale(int mask, bool utf8, locale_t base) {
    locale_t locale = newlocale(mask & ~LC_CTYPE_MASK, "C", base);
    if (locale != nullptr && (mask & LC_CTYPE_MASK) != 0) {
        locale = newlocale(LC_CTYPE_MASK, utf8 ? "UTF-8" : "C", locale);
    }
    return locale;
}

locale_t shim_newlocale(int mask, const char *locale, locale_t base) {
    const char *name = locale == nullptr ? "C" : guest_locale_name(locale);
    if (name == nullptr) {
        errno = ENOENT;
        return nullptr;
    }
    return host_locale(mask, strcmp(name, "C") != 0, base);
}
DARWIN_SHIM(newlocale)

// Host functions such as mbrtowc follow the calling thread's locale, so each guest thread carries one.
void darwin_libc_thread_locale_apply(void) {
    darwin_libc *libc = darwin_libc_current();
    locale_t host = strcmp(libc->locale, "C") == 0 ? LC_GLOBAL_LOCALE : host_locale(LC_ALL_MASK, true, nullptr);
    if (host == nullptr) {
        return;
    }
    locale_t previous = uselocale(host);
    if (previous != LC_GLOBAL_LOCALE && previous != nullptr) {
        freelocale(previous);
    }
}

void darwin_libc_thread_locale_release(void) {
    locale_t previous = uselocale(LC_GLOBAL_LOCALE);
    if (previous != LC_GLOBAL_LOCALE && previous != nullptr) {
        freelocale(previous);
    }
}

char *shim_setlocale(int category, const char *locale) {
    (void)category;
    darwin_libc *libc = darwin_libc_current();
    if (locale == nullptr) {
        return libc->locale;
    }
    const char *name = guest_locale_name(locale);
    if (name == nullptr) {
        return nullptr;
    }
    snprintf(libc->locale, sizeof(libc->locale), "%s", name);
    darwin_libc_thread_locale_apply();
    return libc->locale;
}
DARWIN_SHIM(setlocale)

// MARK: - getopt

int shim_getopt(int argc, char *const argv[], const char *options) {
    darwin_libc *libc = darwin_libc_current();
    if (libc->optreset || libc->getopt_place == nullptr || *libc->getopt_place == '\0') {
        libc->optreset = 0;
        if (libc->optind >= argc || argv[libc->optind] == nullptr || argv[libc->optind][0] != '-') {
            libc->getopt_place = "";
            return -1;
        }
        if (argv[libc->optind][1] == '\0') {
            libc->getopt_place = "";
            return -1;
        }
        if (argv[libc->optind][1] == '-' && argv[libc->optind][2] == '\0') {
            libc->optind++;
            libc->getopt_place = "";
            return -1;
        }
        libc->getopt_place = argv[libc->optind] + 1;
    }
    const char *place = libc->getopt_place;
    int option = (unsigned char)*place++;
    const char *spec = option == ':' ? nullptr : strchr(options, option);
    bool silent = options[0] == ':' || (options[0] == '+' || options[0] == '-' ? options[1] == ':' : false);
    if (spec == nullptr) {
        libc->optopt = option;
        if (*place == '\0') {
            libc->optind++;
        }
        libc->getopt_place = place;
        if (libc->opterr && !silent) {
            shim_fprintf(libc->stderr_file, "%s: illegal option -- %c\n", libc->progname, option);
        }
        return '?';
    }
    if (spec[1] != ':') {
        libc->optarg = nullptr;
        if (*place == '\0') {
            libc->optind++;
        }
        libc->getopt_place = place;
        return option;
    }
    if (*place != '\0') {
        libc->optarg = (char *)place;
    } else if (spec[2] == ':') {
        libc->optarg = nullptr;
    } else if (++libc->optind >= argc) {
        libc->optopt = option;
        libc->getopt_place = "";
        if (silent) {
            return ':';
        }
        if (libc->opterr) {
            shim_fprintf(libc->stderr_file, "%s: option requires an argument -- %c\n", libc->progname, option);
        }
        return '?';
    } else {
        libc->optarg = argv[libc->optind];
    }
    libc->getopt_place = "";
    libc->optind++;
    return option;
}
DARWIN_SHIM(getopt)

static int getopt_long_common(int argc, char *const argv[], const char *options, const struct option *long_options,
                              int *index_out, bool long_only) {
    darwin_libc *libc = darwin_libc_current();
    if (libc->optind == 0) {
        libc->optind = 1;
        libc->optreset = 1;
    }
    bool in_cluster = libc->getopt_place != nullptr && *libc->getopt_place != '\0' && !libc->optreset;
    if (!in_cluster && libc->optind < argc && argv[libc->optind] != nullptr) {
        const char *argument = argv[libc->optind];
        bool is_long = argument[0] == '-' && argument[1] == '-' && argument[2] != '\0';
        bool is_single_long = long_only && argument[0] == '-' && argument[1] != '-' && argument[1] != '\0';
        if (is_long || is_single_long) {
            const char *name = argument + (is_long ? 2 : 1);
            const char *equals = strchr(name, '=');
            size_t length = equals == nullptr ? strlen(name) : (size_t)(equals - name);
            int match = -1;
            bool ambiguous = false;
            for (int index = 0; long_options[index].name != nullptr; ++index) {
                if (strncmp(long_options[index].name, name, length) != 0) {
                    continue;
                }
                if (strlen(long_options[index].name) == length) {
                    match = index;
                    ambiguous = false;
                    break;
                }
                ambiguous = match >= 0;
                match = match < 0 ? index : match;
            }
            if (match >= 0 && !ambiguous) {
                const struct option *option = &long_options[match];
                libc->optind++;
                libc->getopt_place = "";
                libc->optarg = nullptr;
                if (equals != nullptr) {
                    if (option->has_arg == no_argument) {
                        if (libc->opterr) {
                            shim_fprintf(libc->stderr_file, "%s: option doesn't take an argument -- %.*s\n",
                                         libc->progname, (int)length, name);
                        }
                        libc->optopt = option->val;
                        return '?';
                    }
                    libc->optarg = (char *)equals + 1;
                } else if (option->has_arg == required_argument) {
                    if (libc->optind >= argc) {
                        if (libc->opterr) {
                            shim_fprintf(libc->stderr_file, "%s: option requires an argument -- %s\n",
                                         libc->progname, option->name);
                        }
                        libc->optopt = option->val;
                        return options[0] == ':' ? ':' : '?';
                    }
                    libc->optarg = argv[libc->optind++];
                }
                if (index_out != nullptr) {
                    *index_out = match;
                }
                if (option->flag != nullptr) {
                    *option->flag = option->val;
                    return 0;
                }
                return option->val;
            }
            if (!is_single_long) {
                if (libc->opterr) {
                    shim_fprintf(libc->stderr_file, "%s: %s option -- %.*s\n", libc->progname,
                                 ambiguous ? "ambiguous" : "unrecognized", (int)length, name);
                }
                libc->optind++;
                libc->optopt = 0;
                return '?';
            }
        }
    }
    return shim_getopt(argc, argv, options);
}

int shim_getopt_long(int argc, char *const argv[], const char *options, const struct option *long_options,
                     int *index) {
    return getopt_long_common(argc, argv, options, long_options, index, false);
}
DARWIN_SHIM(getopt_long)

int shim_getopt_long_only(int argc, char *const argv[], const char *options, const struct option *long_options,
                          int *index) {
    return getopt_long_common(argc, argv, options, long_options, index, true);
}
DARWIN_SHIM(getopt_long_only)

// MARK: - err/warn

static void report(bool with_errno, int code, const char *format, va_list arguments) {
    darwin_libc *libc = darwin_libc_current();
    FILE *stream = libc->err_file != nullptr ? libc->err_file : libc->stderr_file;
    shim_fprintf(stream, "%s: ", libc->progname);
    if (format != nullptr) {
        shim_vfprintf(stream, format, arguments);
        if (with_errno) {
            shim_fputs(": ", stream);
        }
    }
    if (with_errno) {
        shim_fputs(strerror(code), stream);
    }
    shim_fputc('\n', stream);
}

[[noreturn]] static void report_exit(int status) {
    darwin_libc *libc = darwin_libc_current();
    if (libc->err_exit != nullptr) {
        libc->err_exit(status);
    } else if (libc->err_exit_block != nullptr) {
        libc->err_exit_block(status);
    }
    shim_exit(status);
}

void shim_err_set_file(void *file) {
    darwin_libc_current()->err_file = file;
}
DARWIN_SHIM(err_set_file)

void shim_err_set_exit(void (*function)(int)) {
    darwin_libc *libc = darwin_libc_current();
    libc->err_exit = function;
    libc->err_exit_block = nullptr;
}
DARWIN_SHIM(err_set_exit)

void shim_err_set_exit_b(void (^block)(int)) {
    darwin_libc *libc = darwin_libc_current();
    libc->err_exit = nullptr;
    libc->err_exit_block = block == nullptr ? nullptr : Block_copy(block);
}
DARWIN_SHIM(err_set_exit_b)

void shim_vwarnc(int code, const char *format, va_list arguments) {
    report(true, code, format, arguments);
}
DARWIN_SHIM(vwarnc)

void shim_vwarn(const char *format, va_list arguments) {
    report(true, errno, format, arguments);
}
DARWIN_SHIM(vwarn)

void shim_vwarnx(const char *format, va_list arguments) {
    report(false, 0, format, arguments);
}
DARWIN_SHIM(vwarnx)

[[noreturn]] void shim_verrc(int status, int code, const char *format, va_list arguments) {
    report(true, code, format, arguments);
    report_exit(status);
}
DARWIN_SHIM(verrc)

[[noreturn]] void shim_verr(int status, const char *format, va_list arguments) {
    shim_verrc(status, errno, format, arguments);
}
DARWIN_SHIM(verr)

[[noreturn]] void shim_verrx(int status, const char *format, va_list arguments) {
    report(false, 0, format, arguments);
    report_exit(status);
}
DARWIN_SHIM(verrx)

void shim_warnc(int code, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    shim_vwarnc(code, format, arguments);
    va_end(arguments);
}
DARWIN_SHIM(warnc)

void shim_warn(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    shim_vwarn(format, arguments);
    va_end(arguments);
}
DARWIN_SHIM(warn)

void shim_warnx(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    shim_vwarnx(format, arguments);
    va_end(arguments);
}
DARWIN_SHIM(warnx)

[[noreturn]] void shim_errc(int status, int code, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    shim_verrc(status, code, format, arguments);
}
DARWIN_SHIM(errc)

[[noreturn]] void shim_err(int status, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    shim_verr(status, format, arguments);
}
DARWIN_SHIM(err)

[[noreturn]] void shim_errx(int status, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    shim_verrx(status, format, arguments);
}
DARWIN_SHIM(errx)

void shim_perror(const char *message) {
    darwin_libc *libc = darwin_libc_current();
    int code = errno;
    if (message != nullptr && *message != '\0') {
        shim_fprintf(libc->stderr_file, "%s: %s\n", message, strerror(code));
    } else {
        shim_fprintf(libc->stderr_file, "%s\n", strerror(code));
    }
}
DARWIN_SHIM(perror)

// MARK: - system and popen

int shim_system(const char *command) {
    if (command == nullptr) {
        return 1;
    }
    char *argv[] = {"sh", "-c", (char *)command, nullptr};
    pid_t pid;
    int error = shim_posix_spawn(&pid, "/bin/sh", nullptr, nullptr, argv, darwin_libc_current()->environ);
    if (error != 0) {
        return 127 << 8;
    }
    int status = 0;
    while (shim_waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return status;
}
DARWIN_SHIM(system)

typedef struct {
    FILE *file;
    pid_t pid;
} popen_entry;

static popen_entry popen_entries[64];
static pthread_mutex_t popen_lock = PTHREAD_MUTEX_INITIALIZER;

FILE *shim_popen(const char *command, const char *mode) {
    bool read_mode = mode[0] == 'r';
    int fds[2];
    if (shim_pipe(fds) != 0) {
        return nullptr;
    }
    posix_spawn_file_actions_t actions;
    shim_posix_spawn_file_actions_init(&actions);
    shim_posix_spawn_file_actions_adddup2(&actions, read_mode ? fds[1] : fds[0], read_mode ? 1 : 0);
    shim_posix_spawn_file_actions_addclose(&actions, fds[0]);
    shim_posix_spawn_file_actions_addclose(&actions, fds[1]);
    char *argv[] = {"sh", "-c", (char *)command, nullptr};
    pid_t pid;
    int error = shim_posix_spawn(&pid, "/bin/sh", &actions, nullptr, argv, darwin_libc_current()->environ);
    shim_posix_spawn_file_actions_destroy(&actions);
    shim_close(read_mode ? fds[1] : fds[0]);
    if (error != 0) {
        shim_close(read_mode ? fds[0] : fds[1]);
        errno = error;
        return nullptr;
    }
    FILE *file = shim_fdopen(read_mode ? fds[0] : fds[1], read_mode ? "r" : "w");
    pthread_mutex_lock(&popen_lock);
    for (size_t index = 0; index < 64; ++index) {
        if (popen_entries[index].file == nullptr) {
            popen_entries[index] = (popen_entry){.file = file, .pid = pid};
            break;
        }
    }
    pthread_mutex_unlock(&popen_lock);
    return file;
}
DARWIN_SHIM(popen)

int shim_fclose(FILE *file);

int shim_pclose(FILE *file) {
    pid_t pid = -1;
    pthread_mutex_lock(&popen_lock);
    for (size_t index = 0; index < 64; ++index) {
        if (popen_entries[index].file == file) {
            pid = popen_entries[index].pid;
            popen_entries[index].file = nullptr;
            break;
        }
    }
    pthread_mutex_unlock(&popen_lock);
    shim_fclose(file);
    if (pid < 0) {
        errno = ECHILD;
        return -1;
    }
    int status = 0;
    while (shim_waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return status;
}
DARWIN_SHIM(pclose)

static int words_check(const char *words, int flags) {
    bool pending = false;
    bool single = false;
    bool dual = false;
    for (char c; (c = *words++) != '\0';) {
        bool escaped = pending;
        pending = false;
        switch (c) {
        case '\\':
            pending = !single && !escaped;
            break;
        case '\'':
            single ^= !escaped && !dual;
            break;
        case '"':
            dual ^= !escaped && !single;
            break;
        case '`':
            if (escaped || single) {
                break;
            }
            if ((flags & WRDE_NOCMD) != 0) {
                return WRDE_CMDSUB;
            }
            while ((c = *words++) != '\0' && c != '`') {
                if (c == '\\' && (c = *words++) == '\0') {
                    break;
                }
            }
            if (c == '\0') {
                return WRDE_SYNTAX;
            }
            break;
        case '|':
        case '&':
        case ';':
        case '<':
        case '>':
        case '{':
        case '}':
        case '(':
        case ')':
        case '\n':
            if (!escaped && !single && !dual) {
                return WRDE_BADCHAR;
            }
            break;
        case '$': {
            char open = *words;
            if (escaped || single || (open != '(' && open != '{')) {
                break;
            }
            if (open == '(' && (flags & WRDE_NOCMD) != 0 && words[1] != '(') {
                return WRDE_CMDSUB;
            }
            char close = open == '(' ? ')' : '}';
            int level = 1;
            for (words++; level > 0 && (c = *words++) != '\0';) {
                if (c == '\\' && (c = *words++) == '\0') {
                    break;
                }
                level += c == open ? 1 : c == close ? -1 : 0;
            }
            if (level != 0) {
                return WRDE_SYNTAX;
            }
            break;
        }
        default:
            break;
        }
    }
    return pending || single || dual ? WRDE_SYNTAX : 0;
}

int shim_wordexp(const char *words, wordexp_t *result, int flags) {
    int error = words_check(words, flags);
    if (error != 0) {
        return error;
    }
    int fds[2];
    if (shim_pipe(fds) != 0) {
        return WRDE_NOSPACE;
    }
    posix_spawn_file_actions_t actions;
    shim_posix_spawn_file_actions_init(&actions);
    shim_posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
    shim_posix_spawn_file_actions_addclose(&actions, fds[0]);
    shim_posix_spawn_file_actions_addclose(&actions, fds[1]);
    if ((flags & WRDE_SHOWERR) == 0) {
        shim_posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    }
    char *argv[] = {"sh", (flags & WRDE_UNDEF) != 0 ? "-u" : "+u", "-c",
                    "eval \"set -- $1\" && for word do printf '%s\\0' \"$word\"; done", "sh", (char *)words, nullptr};
    pid_t pid;
    int spawned = shim_posix_spawn(&pid, "/bin/sh", &actions, nullptr, argv, darwin_libc_current()->environ);
    shim_posix_spawn_file_actions_destroy(&actions);
    shim_close(fds[1]);
    char *output = nullptr;
    size_t length = 0;
    size_t capacity = 0;
    for (ssize_t count = 1; spawned == 0 && count > 0;) {
        if (length == capacity) {
            capacity = capacity == 0 ? 256 : capacity * 2;
            output = shim_realloc(output, capacity);
        }
        count = darwin_fd_read(fds[0], output + length, capacity - length);
        if (count > 0) {
            length += (size_t)count;
        } else if (count < 0 && errno == EINTR) {
            count = 1;
        }
    }
    shim_close(fds[0]);
    int status = 0;
    while (spawned == 0 && shim_waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (spawned != 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        darwin_free(output);
        return spawned != 0 ? WRDE_NOSPACE : (flags & WRDE_UNDEF) != 0 ? WRDE_BADVAL : WRDE_SYNTAX;
    }
    size_t offset = (flags & WRDE_DOOFFS) != 0 ? result->we_offs : 0;
    size_t kept = (flags & WRDE_APPEND) != 0 ? result->we_wordc : 0;
    size_t kept_bytes = 0;
    for (size_t index = 0; index < kept; ++index) {
        kept_bytes += strlen(result->we_wordv[offset + index]) + 1;
    }
    size_t added = 0;
    for (size_t index = 0; index < length; ++index) {
        added += output[index] == '\0';
    }
    size_t slots = offset + kept + added + 1;
    char **vector = darwin_malloc(slots * sizeof(char *) + kept_bytes + length);
    if (vector == nullptr) {
        darwin_free(output);
        return WRDE_NOSPACE;
    }
    char *strings = (char *)(vector + slots);
    memset(vector, 0, offset * sizeof(char *));
    for (size_t index = 0; index < kept; ++index) {
        size_t size = strlen(result->we_wordv[offset + index]) + 1;
        memcpy(strings, result->we_wordv[offset + index], size);
        vector[offset + index] = strings;
        strings += size;
    }
    memcpy(strings, output, length);
    darwin_free(output);
    for (size_t index = 0; index < added; ++index) {
        vector[offset + kept + index] = strings;
        strings += strlen(strings) + 1;
    }
    vector[slots - 1] = nullptr;
    if ((flags & (WRDE_APPEND | WRDE_REUSE)) != 0) {
        darwin_free(result->we_wordv);
    }
    result->we_wordv = vector;
    result->we_wordc = kept + added;
    return 0;
}
DARWIN_SHIM(wordexp)

void shim_wordfree(wordexp_t *result) {
    if (result == nullptr) {
        return;
    }
    darwin_free(result->we_wordv);
    result->we_wordv = nullptr;
    result->we_wordc = 0;
}
DARWIN_SHIM(wordfree)

// MARK: - dispatch

static const long dispatch_once_done = ~0L;

void shim_dispatch_once_f(long *predicate, void *context, void (*function)(void *)) {
    _Atomic long *state = (_Atomic long *)predicate;
    long current = atomic_load_explicit(state, memory_order_acquire);
    if (current == dispatch_once_done) {
        return;
    }
    long expected = 0;
    if (atomic_compare_exchange_strong_explicit(state, &expected, 1, memory_order_acquire, memory_order_acquire)) {
        darwin_guest_call_function(function, context);
        atomic_store_explicit(state, dispatch_once_done, memory_order_release);
        darwin_futex_wake((_Atomic uint32_t *)state, UINT32_MAX);
        return;
    }
    while ((current = atomic_load_explicit(state, memory_order_acquire)) != dispatch_once_done) {
        if (darwin_futex_wait((_Atomic uint32_t *)state, (uint32_t)current, nullptr) == DARWIN_FUTEX_INTERRUPTED) {
            darwin_signals_deliver();
        }
    }
}
DARWIN_SHIM(dispatch_once_f)

typedef struct {
    void *isa;
    int flags;
    int reserved;
    void (*invoke)(void *block);
} dispatch_block_layout;

static void dispatch_block_invoke(void *block) {
    ((dispatch_block_layout *)block)->invoke(block);
}

void shim_dispatch_once(long *predicate, void *block) {
    shim_dispatch_once_f(predicate, block, dispatch_block_invoke);
}
DARWIN_SHIM(dispatch_once)

// MARK: - dyld

uint32_t shim__dyld_image_count(void) {
    return (uint32_t)darwin_domain_current()->image_count;
}
DARWIN_SHIM(_dyld_image_count)

const struct mach_header *shim__dyld_get_image_header(uint32_t index) {
    darwin_domain *domain = darwin_domain_current();
    return index < domain->image_count ? (const struct mach_header *)domain->images[index]->base : nullptr;
}
DARWIN_SHIM(_dyld_get_image_header)

const char *shim__dyld_get_image_name(uint32_t index) {
    darwin_domain *domain = darwin_domain_current();
    return index < domain->image_count ? domain->images[index]->path : nullptr;
}
DARWIN_SHIM(_dyld_get_image_name)

// dyld's checks of the macOS release that the program requires or was built with, for a release of one platform or for
// a set of releases across platforms, which dyld's table maps to a release of each platform.
typedef struct {
    uint32_t platform;
    uint32_t version;
} dyld_build_version_t;

enum : uint32_t {
    VERSION_SET = 0xFFFFFFFF,
};

typedef bool (*version_token_at_least)(uint64_t token, dyld_build_version_t version);

static version_token_at_least host_token_at_least;

// dyld_version_token_at_least() of the host's dyld (iOS 18 and later), the one check of dyld that takes the macOS
// release of a set from its table on another platform: that of the token, whose layout, a dyld_build_version_t, this
// confirms against the token of the host's own program.
static void host_token_load(void) {
    uint64_t (*sdk_token)(void) = dlsym(RTLD_DEFAULT, "dyld_get_program_sdk_version_token");
    uint32_t (*active_platform)(void) = dlsym(RTLD_DEFAULT, "dyld_get_active_platform");
    uint32_t (*sdk_version)(void) = dlsym(RTLD_DEFAULT, "dyld_get_program_sdk_version");
    version_token_at_least at_least = dlsym(RTLD_DEFAULT, "dyld_version_token_at_least");
    if (sdk_token == nullptr || active_platform == nullptr || sdk_version == nullptr || at_least == nullptr) {
        return;
    }
    uint64_t token = sdk_token();
    dyld_build_version_t own = {.platform = active_platform(), .version = sdk_version()};
    if (memcmp(&token, &own, sizeof(token)) == 0) {
        host_token_at_least = at_least;
    }
}

static bool program_at_least(const char *check, dyld_build_version_t version, bool sdk) {
    const darwin_image *program = darwin_domain_current()->main_image;
    if (program == nullptr) {
        return false;
    }
    uint32_t release = sdk ? program->sdk_version : program->minimum_version;
    if (version.platform != VERSION_SET) {
        return version.platform == PLATFORM_MACOS && release >= version.version;
    }
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, host_token_load);
    if (host_token_at_least == nullptr) {
        char message[256];
        snprintf(message, sizeof(message),
                 "dyld: %s(): the host's dyld has no macOS release for the version set 0x%08X before iOS 18", check,
                 version.version);
        darwin_process_terminate(SIGABRT, message);
    }
    dyld_build_version_t program_version = {.platform = PLATFORM_MACOS, .version = release};
    uint64_t token;
    memcpy(&token, &program_version, sizeof(token));
    return host_token_at_least(token, version);
}

bool shim_dyld_program_minos_at_least(dyld_build_version_t version) {
    return program_at_least("dyld_program_minos_at_least", version, false);
}
DARWIN_SHIM(dyld_program_minos_at_least)

bool shim_dyld_program_sdk_at_least(dyld_build_version_t version) {
    return program_at_least("dyld_program_sdk_at_least", version, true);
}
DARWIN_SHIM(dyld_program_sdk_at_least)

uint32_t shim_dyld_get_program_sdk_version(void) {
    const darwin_image *program = darwin_domain_current()->main_image;
    return program == nullptr ? 0 : program->sdk_version;
}
DARWIN_SHIM(dyld_get_program_sdk_version)

intptr_t shim__dyld_get_image_vmaddr_slide(uint32_t index) {
    darwin_domain *domain = darwin_domain_current();
    if (index >= domain->image_count) {
        return 0;
    }
    return (intptr_t)domain->images[index]->base - (intptr_t)domain->images[index]->vm_base;
}
DARWIN_SHIM(_dyld_get_image_vmaddr_slide)

static const char *dl_error_message;
static char *dl_error_storage;

static bool guest_image(darwin_domain *domain, const void *handle) {
    for (size_t index = 0; index < domain->image_count; ++index) {
        if (domain->images[index] == handle) {
            return true;
        }
    }
    return false;
}

static bool image_symbol(darwin_image *image, const char *mangled, uintptr_t *address) {
    if (darwin_image_lookup(image, mangled, address)) {
        return true;
    }
    for (uint32_t index = 0; index < image->dep_count; ++index) {
        if (image->deps[index].kind == DARWIN_DEP_IMAGE && darwin_image_lookup(image->deps[index].image, mangled, address)) {
            return true;
        }
    }
    return false;
}

void *shim_dlsym(void *handle, const char *name) {
    darwin_domain *domain = darwin_domain_current();
    char mangled[512];
    snprintf(mangled, sizeof(mangled), "_%s", name);
    uintptr_t address = 0;
    if (handle == RTLD_DEFAULT || handle == RTLD_NEXT || handle == RTLD_SELF || handle == RTLD_MAIN_ONLY) {
        for (size_t index = 0; index < domain->image_count; ++index) {
            if (darwin_image_lookup(domain->images[index], mangled, &address)) {
                return (void *)address;
            }
        }
        if (darwin_libsystem_resolve(domain, mangled, &address) && !darwin_missing_symbol_range(address)) {
            return (void *)address;
        }
        dl_error_message = "symbol not found";
        return nullptr;
    }
    if (guest_image(domain, handle)) {
        if (image_symbol(handle, mangled, &address)) {
            return (void *)address;
        }
        dl_error_message = "symbol not found";
        return nullptr;
    }
    if (darwin_host_library_is(handle)) {
        if (darwin_host_library_lookup(domain, handle, mangled, &address)) {
            return (void *)address;
        }
        // dlsym(3) searches the libraries the library loaded too.
        void *symbol = dlsym(darwin_host_library_handle(handle), name);
        if (symbol != nullptr) {
            return symbol;
        }
    }
    dl_error_message = "symbol not found";
    return nullptr;
}
DARWIN_SHIM(dlsym)

void *shim_dlopen(const char *path, int mode) {
    if (path == nullptr) {
        return RTLD_DEFAULT;
    }
    if (darwin_host_library_path(path) != nullptr) {
        void *handle = darwin_host_library_open(path);
        dl_error_message = handle == nullptr ? "image not found" : nullptr;
        return handle;
    }
    darwin_domain *domain = darwin_domain_current();
    if ((mode & RTLD_NOLOAD) != 0) {
        for (size_t index = 0; index < domain->image_count; ++index) {
            if (strcmp(domain->images[index]->path, path) == 0) {
                return domain->images[index];
            }
        }
    }
    char *error = nullptr;
    darwin_image *image = (mode & RTLD_NOLOAD) != 0 ? nullptr : darwin_load_library(domain, path, &error);
    if (image != nullptr) {
        return image;
    }
    void *handle = path[0] == '/' ? darwin_host_library_open(path) : nullptr;
    if (handle == nullptr) {
        free(dl_error_storage);
        dl_error_storage = error;
        error = nullptr;
        dl_error_message = dl_error_storage != nullptr ? dl_error_storage : "image not found";
    }
    free(error);
    return handle;
}
DARWIN_SHIM(dlopen)

int shim_dlclose(void *handle) {
    (void)handle;
    return 0;
}
DARWIN_SHIM(dlclose)

char *shim_dlerror(void) {
    const char *message = dl_error_message;
    dl_error_message = nullptr;
    return (char *)message;
}
DARWIN_SHIM(dlerror)

int shim_dladdr(const void *address, Dl_info *info) {
    address = (const void *)darwin_guest_address((uintptr_t)address);
    darwin_domain *domain = darwin_domain_current();
    darwin_image *image = darwin_image_containing(domain, (uintptr_t)address);
    if (image == nullptr) {
        return dladdr(address, info);
    }
    *info = (Dl_info){.dli_fname = image->path, .dli_fbase = (void *)image->base};
    return 1;
}
DARWIN_SHIM(dladdr)

// MARK: - Time

int shim_settimeofday(const struct timeval *time, const struct timezone *zone) {
    (void)time;
    (void)zone;
    errno = EPERM;
    return -1;
}
DARWIN_SHIM(settimeofday)

[[noreturn]] void shim__Exit(int status) {
    shim__exit(status);
}
DARWIN_SHIM(_Exit)

// MARK: - Functions newer than the host

char *shim_strchrnul(const char *string, int character) {
    while (*string != '\0' && *string != (char)character) {
        string++;
    }
    return (char *)string;
}
DARWIN_SHIM(strchrnul)
