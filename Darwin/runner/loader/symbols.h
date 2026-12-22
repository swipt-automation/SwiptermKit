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

bool darwin_host_library_lookup(darwin_host_library *library, const char *name, bool flat, uintptr_t *address);
bool darwin_image_lookup(darwin_image *image, const char *name, uintptr_t *address);
bool darwin_dep_lookup(darwin_dep *dep, const char *name, uintptr_t *address);
bool darwin_flat_lookup(darwin_image *caller, const char *name, uintptr_t *address);
