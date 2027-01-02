#include "runner/sandbox/sandbox.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/process/procinfo.h"
#include "runner/shim.h"
#include "shared/allocation.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

// The profiles of sandbox_init(3)'s SANDBOX_NAMED, as far as they restrict writes and the network.
static const struct {
    const char *name;
    const char *profile;
} named_profiles[] = {
    {"no-internet", "(version 1) (allow default) (deny network*) "
                    "(allow network* (local unix-socket) (remote unix-socket))"},
    {"no-network", "(version 1) (allow default) (deny network*)"},
    {"no-write", "(version 1) (allow default) (deny file-write*)"},
    {"no-write-except-temporary", "(version 1) (allow default) (deny file-write*) "
                                  "(allow file-write* (subpath \"/private/tmp\") (subpath \"/private/var/tmp\") "
                                  "(regex #\"^/private/var/folders/[^/]+/[^/]+/(C|T)/\"))"},
    {"pure-computation", "(version 1) (deny default)"},
};

enum : uint64_t {
    SANDBOX_NAMED = 0x0001,
    SANDBOX_NAMED_BUILTIN = 0x0002,
    SANDBOX_NAMED_EXTERNAL = 0x0003,
    SANDBOX_NAMED_KERNEL = 0x0004,
    SANDBOX_NAMED_MASK = 0x000f,
};

static void error_set(char **errorbuf, const char *message) {
    if (errorbuf != nullptr) {
        *errorbuf = guest_strdup(message);
    }
}

static char *read_guest_profile(const char *guest_path) {
    int fd = shim_open(guest_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return nullptr;
    }
    struct stat info;
    char *content = nullptr;
    if (shim_fstat(fd, &info) == 0) {
        if (!S_ISREG(info.st_mode)) {
            errno = EINVAL;
        } else {
            content = runtime_malloc((size_t)info.st_size + 1);
        }
    }
    for (size_t offset = 0; content != nullptr;) {
        ssize_t count = darwin_fd_read(fd, content + offset, (size_t)info.st_size - offset);
        if (count > 0) {
            offset += (size_t)count;
        } else if (count == 0) {
            content[offset] = '\0';
            break;
        } else if (errno != EINTR) {
            runtime_free(content);
            content = nullptr;
        }
    }
    darwin_close_keep_errno(fd);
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
        if (snprintf(candidate, sizeof(candidate), "%s/%s%s", directories[index], profile, has_extension ? "" : ".sb") <
            (int)sizeof(candidate)) {
            *allocated = read_guest_profile(candidate);
            if (*allocated != nullptr) {
                return *allocated;
            }
        }
    }
    return nullptr;
}

static void free_parameters(char **parameters) {
    for (size_t i = 0; parameters != nullptr && parameters[i] != nullptr; ++i) {
        runtime_free(parameters[i]);
    }
    runtime_free(parameters);
}

static char **copy_parameters(const char *const *parameters) {
    size_t count = 0;
    while (parameters != nullptr && parameters[count] != nullptr) {
        ++count;
    }
    char **copy = runtime_calloc(count + 1, sizeof(*copy));
    for (size_t i = 0; copy != nullptr && i < count; ++i) {
        copy[i] = runtime_strdup(parameters[i]);
        if (copy[i] == nullptr) {
            free_parameters(copy);
            return nullptr;
        }
    }
    return copy;
}

static int apply(const char *program_source, const char *const *program_parameters, char **error) {
    char *source = runtime_strdup(program_source);
    char **parameters = copy_parameters(program_parameters);
    int code = source == nullptr || parameters == nullptr
                   ? ENOMEM
                   : darwin_sandbox_apply(source, (const char *const *)parameters, error);
    free_parameters(parameters);
    runtime_free(source);
    return code;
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
    if (source == nullptr) {
        error_set(errorbuf, "profile not found");
        errno = EINVAL;
        return -1;
    }
    char *error = nullptr;
    int code = apply(source, parameters, &error);
    runtime_free(loaded);
    if (code) {
        error_set(errorbuf, error ?: strerror(code));
        runtime_free(error);
        errno = code;
        return -1;
    }
    return 0;
}
DARWIN_SHIM(sandbox_init_with_parameters)

int shim_sandbox_init(const char *profile, uint64_t flags, char **errorbuf) {
    return shim_sandbox_init_with_parameters(profile, flags, nullptr, errorbuf);
}
DARWIN_SHIM(sandbox_init)

void shim_sandbox_free_error(char *errorbuf) {
    guest_free(errorbuf);
}
DARWIN_SHIM(sandbox_free_error)

enum : int {
    SANDBOX_FILTER_PATH = 1,
    SANDBOX_FILTER_TYPE_MASK = 0xffff,
};

static int check(pid_t pid, const char *operation, int type, va_list arguments) {
    if (operation == nullptr) {
        return darwin_sandbox_check(pid, nullptr, false, nullptr);
    }
    char name[PATH_MAX];
    if (strlcpy(name, operation, sizeof(name)) >= sizeof(name)) {
        return shim_fail(ENAMETOOLONG);
    }
    bool names_path = (type & SANDBOX_FILTER_TYPE_MASK) == SANDBOX_FILTER_PATH;
    return darwin_sandbox_check(pid, name, names_path, names_path ? va_arg(arguments, const char *) : nullptr);
}

int shim_sandbox_check(pid_t pid, const char *operation, int type, ...) {
    va_list arguments;
    va_start(arguments, type);
    int result = check(pid, operation, type, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(sandbox_check)

static int shim_sandbox_check_by_audit_token(audit_token_t token, const char *operation, int type, ...) {
    pid_t pid = darwin_token_member(&token);
    if (!pid) {
        return shim_fail(ESRCH);
    }
    va_list arguments;
    va_start(arguments, type);
    int result = check(pid, operation, type, arguments);
    va_end(arguments);
    return result;
}
DARWIN_SHIM(sandbox_check_by_audit_token)
