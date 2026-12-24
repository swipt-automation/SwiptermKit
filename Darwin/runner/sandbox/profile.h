#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum : uint32_t {
    DARWIN_VNODE_NONE = 0,
    DARWIN_VNODE_REGULAR_FILE = 1 << 0,
    DARWIN_VNODE_DIRECTORY = 1 << 1,
    DARWIN_VNODE_BLOCK_DEVICE = 1 << 2,
    DARWIN_VNODE_CHARACTER_DEVICE = 1 << 3,
    DARWIN_VNODE_SYMLINK = 1 << 4,
    DARWIN_VNODE_SOCKET = 1 << 5,
    DARWIN_VNODE_FIFO = 1 << 6,
    DARWIN_VNODE_TTY = 1 << 7,
} darwin_vnode_types;

typedef struct {
    // Null for an operation on no file, which no condition on paths matches.
    const char *path;
    darwin_vnode_types types;
    // Whether the process holds the extension com.apple.sandbox.pty for the file.
    bool pty;
} darwin_profile_target;

typedef struct darwin_profile {
    char *encoded;
    // Names the sandbox among those of the container. The profiles that a process nests are one sandbox.
    uint32_t sandbox;
    struct darwin_profile_rule *rules;
    size_t count;
    struct darwin_profile *outer;
} darwin_profile;

darwin_profile *darwin_profile_compile(const char *source, const char *const *parameters, char **error);
void darwin_profile_free(darwin_profile *profile);
bool darwin_profile_allows(const darwin_profile *profile, const char *operation, const darwin_profile_target *target);
