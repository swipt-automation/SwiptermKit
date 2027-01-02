#include "runner/loader/classes.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/host.h"
#include "runner/loader/symbols.h"
#include "runner/runtime.h"
#include "shared/allocation.h"
#include "shared/log.h"
#include "shared/namespace.h"

#include <errno.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static const char class_prefix[] = "_OBJC_CLASS_$_";
static const char metaclass_prefix[] = "_OBJC_METACLASS_$_";

static const char *class_name(const char *symbol, bool *meta) {
    *meta = strncmp(symbol, metaclass_prefix, sizeof(metaclass_prefix) - 1) == 0;
    if (*meta) {
        return symbol + sizeof(metaclass_prefix) - 1;
    }
    return strncmp(symbol, class_prefix, sizeof(class_prefix) - 1) == 0 ? symbol + sizeof(class_prefix) - 1 : nullptr;
}

bool darwin_is_class_symbol(const char *symbol) {
    bool meta;
    return class_name(symbol, &meta) != nullptr;
}

static uintptr_t symbol_address(Class cls, bool meta) {
    return (uintptr_t)(meta ? object_getClass((id)cls) : cls);
}

static Class host_class(const char *library, const char *name) {
    Class cls = objc_lookUpClass(name);
    const char *owner = cls ? class_getImageName(cls) : nullptr;
    if (owner == nullptr) {
        return Nil;
    }
    char path[DARWIN_PATH_MAX];
    darwin_host_library_path(darwin_is_host_name(library) ? library + 5 : library, path, sizeof(path));
    return strcmp(owner, path) == 0 ? cls : Nil;
}

static Class loaded_class(const char *library, const char *name) {
    darwin_image *image = darwin_image_named(library, darwin_images.count);
    if (image == nullptr) {
        return host_class(library, name);
    }
    char symbol[strlen(name) + sizeof(class_prefix)];
    snprintf(symbol, sizeof(symbol), "%s%s", class_prefix, name);
    uintptr_t address;
    if (!darwin_image_lookup(image, symbol, &address, nullptr)) {
        return Nil;
    }
    // iOS 17 requires an already realized superclass in objc_allocateClassPair.
    // Looking it up realizes the class without sending +initialize.
    objc_lookUpClass(name);
    return (Class)address;
}

uintptr_t darwin_host_class(const char *library, const char *symbol) {
    bool meta;
    const char *name = class_name(symbol, &meta);
    return name != nullptr ? symbol_address(host_class(library, name), meta) : 0;
}

// MARK: - Placeholders

typedef struct placeholder {
    const char *name;
    const char *library;
    Class cls;
    struct placeholder *next;
} placeholder;

static _Atomic(placeholder *) placeholders;

Class darwin_provided_class(Class cls) {
    for (placeholder *entry = placeholders; entry != nullptr; entry = entry->next) {
        if (entry->cls == cls) {
            return Nil;
        }
    }
    return cls;
}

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
    if (hierarchy == nullptr) {
        static const char path[] = "/usr/share/objc-classes";
        int fd = darwin_namespace_open(&darwin_runtime, path, O_RDONLY | O_CLOEXEC);
        struct stat info;
        void *data = MAP_FAILED;
        int error = fd < 0                                                                              ? errno
                    : (darwin_vfd_is_virtual(fd) ? darwin_vfd_fstat(fd, &info) : fstat(fd, &info)) != 0 ? errno
                                                                                                        : 0;
        if (error == 0) {
            data = info.st_size > 0 ? darwin_fd_map(fd, (size_t)info.st_size) : MAP_FAILED;
            error = data == MAP_FAILED ? (errno ?: EINVAL) : 0;
        }
        if (fd >= 0) {
            shim_close(fd);
        }
        if (error) {
            darwin_log("dyld: cannot read %s: %s\n", path, strerror(error));
            _exit(127);
        }
        hierarchy = data;
    }
    size_t low = 0, high = hierarchy->count;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (strcmp(class_string(hierarchy->records[mid].name), name) < 0) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    const class_record *unique = nullptr;
    for (size_t i = low; i < hierarchy->count; ++i) {
        const class_record *record = &hierarchy->records[i];
        if (strcmp(class_string(record->name), name) != 0) {
            break;
        }
        if (strcmp(class_string(record->library), library) == 0) {
            return record;
        }
        unique = i == low ? record : nullptr;
    }
    return unique;
}

static Class placeholder_for(const char *library, const char *name, const class_record *definition) {
    for (placeholder *entry = placeholders; entry; entry = entry->next) {
        if (strcmp(entry->name, name) == 0) {
            return entry->cls;
        }
    }
    placeholder *entry = runtime_calloc(1, sizeof(*entry));
    entry->name = runtime_strdup(name);
    entry->library = runtime_strdup(library);
    Class superclass;
    if (definition != nullptr && definition->parent != 0) {
        const class_record *parent = &hierarchy->records[definition->parent - 1];
        const char *owner = class_string(parent->library);
        const char *parent_name = class_string(parent->name);
        superclass = loaded_class(owner, parent_name);
        if (superclass == Nil) {
            superclass = placeholder_for(owner, parent_name, parent);
        }
    } else {
        superclass = objc_lookUpClass("NSObject");
    }
    Class cls = objc_allocateClassPair(superclass, name, 0);
    IMP fail = imp_implementationWithBlock((id) ^ (id receiver, SEL selector) {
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
    entry->next = placeholders;
    placeholders = entry;
    objc_registerClassPair(cls);
    return cls;
}

uintptr_t darwin_missing_class(const char *library, const char *symbol) {
    bool meta;
    const char *name = class_name(symbol, &meta);
    darwin_loader_lock();
    Class cls = placeholder_for(library, name, class_definition(library, name));
    darwin_loader_unlock();
    return symbol_address(cls, meta);
}
