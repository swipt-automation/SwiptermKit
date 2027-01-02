#include "runner/sandbox/sandbox.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/kernel.h"
#include "runner/runtime.h"
#include "runner/sandbox/profile.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/copy.h"
#include "shared/files.h"
#include "shared/lock.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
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
DARWIN_ENTRY(darwin_sandbox_permits)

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

static void free_parameters(char **parameters) {
    for (size_t i = 0; parameters != nullptr && parameters[i] != nullptr; ++i) {
        runtime_free(parameters[i]);
    }
    runtime_free(parameters);
}

int darwin_sandbox_apply(const char *source, const char *const *parameters, char **error) {
    darwin_profile *sandbox = darwin_profile_compile(source, parameters, error);
    if (sandbox == nullptr) {
        return EINVAL;
    }
    size_t count = 0;
    while (parameters[count] != nullptr) {
        ++count;
    }
    os_unfair_lock_lock(&darwin_kernel_locks.exec);
    sandbox->outer = atomic_load(&active);
    if (sandbox->outer) {
        sandbox->sandbox = sandbox->outer->sandbox;
        runtime_asprintf(&sandbox->encoded, "%s%zu:%zu:%s", sandbox->outer->encoded, count, strlen(source), source);
    } else {
        sandbox->sandbox = atomic_fetch_add(&darwin_runtime.registry->sandbox_count, 1) + 1;
        runtime_asprintf(&sandbox->encoded, "%u:%zu:%zu:%s", sandbox->sandbox, count, strlen(source), source);
    }
    for (size_t i = 0; i < count; ++i) {
        char *previous = sandbox->encoded;
        runtime_asprintf(&sandbox->encoded, "%s%zu:%s", previous, strlen(parameters[i]), parameters[i]);
        runtime_free(previous);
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
    os_unfair_lock_unlock(&darwin_kernel_locks.exec);
    if (code) {
        sandbox->outer = nullptr;
        darwin_profile_free(sandbox);
    }
    return code;
}
DARWIN_ENTRY(darwin_sandbox_apply)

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
    return runtime_strndup(text, length);
}

static darwin_profile *decode(const char *profile) {
    const char *cursor = profile;
    uint32_t name = (uint32_t)read_size(&cursor);
    darwin_profile *sandbox = nullptr;
    while (*cursor != '\0') {
        size_t count = read_size(&cursor);
        char *source = read_text(&cursor);
        char **parameters = runtime_calloc(count + 1, sizeof(char *));
        for (size_t i = 0; i < count; ++i) {
            parameters[i] = read_text(&cursor);
        }
        char *error = nullptr;
        darwin_profile *next = darwin_profile_compile(source, (const char *const *)parameters, &error);
        runtime_free(source);
        free_parameters(parameters);
        if (next == nullptr) {
            runtime_free(error);
            darwin_profile_free(sandbox);
            return nullptr;
        }
        next->sandbox = name;
        next->outer = sandbox;
        sandbox = next;
    }
    if (sandbox != nullptr) {
        sandbox->encoded = runtime_strdup(profile);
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
DARWIN_ENTRY(darwin_sandbox_load)

const char *darwin_sandbox_profile(void) {
    const darwin_profile *sandbox = atomic_load(&active);
    return sandbox == nullptr ? nullptr : sandbox->encoded;
}
DARWIN_ENTRY(darwin_sandbox_profile)

int darwin_sandbox_check(pid_t pid, const char *operation, bool names_path, const char *user_path) {
    char named[PATH_MAX];
    const char *path = nullptr;
    if (names_path) {
        path = named;
        if (!copyin_string(user_path, named, sizeof(named))) {
            return -1;
        }
    }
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
    } else if (sandbox != nullptr && path != nullptr && strncmp(operation, "file-write", strlen("file-write")) == 0) {
        DARWIN_NODE(node);
        bool resolved = darwin_node_resolve_at(AT_FDCWD, path, true, &node);
        const char *target = !resolved || node.guest[0] == '\0' ? path : node.guest;
        darwin_vnode_types types = resolved && node.exists ? vnode_types(&node, node.host.st_mode) : DARWIN_VNODE_NONE;
        result = profile_permits(sandbox, operation, target, &node, types) ? 0 : 1;
    } else if (sandbox != nullptr && strncmp(operation, "network", strlen("network")) == 0) {
        result = darwin_profile_allows(sandbox, operation, &(darwin_profile_target){.path = path}) ? 0 : 1;
    }
    if (pid != getpid()) {
        darwin_profile_free(sandbox);
    }
    return result;
}
DARWIN_ENTRY(darwin_sandbox_check)
