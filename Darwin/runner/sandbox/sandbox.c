#include "runner/sandbox/sandbox.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/process/procinfo.h"
#include "runner/runtime.h"
#include "runner/sandbox/profile.h"
#include "runner/shim.h"
#include "shared/files.h"
#include "shared/hold.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static _Atomic(darwin_profile *) active;

static darwin_vnode_types vnode_types(const darwin_node *node, mode_t type) {
    const darwin_mount *mount = node->mount;
    // XNU leaves the vnodes of /dev/fd without a type, except those of pipes and sockets.
    if (mount->options.fd_directory == DARWIN_FD_DIR_PROCESS && strcmp(node->rel, mount->leaf) != 0 &&
        !S_ISFIFO(type) && !S_ISSOCK(type)) {
        return DARWIN_VNODE_NONE;
    }
    switch (type & S_IFMT) {
    case S_IFREG:
        return DARWIN_VNODE_REGULAR_FILE;
    case S_IFDIR:
        return DARWIN_VNODE_DIRECTORY;
    case S_IFBLK:
        return DARWIN_VNODE_BLOCK_DEVICE;
    case S_IFCHR:
        return strcmp(mount->guest, "/dev/tty") == 0 || strcmp(mount->guest, "/dev/ptmx") == 0
                   ? DARWIN_VNODE_CHARACTER_DEVICE | DARWIN_VNODE_TTY
                   : DARWIN_VNODE_CHARACTER_DEVICE;
    case S_IFLNK:
        return DARWIN_VNODE_SYMLINK;
    case S_IFSOCK:
        return DARWIN_VNODE_SOCKET;
    case S_IFIFO:
        return DARWIN_VNODE_FIFO;
    default:
        return DARWIN_VNODE_NONE;
    }
}

static _Atomic uint64_t *pty_extensions(const struct stat *slave) {
    return darwin_runtime.registry->pty_extensions[(uint32_t)minor(slave->st_rdev) % DARWIN_PTY_COUNT];
}

static uint64_t pty_extension(uint32_t identity, uint32_t sandbox) {
    return (uint64_t)identity << 32 | sandbox;
}

static bool pty_extension_held(const darwin_profile *sandbox, const struct stat *slave) {
    uint32_t identity;
    if (!darwin_terminal_identity(slave, &identity)) {
        return false;
    }
    const _Atomic uint64_t *extensions = pty_extensions(slave);
    for (size_t index = 0; index < DARWIN_PTY_EXTENSIONS; ++index) {
        if (extensions[index] == pty_extension(identity, sandbox->sandbox)) {
            return true;
        }
    }
    return false;
}

void darwin_sandbox_issue_pty(const struct stat *slave) {
    const darwin_profile *sandbox = atomic_load(&active);
    uint32_t identity;
    if (sandbox == nullptr || !darwin_profile_allows(sandbox, "pseudo-tty", &(darwin_profile_target){}) ||
        !darwin_terminal_identity(slave, &identity)) {
        return;
    }
    _Atomic uint64_t *extensions = pty_extensions(slave);
    uint64_t extension = pty_extension(identity, sandbox->sandbox);
    for (size_t index = 0; index < DARWIN_PTY_EXTENSIONS; ++index) {
        uint64_t current = extensions[index];
        // Those of an earlier terminal with the same number are void.
        while (current >> 32 != identity) {
            if (atomic_compare_exchange_weak(&extensions[index], &current, extension)) {
                return;
            }
        }
        if (current == extension) {
            return;
        }
    }
}

static bool profile_permits(const darwin_profile *sandbox, const char *operation, const char *path,
                            const darwin_node *node, darwin_vnode_types types) {
    darwin_profile_target target = {
        .path = path,
        .types = types,
        .pty = (types & DARWIN_VNODE_CHARACTER_DEVICE) != 0 && pty_extension_held(sandbox, &node->host),
    };
    return darwin_profile_allows(sandbox, operation, &target);
}

bool darwin_sandbox_permits(const char *operation, const darwin_node *node, mode_t type) {
    darwin_profile *sandbox = atomic_load_explicit(&active, memory_order_acquire);
    if (sandbox == nullptr ||
        profile_permits(sandbox, operation, guest_display(node->guest), node, vnode_types(node, type))) {
        return true;
    }
    errno = EPERM;
    return false;
}

bool darwin_sandbox_permits_network(const char *operation, int fd, const struct sockaddr *local,
                                    const struct sockaddr *remote, const char *path) {
    const darwin_profile *sandbox = atomic_load_explicit(&active, memory_order_acquire);
    if (sandbox == nullptr) {
        return true;
    }
    int saved = errno;
    struct sockaddr_storage bound = {};
    socklen_t length = sizeof(bound);
    if (local == nullptr && getsockname(fd, (struct sockaddr *)&bound, &length) == 0) {
        local = (const struct sockaddr *)&bound;
    }
    int type = 0;
    getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &(socklen_t){sizeof(type)});
    darwin_profile_target target = {
        .path = path,
        .local = local,
        .remote = remote,
        .protocol = type == SOCK_STREAM  ? IPPROTO_TCP
                    : type == SOCK_DGRAM ? IPPROTO_UDP
                                         : 0,
    };
    errno = saved;
    return darwin_profile_allows(sandbox, operation, &target) || shim_fail(EPERM) == 0;
}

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
    char *content = nullptr;
    if (shim_fstat(fd, &info) == 0) {
        if (!S_ISREG(info.st_mode)) {
            errno = EINVAL;
        } else {
            content = malloc((size_t)info.st_size + 1);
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
            free(content);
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
    darwin_profile *sandbox = darwin_profile_compile(source, parameters, &error);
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
    darwin_mutex_lock(&darwin_locks.exec);
    sandbox->outer = atomic_load(&active);
    if (sandbox->outer) {
        sandbox->sandbox = sandbox->outer->sandbox;
        asprintf(&sandbox->encoded, "%s%zu:%zu:%s", sandbox->outer->encoded, count, strlen(source), source);
    } else {
        sandbox->sandbox = atomic_fetch_add(&darwin_runtime.registry->sandbox_count, 1) + 1;
        asprintf(&sandbox->encoded, "%u:%zu:%zu:%s", sandbox->sandbox, count, strlen(source), source);
    }
    free(loaded);
    for (size_t i = 0; i < count; ++i) {
        char *previous = sandbox->encoded;
        asprintf(&sandbox->encoded, "%s%zu:%s", previous, strlen(parameters[i]), parameters[i]);
        free(previous);
    }
    darwin_program program = {};
    int code = darwin_program_read(&darwin_runtime, darwin_self, &program);
    if (!code) {
        program.sandbox = sandbox->encoded;
        code = darwin_program_write(&darwin_runtime, darwin_self, &program);
        darwin_program_free(&program);
    }
    if (!code) {
        atomic_store(&active, sandbox);
    }
    darwin_mutex_unlock(&darwin_locks.exec);
    if (code) {
        sandbox->outer = nullptr;
        darwin_profile_free(sandbox);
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

static darwin_profile *decode(const char *profile) {
    const char *cursor = profile;
    uint32_t name = (uint32_t)read_size(&cursor);
    darwin_profile *sandbox = nullptr;
    while (*cursor != '\0') {
        size_t count = read_size(&cursor);
        char *source = read_text(&cursor);
        char **parameters = calloc(count + 1, sizeof(char *));
        for (size_t i = 0; i < count; ++i) {
            parameters[i] = read_text(&cursor);
        }
        char *error = nullptr;
        darwin_profile *next = darwin_profile_compile(source, (const char *const *)parameters, &error);
        free(source);
        for (size_t i = 0; i < count; ++i) {
            free(parameters[i]);
        }
        free(parameters);
        if (next == nullptr) {
            free(error);
            darwin_profile_free(sandbox);
            return nullptr;
        }
        next->sandbox = name;
        next->outer = sandbox;
        sandbox = next;
    }
    if (sandbox != nullptr) {
        sandbox->encoded = strdup(profile);
    }
    return sandbox;
}

int darwin_sandbox_load(const char *profile) {
    darwin_profile *sandbox = decode(profile);
    if (sandbox == nullptr) {
        return EINVAL;
    }
    atomic_store(&active, sandbox);
    return 0;
}

const char *darwin_sandbox_profile(void) {
    const darwin_profile *sandbox = atomic_load(&active);
    return sandbox == nullptr ? nullptr : sandbox->encoded;
}

int shim_sandbox_init(const char *profile, uint64_t flags, char **errorbuf) {
    return shim_sandbox_init_with_parameters(profile, flags, nullptr, errorbuf);
}
DARWIN_SHIM(sandbox_init)

void shim_sandbox_free_error(char *errorbuf) {
    free(errorbuf);
}
DARWIN_SHIM(sandbox_free_error)

// 1 when `pid`'s sandbox denies `operation`, or with no operation when `pid` has a sandbox.
static int check(pid_t pid, const char *operation, int type, va_list arguments) {
    darwin_profile *sandbox = atomic_load(&active);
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
        const char *path = va_arg(arguments, const char *);
        DARWIN_NODE(node);
        bool resolved = darwin_node_resolve_at(AT_FDCWD, path, true, &node);
        const char *target = !resolved || node.guest[0] == '\0' ? path : node.guest;
        darwin_vnode_types types = resolved && node.exists ? vnode_types(&node, node.host.st_mode) : DARWIN_VNODE_NONE;
        result = profile_permits(sandbox, operation, target, &node, types) ? 0 : 1;
    } else if (sandbox != nullptr && strncmp(operation, "network", strlen("network")) == 0) {
        const char *path =
            (type & SANDBOX_FILTER_TYPE_MASK) == SANDBOX_FILTER_PATH ? va_arg(arguments, const char *) : nullptr;
        result = darwin_profile_allows(sandbox, operation, &(darwin_profile_target){.path = path}) ? 0 : 1;
    }
    if (pid != getpid()) {
        darwin_profile_free(sandbox);
    }
    return result;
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
