#include "darwin_internal.h"
#include "darwin_appkit.h"

#include <crt_externs.h>
#include <dlfcn.h>
#include <errno.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <objc/runtime.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum : size_t {
    MISSING_SLOTS = 65536,
    MISSING_SLOT_SIZE = 4096,
};

typedef struct {
    const char *library;
    const char *name;
    char *message;
    size_t length;
    Class superclass;
} missing_symbol;

static uintptr_t missing_base;
static missing_symbol *missing;
static _Atomic size_t missing_count;

uintptr_t darwin_missing_symbol(const char *library, const char *name, uint32_t minimum_version) {
    pthread_mutex_lock(&darwin_locks.missing);
    size_t index = 0;
    for (; index < missing_count; ++index) {
        if (strcmp(missing[index].name, name) == 0 && strcmp(missing[index].library, library) == 0) {
            break;
        }
    }
    if (index == MISSING_SLOTS) {
        darwin_log("dyld: too many unresolved imports\n");
        abort();
    }
    if (index == missing_count) {
        missing_symbol *slot = &missing[index];
        slot->library = strdup(library);
        slot->name = strdup(name);
        uint32_t provided = darwin_identity_current()->abi_version;
        int length;
        if (minimum_version > provided) {
            length = asprintf(&slot->message,
                              "dyld: symbol not provided: %s (from %s, imported by an image built for macOS %u.%u, "
                              "newer than the container's macOS %u.%u)\n",
                              name, library, minimum_version >> 16, minimum_version >> 8 & 0xFF, provided >> 16,
                              provided >> 8 & 0xFF);
        } else {
            length = asprintf(&slot->message, "dyld: symbol not provided: %s (from %s)\n", name, library);
        }
        if (length > 0) {
            slot->length = (size_t)length;
        }
        ++missing_count;
    }
    pthread_mutex_unlock(&darwin_locks.missing);
    return missing_base + index * MISSING_SLOT_SIZE;
}

static void *shim_swipterm_missing_symbol(const char *library, const char *name) {
    return (void *)darwin_missing_symbol(library, name, 0);
}
DARWIN_SHIM_AS(swipterm_missing_symbol, shim_swipterm_missing_symbol)

bool darwin_missing_symbol_range(uintptr_t address) {
    return (address - missing_base) / MISSING_SLOT_SIZE < missing_count;
}

[[noreturn]] void darwin_missing_symbol_trap(uintptr_t address) {
    missing_symbol *slot = &missing[(address - missing_base) / MISSING_SLOT_SIZE];
    write(STDERR_FILENO, slot->message, slot->length);
    _exit(127);
}

Class darwin_missing_superclass(uintptr_t address) {
    size_t index = (address - missing_base) / MISSING_SLOT_SIZE;
    missing_symbol *slot = &missing[index];
    if (slot->superclass) {
        return slot->superclass;
    }
    const char *name = strstr(slot->name, "$_");
    char *label;
    if (asprintf(&label, "__SwiptermMissing_%zu_%s", index, name ? name + 2 : slot->name) < 0) {
        return Nil;
    }
    Class cls = objc_allocateClassPair(objc_lookUpClass("NSObject"), label, 0);
    free(label);
    if (!cls) {
        return Nil;
    }
    IMP initialize = imp_implementationWithBlock((id)^(id) {
        darwin_missing_symbol_trap(address);
    });
    if (!class_addMethod(object_getClass((id)cls), sel_registerName("initialize"), initialize, "v@:")) {
        imp_removeBlock(initialize);
        objc_disposeClassPair(cls);
        return Nil;
    }
    objc_registerClassPair(cls);
    slot->superclass = cls;
    return cls;
}

typedef struct {
    void *thunk;
    uint64_t key;
    uint64_t offset;
} tlv_descriptor;

void *darwin_tlv_address(void *descriptor) {
    tlv_descriptor *tlv = descriptor;
    uint8_t *block = pthread_getspecific(tlv->key);
    if (block == nullptr) {
        darwin_image *image = darwin_image_containing((uintptr_t)descriptor);
        block = calloc(1, image->tlv_size);
        memcpy(block, (const void *)(image->base + image->tlv_start), image->tlv_init_size);
        pthread_setspecific(tlv->key, block);
        for (uint32_t i = 0; i < image->section_count; ++i) {
            const struct section_64 *section = &image->sections[i];
            if ((section->flags & SECTION_TYPE) == S_THREAD_LOCAL_INIT_FUNCTION_POINTERS) {
                void (**functions)(void) = (void *)(image->base + (section->addr - image->vm_base));
                for (size_t j = 0; j < section->size / sizeof(*functions); ++j) {
                    functions[j]();
                }
            }
        }
    }
    return block + tlv->offset;
}

// MARK: - Symbol table

static darwin_shim *shims;
static size_t shim_count;

static darwin_override *overrides;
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

static bool darwin_shim_resolve(const char *name, uintptr_t *address) {
    darwin_shim key = {.name = name};
    const darwin_shim *found = bsearch(&key, shims, shim_count, sizeof(darwin_shim), shim_compare);
    if (found == nullptr) {
        return false;
    }

    *address = (uintptr_t)found->address;
    return true;
}

// MARK: - Overrides

static int override_compare(const void *left, const void *right) {
    return strcmp(((const darwin_override *)left)->name, ((const darwin_override *)right)->name);
}

static void overrides_load(void) {
    unsigned long size = 0;
    const uint8_t *section = getsectiondata(&_mh_execute_header, "__DATA_CONST", "__darwin_ovrd", &size);
    override_count = size / sizeof(darwin_override);
    overrides = malloc(size);
    memcpy(overrides, section, size);
    qsort(overrides, override_count, sizeof(darwin_override), override_compare);
}

bool darwin_override_resolve(const char *library, const char *name, uintptr_t *address) {
    darwin_override key = {.name = name};
    const darwin_override *found = bsearch(&key, overrides, override_count, sizeof(darwin_override), override_compare);
    if (found != nullptr) {
        *address = (uintptr_t)(found->resolve ? found->resolve() : found->address);
        return true;
    }
#if TARGET_OS_IOS
    if (library != nullptr) {
        return darwin_appkit_resolve(library, name, address);
    }
#else
    (void)library;
#endif
    return false;
}

static bool runtime_symbol_resolve(const char *library, const char *mangled, const char *base, uintptr_t *address) {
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
    if (darwin_shim_resolve(base, address)) {
        return true;
    }
    return darwin_override_resolve(library, mangled, address);
}

static void *dlsym_variant(void *handle, const char *raw, const char *base, bool has_variant) {
    // `$` belongs to the names of some symbols, such as ObjC classes, so the variant is dropped only when the full name
    // does not exist.
    void *symbol = dlsym(handle, raw);
    if (symbol == nullptr && has_variant) {
        symbol = dlsym(handle, base);
    }
    return symbol;
}

bool darwin_host_symbol_resolve(void *handle, const char *library, const char *mangled, uintptr_t *address) {
    if (strcmp(mangled, "dyld_stub_binder") == 0) {
        return darwin_shim_resolve(mangled, address);
    }
    if (mangled[0] != '_') {
        return darwin_override_resolve(library, mangled, address);
    }
    char base[1024];
    strlcpy(base, mangled + 1, sizeof(base));
    char *variant = strchr(base, '$');
    if (variant != nullptr) {
        *variant = '\0';
    }
    if (runtime_symbol_resolve(library, mangled, base, address)) {
        return true;
    }
    const char *unprefixed = base;
    while (*unprefixed == '_') {
        ++unprefixed;
    }
    if (strncmp(unprefixed, "xpc_connection_", 15) == 0 ||
        strcmp(unprefixed, "container_xpc_connection_is_shared") == 0) {
        return false;
    }
    void *symbol = nullptr;
    if (handle != RTLD_DEFAULT) {
        symbol = dlsym_variant(handle, mangled + 1, base, variant != nullptr);
    }
    if (symbol == nullptr) {
        symbol = dlsym_variant(RTLD_DEFAULT, mangled + 1, base, variant != nullptr);
    }
    if (symbol == nullptr) {
        return false;
    }
    *address = (uintptr_t)symbol;
    return true;
}

bool darwin_libsystem_resolve(const char *mangled, uintptr_t *address) {
    return darwin_host_symbol_resolve(RTLD_DEFAULT, nullptr, mangled, address);
}

int darwin_symbols_init(void) {
    shims_load();
    overrides_load();
    void *range = mmap(nullptr, MISSING_SLOTS * MISSING_SLOT_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (range == MAP_FAILED) {
        return errno;
    }
    missing_base = (uintptr_t)range;
    missing = calloc(MISSING_SLOTS, sizeof(*missing));
    return missing == nullptr ? ENOMEM : 0;
}
