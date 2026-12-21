#include "darwin_internal.h"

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
} missing_symbol;

static uintptr_t missing_base;
static missing_symbol *missing;
static _Atomic size_t missing_count;

typedef struct missing_class {
    const char *name;
    const char *library;
    Class cls;
    struct missing_class *next;
} missing_class;

static _Atomic(missing_class *) missing_classes;

static Class available_class(Class cls) {
    if (!cls) return Nil;
    for (missing_class *entry = missing_classes; entry; entry = entry->next) {
        if (entry->cls == cls) return Nil;
    }
    return cls;
}

static Class guest_objc_getClass(const char *name) {
    return available_class(objc_getClass(name));
}
DARWIN_OVERRIDE(DARWIN_LIBOBJC, "_objc_getClass", .address = guest_objc_getClass)

static Class guest_objc_lookUpClass(const char *name) {
    return available_class(objc_lookUpClass(name));
}
DARWIN_OVERRIDE(DARWIN_LIBOBJC, "_objc_lookUpClass", .address = guest_objc_lookUpClass)

static Class guest_objc_getMetaClass(const char *name) {
    return object_getClass((id)guest_objc_getClass(name));
}
DARWIN_OVERRIDE(DARWIN_LIBOBJC, "_objc_getMetaClass", .address = guest_objc_getMetaClass)

static Class guest_NSClassFromString(id name) {
    Class (*lookup)(id) = dlsym(RTLD_DEFAULT, "NSClassFromString");
    return available_class(lookup(name));
}
DARWIN_OVERRIDE("/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation",
                "_NSClassFromString", .address = guest_NSClassFromString)

typedef struct {
    uint32_t name;
    uint32_t library;
    uint32_t parent;
} class_record;

typedef struct {
    uint32_t count;
    class_record records[];
} class_hierarchy;

static const class_hierarchy *hierarchy;

static const char *class_string(uint32_t offset) {
    return (const char *)hierarchy + offset;
}

static const class_record *class_definition(const char *library, const char *name) {
    if (!hierarchy) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/usr/share/objc-classes", darwin_runtime.system_path);
        void *data;
        size_t size;
        int error = darwin_map_file(path, &data, &size);
        if (error) {
            darwin_log("dyld: cannot read %s: %s\n", path, strerror(error));
            _exit(127);
        }
        hierarchy = data;
    }
    size_t low = 0, high = hierarchy->count;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (strcmp(class_string(hierarchy->records[mid].name), name) < 0) low = mid + 1;
        else high = mid;
    }
    const class_record *unique = nullptr;
    for (size_t i = low; i < hierarchy->count; ++i) {
        const class_record *record = &hierarchy->records[i];
        if (strcmp(class_string(record->name), name)) break;
        if (!strcmp(class_string(record->library), library)) return record;
        unique = i == low ? record : nullptr;
    }
    return unique;
}

static Class missing_class_for(const char *library, const char *name, const class_record *definition) {
    for (missing_class *entry = missing_classes; entry; entry = entry->next) {
        if (strcmp(entry->name, name) == 0) return entry->cls;
    }
    missing_class *entry = calloc(1, sizeof(*entry));
    entry->name = strdup(name);
    entry->library = strdup(library);
    Class superclass;
    if (definition && definition->parent) {
        const class_record *parent = &hierarchy->records[definition->parent - 1];
        const char *owner = class_string(parent->library);
        const char *parent_name = class_string(parent->name);
        superclass = darwin_superclass(owner, parent_name);
        if (!superclass) superclass = missing_class_for(owner, parent_name, parent);
    } else {
        superclass = objc_lookUpClass("NSObject");
    }
    Class cls = objc_allocateClassPair(superclass, name, 0);
    IMP fail = imp_implementationWithBlock((id)^(id receiver, SEL selector) {
        darwin_log("dyld: method not provided: %c[%s %s] (from %s)\n", object_isClass(receiver) ? '+' : '-',
                   entry->name, sel_getName(selector), entry->library);
        _exit(127);
    });
    SEL unrecognized = sel_registerName("doesNotRecognizeSelector:");
    if (!cls || !class_addMethod(cls, unrecognized, fail, "v@::") ||
        !class_addMethod(object_getClass((id)cls), unrecognized, fail, "v@::")) {
        darwin_log("dyld: cannot create class for missing %s (from %s)\n", name, library);
        abort();
    }
    entry->cls = cls;
    entry->next = missing_classes;
    missing_classes = entry;
    objc_registerClassPair(cls);
    return cls;
}

const char *darwin_class_symbol(const char *name, bool *meta) {
    static const char class_prefix[] = "_OBJC_CLASS_$_";
    static const char meta_prefix[] = "_OBJC_METACLASS_$_";
    *meta = strncmp(name, meta_prefix, sizeof(meta_prefix) - 1) == 0;
    if (*meta) return name + sizeof(meta_prefix) - 1;
    if (strncmp(name, class_prefix, sizeof(class_prefix) - 1) == 0) return name + sizeof(class_prefix) - 1;
    return nullptr;
}

uintptr_t darwin_missing_symbol(const char *library, const char *name, uint32_t minimum_version) {
    bool meta;
    const char *class_name = darwin_class_symbol(name, &meta);
    if (class_name) {
        darwin_loader_lock();
        const class_record *definition = class_definition(library, class_name);
        Class cls = missing_class_for(library, class_name, definition);
        darwin_loader_unlock();
        return (uintptr_t)(meta ? object_getClass((id)cls) : cls);
    }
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

bool darwin_override_resolve(const char *library, const char *name, bool flat, uintptr_t *address) {
    darwin_override key = {.name = name};
    const darwin_override *found = bsearch(&key, overrides, override_count, sizeof(darwin_override), override_compare);
    if (found != nullptr) {
        if (flat && strcmp(library, found->library) != 0) {
            char path[DARWIN_PATH_MAX];
            darwin_library_flat_name(found->library, path, sizeof(path));
            if (strcmp(library, path) != 0) {
                return false;
            }
        }
        *address = (uintptr_t)(found->resolve ? found->resolve() : found->address);
        return true;
    }
    return false;
}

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
    return darwin_shim_resolve(base, address);
}

bool darwin_host_symbol_resolve(void *handle, const char *library, const char *mangled, bool flat, uintptr_t *address) {
    bool runtime = !flat || handle == darwin_libsystem_handle;
    if (strcmp(mangled, "dyld_stub_binder") == 0) {
        return runtime && darwin_shim_resolve(mangled, address);
    }
    if (mangled[0] != '_') {
        return darwin_override_resolve(library, mangled, flat, address);
    }
    char base[1024];
    strlcpy(base, mangled + 1, sizeof(base));
    char *variant = strchr(base, '$');
    if (variant != nullptr) {
        *variant = '\0';
    }
    if ((runtime && runtime_symbol_resolve(base, address)) || darwin_override_resolve(library, mangled, flat, address)) {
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
    void *symbol = dlsym(handle, mangled + 1);
    if (symbol == nullptr && variant != nullptr) {
        symbol = dlsym(handle, base);
    }
    if (symbol == nullptr) {
        return false;
    }
    *address = (uintptr_t)symbol;
    return true;
}

void *darwin_libsystem_handle;

int darwin_symbols_init(void) {
    darwin_host_library *libsystem = darwin_host_library_open("/usr/lib/libSystem.B.dylib");
    if (!libsystem) {
        darwin_log("dyld: %s\n", dlerror());
        return ENOENT;
    }
    darwin_libsystem_handle = darwin_host_library_handle(libsystem);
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
