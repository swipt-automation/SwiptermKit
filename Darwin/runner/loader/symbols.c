#include "runner/loader/symbols.h"

#include "runner/loader/host.h"
#include "runner/loader/macho.h"
#include "runner/loader/missing.h"
#include "runner/loader/sections.h"
#include "runner/shim.h"
#include "shared/log.h"

#include <crt_externs.h>
#include <dlfcn.h>
#include <errno.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <stdlib.h>
#include <string.h>

// MARK: - Guest images

static const uint8_t *trie_find(const uint8_t *start, const uint8_t *end, const char *name) {
    const uint8_t *node = start;
    while (node < end) {
        const uint8_t *cursor = node;
        uint64_t terminal = darwin_read_uleb(&cursor, end);
        if (*name == '\0' && terminal != 0) {
            return cursor;
        }
        const uint8_t *children = cursor + terminal;
        if (children >= end) {
            return nullptr;
        }
        uint8_t count = *children++;
        const uint8_t *next = nullptr;
        for (uint8_t child = 0; child < count && next == nullptr; ++child) {
            const char *edge = (const char *)children;
            size_t length = strnlen(edge, (size_t)(end - children));
            children += length + 1;
            uint64_t offset = darwin_read_uleb(&children, end);
            if (strncmp(name, edge, length) == 0) {
                name += length;
                next = start + offset;
            }
        }
        if (next == nullptr) {
            return nullptr;
        }
        node = next;
    }
    return nullptr;
}

static bool image_export(darwin_image *image, const char *name, uintptr_t *address) {
    const uint8_t *end = image->exports + image->exports_size;
    const uint8_t *info = image->exports != nullptr ? trie_find(image->exports, end, name) : nullptr;
    if (info == nullptr) {
        return false;
    }
    uint64_t flags = darwin_read_uleb(&info, end);
    if ((flags & EXPORT_SYMBOL_FLAGS_REEXPORT) != 0) {
        uint64_t ordinal = darwin_read_uleb(&info, end);
        const char *imported = *info != '\0' ? (const char *)info : name;
        return ordinal != 0 && ordinal <= image->dep_count &&
               darwin_dep_lookup(&image->deps[ordinal - 1], imported, address);
    }
    uintptr_t offset = (uintptr_t)darwin_read_uleb(&info, end);
    if ((flags & EXPORT_SYMBOL_FLAGS_KIND_MASK) == EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE) {
        *address = offset;
    } else if ((flags & EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER) != 0 && image->linked) {
        uintptr_t (*resolver)(void) = (void *)(image->base + (uintptr_t)darwin_read_uleb(&info, end));
        *address = resolver();
    } else {
        *address = image->base + offset;
    }
    return true;
}

bool darwin_image_lookup(darwin_image *image, const char *name, uintptr_t *address) {
    if (image_export(image, name, address)) {
        return true;
    }
    for (uint32_t index = 0; index < image->dep_count; ++index) {
        if (image->deps[index].reexport && darwin_dep_lookup(&image->deps[index], name, address)) {
            return true;
        }
    }
    return false;
}

bool darwin_dep_lookup(darwin_dep *dep, const char *name, uintptr_t *address) {
    switch (dep->kind) {
    case DARWIN_DEP_IMAGE:
        return darwin_image_lookup(dep->image, name, address);
    case DARWIN_DEP_HOST:
    case DARWIN_DEP_PRIVATE_HOST:
        return darwin_host_library_lookup(dep->host, name, false, address);
    case DARWIN_DEP_MISSING:
        return false;
    }
}

// MARK: - Host libraries

static darwin_shim *shims;
static size_t shim_count;

static const darwin_override *overrides;
static size_t override_count;

static int shim_compare(const void *left, const void *right) {
    return strcmp(((const darwin_shim *)left)->name, ((const darwin_shim *)right)->name);
}

static void shims_load(void) {
    unsigned long size = 0;
    const uint8_t *section = getsectiondata(&_mh_execute_header, "__DATA_CONST", "__darwin_shims", &size);
    shim_count = size / sizeof(darwin_shim);
    shims = malloc(size);
    memcpy(shims, section, size);
    qsort(shims, shim_count, sizeof(darwin_shim), shim_compare);
}

static bool shim_resolve(const char *name, uintptr_t *address) {
    darwin_shim key = {.name = name};
    const darwin_shim *found = bsearch(&key, shims, shim_count, sizeof(darwin_shim), shim_compare);
    if (found != nullptr) {
        *address = (uintptr_t)found->address;
    }
    return found != nullptr;
}

static bool override_resolve(const char *library, const char *name, bool flat, uintptr_t *address) {
    for (size_t i = 0; i < override_count; ++i) {
        const darwin_override *override = &overrides[i];
        if (strcmp(override->name, name) != 0) {
            continue;
        }
        char path[DARWIN_PATH_MAX];
        darwin_host_library_path(override->library, path, sizeof(path));
        if (flat && strcmp(library, path) != 0) {
            return false;
        }
        *address = (uintptr_t)(override->resolve != nullptr ? override->resolve() : override->address);
        return true;
    }
    return false;
}

[[noreturn]] static void shim_dyld_stub_binder(void) {
    abort();
}
DARWIN_SHIM(dyld_stub_binder)

static bool runtime_symbol_resolve(const char *base, uintptr_t *address) {
    if (strcmp(base, "_tlv_bootstrap") == 0) {
        *address = (uintptr_t)darwin_tlv_get_addr;
        return true;
    }
    if (strcmp(base, "environ") == 0) {
        *address = (uintptr_t)_NSGetEnviron();
        return true;
    }
    if (strcmp(base, "__progname") == 0) {
        *address = (uintptr_t)_NSGetProgname();
        return true;
    }
    if (strcmp(base, "NXArgc") == 0) {
        *address = (uintptr_t)_NSGetArgc();
        return true;
    }
    if (strcmp(base, "NXArgv") == 0) {
        *address = (uintptr_t)_NSGetArgv();
        return true;
    }
    return shim_resolve(base, address);
}

bool darwin_host_library_lookup(darwin_host_library *library, const char *name, bool flat, uintptr_t *address) {
    bool runtime = !flat || library->handle == darwin_libsystem_handle;
    if (strcmp(name, "dyld_stub_binder") == 0) {
        return runtime && shim_resolve(name, address);
    }
    if (name[0] != '_') {
        return false;
    }
    char base[1024];
    strlcpy(base, name + 1, sizeof(base));
    char *variant = strchr(base, '$');
    if (variant != nullptr) {
        *variant = '\0';
    }
    if ((runtime && runtime_symbol_resolve(base, address)) || override_resolve(library->path, name, flat, address)) {
        return true;
    }
    const char *unprefixed = base + strspn(base, "_");
    if (strncmp(unprefixed, "xpc_connection_", 15) == 0 ||
        strcmp(unprefixed, "container_xpc_connection_is_shared") == 0) {
        return false;
    }
    void *symbol = dlsym(library->handle, name + 1);
    if (symbol == nullptr && variant != nullptr) {
        symbol = dlsym(library->handle, base);
    }
    *address = (uintptr_t)symbol;
    return symbol != nullptr;
}

bool darwin_flat_lookup(darwin_image *caller, const char *name, uintptr_t *address) {
    // dyld searches each image shallowly in load order, including explicit aliases.
    size_t count = caller != nullptr ? darwin_images.count : darwin_images_published;
    darwin_host_library *host = TAILQ_FIRST(&darwin_mapped_hosts);
    for (size_t i = 0; i < count || host != nullptr;) {
        if (host != nullptr && (i == count || host->load_order < darwin_images.items[i]->load_order)) {
            if (!host->local && darwin_host_library_lookup(host, name, true, address)) {
                return true;
            }
            host = TAILQ_NEXT(host, mapping);
        } else {
            darwin_image *image = darwin_images.items[i++];
            if ((!image->local || image == caller) && image_export(image, name, address)) {
                return true;
            }
        }
    }
    return false;
}

void *darwin_libsystem_handle;

int darwin_symbols_init(void) {
    darwin_host_library *libsystem = darwin_host_library_open("/usr/lib/libSystem.B.dylib");
    if (libsystem == nullptr) {
        darwin_log("dyld: %s\n", dlerror());
        return ENOENT;
    }
    darwin_libsystem_handle = libsystem->handle;
    shims_load();
    unsigned long size = 0;
    overrides = (const void *)getsectiondata(&_mh_execute_header, "__DATA_CONST", "__darwin_ovrd", &size);
    override_count = size / sizeof(*overrides);
    return darwin_missing_init();
}
