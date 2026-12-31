#include "runner/loader/symbols.h"

#include "runner/loader/host.h"
#include "runner/loader/macho.h"
#include "runner/loader/missing.h"
#include "runner/loader/sections.h"
#include "runner/shim.h"
#include "shared/hold.h"
#include "shared/log.h"
#ifdef DARWIN_WORKER
#include "worker/control.h"
#include "worker/shim.h"
#define DARWIN_RUNNER_HEADER _mh_dylib_header
#else
#define DARWIN_RUNNER_HEADER _mh_execute_header
#endif

#include <crt_externs.h>
#include <dlfcn.h>
#include <errno.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <mach-o/nlist.h>
#include <os/lock.h>
#include <stdio.h>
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

static bool image_export(darwin_image *image, const char *name, uintptr_t *address, bool *weak) {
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
               darwin_dep_lookup(&image->deps[ordinal - 1], imported, address, weak);
    }
    if (weak != nullptr) {
        *weak = (flags & EXPORT_SYMBOL_FLAGS_WEAK_DEFINITION) != 0;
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

bool darwin_image_lookup(darwin_image *image, const char *name, uintptr_t *address, bool *weak) {
    if (image_export(image, name, address, weak)) {
        return true;
    }
    for (uint32_t index = 0; index < image->dep_count; ++index) {
        if (image->deps[index].reexport && darwin_dep_lookup(&image->deps[index], name, address, weak)) {
            return true;
        }
    }
    return false;
}

bool darwin_dep_lookup(darwin_dep *dep, const char *name, uintptr_t *address, bool *weak) {
    switch (dep->kind) {
    case DARWIN_DEP_IMAGE:
        return darwin_image_lookup(dep->image, name, address, weak);
    case DARWIN_DEP_HOST:
    case DARWIN_DEP_PRIVATE_HOST:
        return darwin_host_library_lookup(dep->host, name, false, address, weak);
    case DARWIN_DEP_MISSING:
        return false;
    }
}

bool darwin_image_symbol(const darwin_image *image, uintptr_t address, const char **name, uintptr_t *start) {
    const struct symtab_command *table = nullptr;
    for (darwin_commands commands = darwin_image_commands(image->header); darwin_next_command(&commands);) {
        if (commands.command->cmd == LC_SYMTAB) {
            table = (const void *)commands.command;
        }
    }
    if (table == nullptr) {
        return false;
    }
    const struct nlist_64 *symbols = darwin_image_mapped(image, table->symoff, table->nsyms * sizeof(*symbols));
    const char *strings = darwin_image_mapped(image, table->stroff, table->strsize);
    if (symbols == nullptr || strings == nullptr) {
        return false;
    }
    uint64_t target = address - image->base + image->vm_base;
    uint32_t section = 0;
    while (section < image->section_count && target - image->sections[section].addr >= image->sections[section].size) {
        ++section;
    }
    const struct nlist_64 *best = nullptr;
    for (uint32_t index = 0; index < table->nsyms; ++index) {
        const struct nlist_64 *symbol = &symbols[index];
        if ((symbol->n_type & N_STAB) != 0 || (symbol->n_type & N_TYPE) != N_SECT || symbol->n_sect != section + 1 ||
            symbol->n_value > target || symbol->n_un.n_strx >= table->strsize) {
            continue;
        }
        // Of several symbols with one address, dyld prefers a global one.
        if (best == nullptr || symbol->n_value > best->n_value ||
            (symbol->n_value == best->n_value && (symbol->n_type & N_EXT) > (best->n_type & N_EXT))) {
            best = symbol;
        }
    }
    if (best == nullptr) {
        return false;
    }
    *name = strings + best->n_un.n_strx;
    *start = image->base + (best->n_value - image->vm_base);
    return true;
}

static bool tree_search(darwin_image *image, const char *name, bool self, darwin_image_list *searched,
                        uintptr_t *address) {
    size_t count = searched->count;
    darwin_image_list_add(searched, image);
    if (searched->count == count) {
        return false;
    }
    if (self && image_export(image, name, address, nullptr)) {
        return true;
    }
    for (uint32_t index = 0; index < image->dep_count; ++index) {
        darwin_dep *dep = &image->deps[index];
        if (dep->upward && !dep->reexport) {
            continue;
        }
        if (dep->kind == DARWIN_DEP_IMAGE
                ? tree_search(dep->image, name, true, searched, address)
                : dep->kind == DARWIN_DEP_HOST && darwin_dep_lookup(dep, name, address, nullptr)) {
            return true;
        }
    }
    return false;
}

bool darwin_tree_lookup(darwin_image *image, const char *name, bool self, uintptr_t *address) {
    darwin_image_list searched = {};
    bool found = tree_search(image, name, self, &searched, address);
    free(searched.items);
    return found;
}

// MARK: - Host libraries

static darwin_shim *shims;
static size_t shim_count;

static const darwin_override *overrides;
static size_t override_count;

static int shim_compare(const void *left, const void *right) {
    return strcmp(((const darwin_shim *)left)->name, ((const darwin_shim *)right)->name);
}

static void shims_load_once(void) {
    unsigned long size = 0;
    const uint8_t *section = getsectiondata(&DARWIN_RUNNER_HEADER, "__DATA_CONST", "__darwin_shims", &size);
    shim_count = size / sizeof(darwin_shim);
    shims = malloc(size);
    memcpy(shims, section, size);
    qsort(shims, shim_count, sizeof(darwin_shim), shim_compare);
}

static void shims_load(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    darwin_once(&once, shims_load_once);
}

static bool shim_find(const char *name, uintptr_t *address) {
#ifdef DARWIN_WORKER
    if (worker_symbol(name, address)) {
        return true;
    }
#endif
    darwin_shim key = {.name = name};
    const darwin_shim *found = bsearch(&key, shims, shim_count, sizeof(darwin_shim), shim_compare);
    if (found != nullptr) {
        *address = (uintptr_t)found->address;
    }
    return found != nullptr;
}

bool darwin_shim_lookup(const char *name, uintptr_t *address) {
    shims_load();
    if (shim_find(name, address)) {
        return true;
    }
    static const char prefix[] = "__", suffixes[][10] = {"_nocancel", "$NOCANCEL"};
    size_t length = strlen(name), affix = sizeof(suffixes[0]) - 1, start = 0;
    if (length <= affix) {
        return false;
    }
    const char *end = name + length - affix;
    if (strcmp(end, suffixes[0]) == 0) {
        start = sizeof(prefix) - 1;
        // __sigsuspend_nocancel takes the mask itself instead of a pointer to it.
        if (length <= affix + start || strncmp(name, prefix, start) != 0 ||
            strcmp(name, "__sigsuspend_nocancel") == 0) {
            return false;
        }
    } else if (strcmp(end, suffixes[1]) != 0) {
        return false;
    }
    char plain[64];
    return snprintf(plain, sizeof(plain), "%.*s", (int)(length - affix - start), name + start) < (int)sizeof(plain) &&
           shim_find(plain, address);
}

typedef enum {
    LOOKUP_MISS,
    LOOKUP_HOST,
    LOOKUP_SHIM,
    LOOKUP_STATEFUL_SHIM,
} lookup_result;

enum : size_t {
    DLSYM_CACHE_SIZE = 4096,
    DLSYM_CACHE_MASK = DLSYM_CACHE_SIZE - 1,
    DLSYM_CACHE_LIMIT = DLSYM_CACHE_SIZE * 3 / 4,
};

typedef struct {
    const void *handle;
    char *name;
    uintptr_t address;
    uint64_t hash;
} dlsym_cache_entry;

static os_unfair_lock dlsym_cache_lock = OS_UNFAIR_LOCK_INIT;
static dlsym_cache_entry dlsym_cache[DLSYM_CACHE_SIZE];
static size_t dlsym_cache_count;

static uint64_t dlsym_cache_hash(const void *handle, const char *name) {
    uint64_t hash = 14695981039346656037ull ^ (uintptr_t)handle;
    hash *= 1099511628211ull;
    for (const unsigned char *p = (const unsigned char *)name; *p != '\0'; ++p) {
        hash ^= *p;
        hash *= 1099511628211ull;
    }
    hash ^= hash >> 33;
    return hash;
}

static bool dlsym_cache_lookup(const void *handle, const char *name, uintptr_t *address) {
    uint64_t hash = dlsym_cache_hash(handle, name);
    size_t index = (size_t)hash & DLSYM_CACHE_MASK;
    darwin_unfair_lock(&dlsym_cache_lock);
    for (;;) {
        const dlsym_cache_entry *entry = &dlsym_cache[index];
        if (entry->handle == nullptr) {
            darwin_unfair_unlock(&dlsym_cache_lock);
            return false;
        }
        if (entry->hash == hash && entry->handle == handle && strcmp(entry->name, name) == 0) {
            *address = entry->address;
            darwin_unfair_unlock(&dlsym_cache_lock);
            return true;
        }
        index = (index + 1) & DLSYM_CACHE_MASK;
    }
}

static void dlsym_cache_store(const void *handle, const char *name, uintptr_t address) {
    uint64_t hash = dlsym_cache_hash(handle, name);
    darwin_unfair_lock(&dlsym_cache_lock);
    size_t index = (size_t)hash & DLSYM_CACHE_MASK;
    for (;;) {
        dlsym_cache_entry *entry = &dlsym_cache[index];
        if (entry->handle == nullptr) {
            break;
        }
        if (entry->hash == hash && entry->handle == handle && strcmp(entry->name, name) == 0) {
            entry->address = address;
            darwin_unfair_unlock(&dlsym_cache_lock);
            return;
        }
        index = (index + 1) & DLSYM_CACHE_MASK;
    }
    if (dlsym_cache_count >= DLSYM_CACHE_LIMIT) {
        for (size_t i = 0; i < DLSYM_CACHE_SIZE; ++i) {
            free(dlsym_cache[i].name);
        }
        memset(dlsym_cache, 0, sizeof(dlsym_cache));
        dlsym_cache_count = 0;
        index = (size_t)hash & DLSYM_CACHE_MASK;
    }
    char *copy = strdup(name);
    if (copy != nullptr) {
        dlsym_cache[index] = (dlsym_cache_entry){
            .handle = handle,
            .name = copy,
            .address = address,
            .hash = hash,
        };
        ++dlsym_cache_count;
    }
    darwin_unfair_unlock(&dlsym_cache_lock);
}

static bool shim_has_host_state(const char *base) {
    const char *unprefixed = base + strspn(base, "_");
    return strncmp(unprefixed, "notify_", 7) == 0 || strncmp(unprefixed, "xpc_", 4) == 0 ||
           strncmp(unprefixed, "dispatch_", 9) == 0 || strcmp(unprefixed, "bootstrap_look_up") == 0 ||
           strcmp(unprefixed, "bootstrap_look_up2") == 0 || strcmp(unprefixed, "bootstrap_look_up3") == 0 ||
           strcmp(unprefixed, "bootstrap_look_up_per_user") == 0 ||
           strcmp(unprefixed, "container_xpc_connection_is_shared") == 0 ||
           strcmp(unprefixed, "launch_bootout_user_service_4coresim") == 0 ||
           strcmp(unprefixed, "launch_version_for_user_service_4coresim") == 0 ||
           strcmp(unprefixed, "swipterm_crash_reporting") == 0 ||
           strcmp(unprefixed, "swipterm_distributed_listen") == 0 ||
           strcmp(unprefixed, "swipterm_launchd_request") == 0 ||
           strcmp(unprefixed, "swipterm_notify_register_host_check") == 0 ||
           strcmp(unprefixed, "swipterm_xpc_register_listener") == 0 || strcmp(unprefixed, "swipterm_objc_route") == 0;
}

static lookup_result override_resolve(const char *library, const char *name, bool flat, uintptr_t *address) {
    for (size_t i = 0; i < override_count; ++i) {
        const darwin_override *override = &overrides[i];
        if (strcmp(override->name, name) != 0) {
            continue;
        }
        char path[DARWIN_PATH_MAX];
        darwin_host_library_path(override->library, path, sizeof(path));
        if (flat && strcmp(library, path) != 0) {
            return LOOKUP_MISS;
        }
        *address = (uintptr_t)(override->resolve != nullptr ? override->resolve() : override->address);
        return override->resolve != nullptr ? LOOKUP_STATEFUL_SHIM : LOOKUP_SHIM;
    }
    return LOOKUP_MISS;
}

[[noreturn]] static void shim_dyld_stub_binder(void) {
    abort();
}
DARWIN_SHIM(dyld_stub_binder)

static lookup_result runtime_symbol_resolve(const char *base, uintptr_t *address) {
    if (strcmp(base, "_tlv_bootstrap") == 0) {
        *address = (uintptr_t)darwin_tlv_get_addr;
        return LOOKUP_SHIM;
    }
    if (strcmp(base, "environ") == 0) {
        *address = (uintptr_t)_NSGetEnviron();
        return LOOKUP_SHIM;
    }
    if (strcmp(base, "__progname") == 0) {
        *address = (uintptr_t)_NSGetProgname();
        return LOOKUP_SHIM;
    }
    if (strcmp(base, "NXArgc") == 0) {
        *address = (uintptr_t)_NSGetArgc();
        return LOOKUP_SHIM;
    }
    if (strcmp(base, "NXArgv") == 0) {
        *address = (uintptr_t)_NSGetArgv();
        return LOOKUP_SHIM;
    }
    if (!darwin_shim_lookup(base, address)) {
        return LOOKUP_MISS;
    }
    return shim_has_host_state(base) ? LOOKUP_STATEFUL_SHIM : LOOKUP_SHIM;
}

static lookup_result library_lookup(darwin_host_library *library, const char *name, bool flat, uintptr_t *address) {
    void *handle = darwin_host_library_handle(library);
    bool runtime = !flat || handle == darwin_libsystem_handle;
    if (strcmp(name, "dyld_stub_binder") == 0) {
        return runtime && darwin_shim_lookup(name, address) ? LOOKUP_SHIM : LOOKUP_MISS;
    }
    if (name[0] != '_') {
        return LOOKUP_MISS;
    }
    char base[1024];
    strlcpy(base, name + 1, sizeof(base));
    char *variant = strchr(base, '$');
    if (variant != nullptr) {
        *variant = '\0';
    }
    lookup_result resolved = runtime ? runtime_symbol_resolve(base, address) : LOOKUP_MISS;
    if (resolved != LOOKUP_MISS) {
        return resolved;
    }
    resolved = override_resolve(library->path, name, flat, address);
    if (resolved != LOOKUP_MISS) {
        return resolved;
    }
    const char *unprefixed = base + strspn(base, "_");
    if (strncmp(unprefixed, "xpc_connection_", 15) == 0 ||
        strcmp(unprefixed, "container_xpc_connection_is_shared") == 0) {
        return LOOKUP_MISS;
    }
    if (handle != nullptr && dlsym_cache_lookup(handle, name + 1, address)) {
        return LOOKUP_HOST;
    }
    void *symbol = dlsym(handle, name + 1);
    if (symbol == nullptr && variant != nullptr) {
        symbol = dlsym(handle, base);
    }
    if (symbol == nullptr) {
        return LOOKUP_MISS;
    }
    if (handle != nullptr && _dyld_shared_cache_contains_path(library->path)) {
        dlsym_cache_store(handle, name + 1, (uintptr_t)symbol);
    }
    *address = (uintptr_t)symbol;
    return LOOKUP_HOST;
}

static bool host_weak_definition(uintptr_t address, const char *name) {
    Dl_info owner;
    if (!dladdr((const void *)address, &owner)) {
        return false;
    }
    const struct mach_header_64 *header = owner.dli_fbase;
    if ((header->flags & MH_WEAK_DEFINES) == 0) {
        return false;
    }
    const struct segment_command_64 *linkedit = nullptr;
    uint32_t offset = 0, size = 0;
    for (darwin_commands commands = darwin_image_commands(header); darwin_next_command(&commands);) {
        const struct load_command *command = commands.command;
        if (command->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *segment = (const void *)command;
            if (strncmp(segment->segname, SEG_LINKEDIT, sizeof(segment->segname)) == 0) {
                linkedit = segment;
            }
        } else if (command->cmd == LC_DYLD_EXPORTS_TRIE) {
            const struct linkedit_data_command *trie = (const void *)command;
            offset = trie->dataoff;
            size = trie->datasize;
        } else if (command->cmd == LC_DYLD_INFO || command->cmd == LC_DYLD_INFO_ONLY) {
            const struct dyld_info_command *info = (const void *)command;
            if (info->export_size != 0) {
                offset = info->export_off;
                size = info->export_size;
            }
        }
    }
    if (linkedit == nullptr || size == 0) {
        return false;
    }
    unsigned long length;
    const uint8_t *exports = getsegmentdata(header, SEG_LINKEDIT, &length) + (offset - linkedit->fileoff);
    const uint8_t *end = exports + size;
    const uint8_t *info = trie_find(exports, end, name);
    if (info == nullptr && owner.dli_saddr == (const void *)address && owner.dli_sname != nullptr) {
        char symbol[strlen(owner.dli_sname) + 2];
        symbol[0] = '_';
        strcpy(symbol + 1, owner.dli_sname);
        info = trie_find(exports, end, symbol);
    }
    return info != nullptr && (darwin_read_uleb(&info, end) & EXPORT_SYMBOL_FLAGS_WEAK_DEFINITION) != 0;
}

bool darwin_host_library_lookup(darwin_host_library *library, const char *name, bool flat, uintptr_t *address,
                                bool *weak) {
    lookup_result result = library_lookup(library, name, flat, address);
    if (result == LOOKUP_MISS) {
        return false;
    }
    if (weak != nullptr) {
        *weak = result == LOOKUP_HOST && host_weak_definition(*address, name);
    }
#ifdef DARWIN_WORKER
    if (result == LOOKUP_HOST) {
        worker_symbol_used(library->path, name);
    } else if (result == LOOKUP_STATEFUL_SHIM) {
        worker_taint();
    }
#endif
    return true;
}

static bool dylib_in_dyld_cache(const darwin_image *image) {
    return (image->header->flags & MH_DYLIB_IN_CACHE) != 0 || (image->system && image->header->filetype == MH_DYLIB);
}

static bool load_order_search(darwin_image *caller, const char *name, bool coalesced, uintptr_t *address) {
    // dyld ignores strong cache definitions when coalescing opcode fixups from outside the cache (rdar://75956202).
    bool weak_opcode_client = coalesced && caller->has_opcode_fixups && !dylib_in_dyld_cache(caller);
    // dyld searches each image shallowly in load order, including explicit aliases.
    size_t count = caller != nullptr ? darwin_images.count : darwin_images_published;
    darwin_host_library *host = TAILQ_FIRST(&darwin_mapped_hosts);
    bool found = false;
    for (size_t i = 0; i < count || host != nullptr;) {
        uintptr_t definition;
        bool weak = true;
        bool cached;
        if (host != nullptr && (i == count || host->load_order < darwin_images.items[i]->load_order)) {
            darwin_host_library *library = host;
            host = TAILQ_NEXT(host, mapping);
            if (found || library->local ||
                !darwin_host_library_lookup(library, name, true, &definition, weak_opcode_client ? &weak : nullptr)) {
                continue;
            }
            cached = true;
        } else {
            darwin_image *image = darwin_images.items[i++];
            if (coalesced ? image->local || (image->header->flags & MH_WEAK_DEFINES) == 0
                          : image->local && image != caller) {
                continue;
            }
            if (!image_export(image, name, &definition, coalesced ? &weak : nullptr)) {
                continue;
            }
            cached = dylib_in_dyld_cache(image);
        }
        if (weak_opcode_client && !weak && cached) {
            continue;
        }
        if (found && weak) {
            continue;
        }
        *address = definition;
        if (!coalesced || !weak) {
            return true;
        }
        found = true;
    }
    return found;
}

bool darwin_flat_lookup(darwin_image *caller, const char *name, uintptr_t *address) {
    return load_order_search(caller, name, false, address);
}

bool darwin_weak_lookup(darwin_image *caller, const char *name, uintptr_t *address) {
    return load_order_search(caller, name, true, address) ||
           (caller->local && image_export(caller, name, address, nullptr));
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
    overrides = (const void *)getsectiondata(&DARWIN_RUNNER_HEADER, "__DATA_CONST", "__darwin_ovrd", &size);
    override_count = size / sizeof(*overrides);
#ifdef DARWIN_WORKER
    return 0;
#else
    return darwin_missing_init();
#endif
}
