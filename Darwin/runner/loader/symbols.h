#pragma once

#include "runner/loader/image.h"

typedef struct {
    const char *library;
    const char *name;
    const void *address;
    const void *(*resolve)(void);
} darwin_override;

#define DARWIN_JOIN_(a, b) a##b
#define DARWIN_JOIN(a, b) DARWIN_JOIN_(a, b)
#define DARWIN_OVERRIDE(library_, name_, ...)                                                                          \
    __attribute__((used, visibility("hidden"),                                                                         \
                   section("__DATA_CONST,__darwin_ovrd"))) static const darwin_override DARWIN_JOIN(darwin_override_,  \
                                                                                                    __COUNTER__) = {   \
        .library = library_, .name = name_, __VA_ARGS__};
#define DARWIN_LIBOBJC "/usr/lib/libobjc.A.dylib"

extern void *darwin_libsystem_handle;

int darwin_symbols_init(void);

bool darwin_host_library_lookup(darwin_host_library *library, const char *name, bool flat, uintptr_t *address,
                                bool *weak);
// Finds the symbol of `image` that `address` belongs to.
bool darwin_image_symbol(const darwin_image *image, uintptr_t address, const char **name, uintptr_t *start);
bool darwin_image_lookup(darwin_image *image, const char *name, uintptr_t *address, bool *weak);
bool darwin_dep_lookup(darwin_dep *dep, const char *name, uintptr_t *address, bool *weak);
bool darwin_flat_lookup(darwin_image *caller, const char *name, uintptr_t *address);
bool darwin_weak_lookup(darwin_image *caller, const char *name, uintptr_t *address);
// What dlsym finds from `image`: its dependencies, preceded by itself with `self`.
bool darwin_tree_lookup(darwin_image *image, const char *name, bool self, uintptr_t *address);
