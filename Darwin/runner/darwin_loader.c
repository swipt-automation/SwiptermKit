#include "darwin_internal.h"
#include "darwin_dyld_process.h"
#include "darwin_xpc_service.h"

#include <TargetConditionals.h>
#include <crt_externs.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/fixup-chains.h>
#include <objc/runtime.h>
#include <ptrauth.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/queue.h>
#include <unistd.h>

typedef struct {
    darwin_image **items;
    size_t count;
    size_t capacity;
} image_list;

static void image_list_add(image_list *list, darwin_image *image) {
    for (size_t index = 0; index < list->count; ++index) {
        if (list->items[index] == image) {
            return;
        }
    }
    if (list->count == list->capacity) {
        list->capacity = list->capacity == 0 ? 8 : list->capacity * 2;
        list->items = realloc(list->items, list->capacity * sizeof(darwin_image *));
    }
    list->items[list->count++] = image;
}

darwin_image *darwin_main_image;
static image_list images;
static size_t published;
static size_t load_order;

static const char *library_path, *framework_path;
static char **apple;
static struct {
    const struct mach_header *mh;
    int *argc;
    char ***argv, ***envp, **progname;
} program_vars;

// A recursive pthread mutex still identifies the parent thread as its owner in the fork child.
static pthread_mutex_t loader_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local unsigned loader_depth;

void darwin_loader_lock(void) {
    if (!loader_depth++) {
        pthread_mutex_lock(&loader_lock);
    }
}

void darwin_loader_unlock(void) {
    if (!--loader_depth) {
        pthread_mutex_unlock(&loader_lock);
    }
}

size_t darwin_image_count(void) {
    pthread_mutex_lock(&darwin_locks.images);
    size_t count = published;
    pthread_mutex_unlock(&darwin_locks.images);
    return count;
}

darwin_image *darwin_image_at(size_t index) {
    pthread_mutex_lock(&darwin_locks.images);
    darwin_image *result = index < published ? images.items[index] : nullptr;
    pthread_mutex_unlock(&darwin_locks.images);
    return result;
}

darwin_image *darwin_image_containing(uintptr_t address) {
    pthread_mutex_lock(&darwin_locks.images);
    darwin_image *result = nullptr;
    for (size_t i = 0; i < published; ++i) {
        darwin_image *image = images.items[i];
        if (address - image->base < image->size) {
            result = image;
            break;
        }
    }
    pthread_mutex_unlock(&darwin_locks.images);
    return result;
}

// MARK: - Unwind and runtime registration

typedef struct {
    uintptr_t dso_base;
    uintptr_t dwarf_section;
    size_t dwarf_section_length;
    uintptr_t compact_unwind_section;
    size_t compact_unwind_section_length;
} unwind_sections;

static int unwind_find(uintptr_t address, unwind_sections *info) {
    darwin_image *image = darwin_image_containing(address);
    if (image == nullptr) {
        return 0;
    }
    *info = (unwind_sections){
        .dso_base = image->base,
        .dwarf_section = image->eh_frame == 0 ? 0 : image->base + image->eh_frame,
        .dwarf_section_length = image->eh_frame_size,
        .compact_unwind_section = image->unwind_info == 0 ? 0 : image->base + image->unwind_info,
        .compact_unwind_section_length = image->unwind_info_size,
    };
    return 1;
}

// MARK: - Parsing

static uint64_t read_uleb(const uint8_t **cursor, const uint8_t *end) {
    uint64_t result = 0;
    int shift = 0;
    while (*cursor < end) {
        uint8_t byte = *(*cursor)++;
        result |= (uint64_t)(byte & 0x7F) << shift;
        shift += 7;
        if ((byte & 0x80) == 0) {
            break;
        }
    }
    return result;
}

static int64_t read_sleb(const uint8_t **cursor, const uint8_t *end) {
    int64_t result = 0;
    int shift = 0;
    uint8_t byte = 0;
    while (*cursor < end) {
        byte = *(*cursor)++;
        result |= (int64_t)(byte & 0x7F) << shift;
        shift += 7;
        if ((byte & 0x80) == 0) {
            break;
        }
    }
    if (shift < 64 && (byte & 0x40) != 0) {
        result |= -((int64_t)1 << shift);
    }
    return result;
}

static bool parse_image(darwin_image *image, char **error_message) {
    const struct mach_header_64 *header = image->header;
    if (header->filetype != MH_EXECUTE && header->filetype != MH_DYLIB && header->filetype != MH_BUNDLE) {
        darwin_set_error(error_message, "%s: unsupported Mach-O file type %u", image->path, header->filetype);
        return false;
    }
    const uint8_t *cursor = (const uint8_t *)(header + 1);
    image->sections = calloc(image->section_count, sizeof(*image->sections));
    uint32_t section_count = 0;
    image->deps = calloc(header->ncmds, sizeof(darwin_dep));
    image->rpaths = calloc(header->ncmds, sizeof(char *));
    for (uint32_t index = 0; index < header->ncmds; ++index) {
        const struct load_command *command = (const void *)cursor;
        switch (command->cmd) {
        case LC_SEGMENT_64: {
            const struct segment_command_64 *segment = (const void *)command;
            memcpy(&image->sections[section_count], segment + 1, segment->nsects * sizeof(struct section_64));
            section_count += segment->nsects;
            break;
        }
        case LC_LOAD_DYLIB:
        case LC_LOAD_WEAK_DYLIB:
        case LC_REEXPORT_DYLIB:
        case LC_LOAD_UPWARD_DYLIB:
        case LC_LAZY_LOAD_DYLIB: {
            const struct dylib_command *dylib = (const void *)command;
            darwin_dep *dep = &image->deps[image->dep_count++];
            dep->name = (const char *)command + dylib->dylib.name.offset;
            dep->weak = command->cmd == LC_LOAD_WEAK_DYLIB;
            dep->reexport = command->cmd == LC_REEXPORT_DYLIB;
            dep->upward = command->cmd == LC_LOAD_UPWARD_DYLIB;
            break;
        }
        case LC_ID_DYLIB: {
            const struct dylib_command *dylib = (const void *)command;
            image->install_name = (const char *)command + dylib->dylib.name.offset;
            break;
        }
        case LC_RPATH: {
            const struct rpath_command *rpath = (const void *)command;
            image->rpaths[image->rpath_count++] = (char *)command + rpath->path.offset;
            break;
        }
        case LC_DYLD_CHAINED_FIXUPS:
            image->chained_fixups = (const void *)command;
            break;
        case LC_DYLD_EXPORTS_TRIE: {
            const struct linkedit_data_command *trie = (const void *)command;
            image->exports = image->slice + trie->dataoff;
            image->exports_size = trie->datasize;
            break;
        }
        case LC_DYLD_INFO:
        case LC_DYLD_INFO_ONLY: {
            image->dyld_info = (const void *)command;
            if (image->dyld_info->export_size != 0) {
                image->exports = image->slice + image->dyld_info->export_off;
                image->exports_size = image->dyld_info->export_size;
            }
            break;
        }
        default:
            break;
        }
        cursor += command->cmdsize;
    }

    uint64_t low = image->vm_base;
    uint64_t tlv_low = UINT64_MAX, tlv_high = 0, tlv_init_end = 0;
    for (uint32_t index = 0; index < section_count; ++index) {
        const struct section_64 *section = &image->sections[index];
        uint32_t type = section->flags & SECTION_TYPE;
        if (type == S_THREAD_LOCAL_REGULAR || type == S_THREAD_LOCAL_ZEROFILL) {
            tlv_low = section->addr < tlv_low ? section->addr : tlv_low;
            tlv_high = section->addr + section->size > tlv_high ? section->addr + section->size : tlv_high;
            if (type == S_THREAD_LOCAL_REGULAR && section->addr + section->size > tlv_init_end) {
                tlv_init_end = section->addr + section->size;
            }
        }
        if (strncmp(section->sectname, "__eh_frame", 16) == 0) {
            image->eh_frame = section->addr - low;
            image->eh_frame_size = section->size;
        } else if (strncmp(section->sectname, "__unwind_info", 16) == 0) {
            image->unwind_info = section->addr - low;
            image->unwind_info_size = section->size;
        } else if (strncmp(section->sectname, "__swift5_", 9) == 0) {
            image->has_objc = true;
        } else {
            static const char *const definitions[] = {"__objc_classlist", "__objc_nlclslist", "__objc_catlist",
                                                      "__objc_catlist2",  "__objc_nlcatlist", "__objc_protolist"};
            for (size_t name = 0; name < sizeof(definitions) / sizeof(definitions[0]); ++name) {
                image->has_objc |= strncmp(section->sectname, definitions[name], 16) == 0;
            }
        }
    }
    if (tlv_high != 0) {
        image->tlv_start = tlv_low - low;
        image->tlv_size = tlv_high - tlv_low;
        image->tlv_init_size = tlv_init_end > tlv_low ? tlv_init_end - tlv_low : 0;
    }
    return true;
}

// MARK: - Image files

// Collapses "." and ".." components and repeated slashes of an absolute path without looking at the file system, as
// dyld does with the paths it builds from @executable_path, @loader_path and LC_RPATH.
static void normalize_path(char *path) {
    if (path[0] != '/') {
        return;
    }
    char *out = path;
    const char *in = path;
    while (*in != '\0') {
        while (*in == '/') {
            in++;
        }
        const char *end = in + strcspn(in, "/");
        size_t length = (size_t)(end - in);
        if (length == 0) {
            break;
        }
        if (length == 1 && in[0] == '.') {
            in = end;
            continue;
        }
        if (length == 2 && in[0] == '.' && in[1] == '.') {
            while (out > path && *--out != '/') {
            }
            in = end;
            continue;
        }
        *out++ = '/';
        memmove(out, in, length);
        out += length;
        in = end;
    }
    if (out == path) {
        *out++ = '/';
    }
    *out = '\0';
}

static darwin_image *image_loaded(const char *name, size_t count) {
    for (size_t index = 0; index < count; ++index) {
        darwin_image *image = images.items[index];
        if (strcmp(image->path, name) == 0 ||
            (image->install_name != nullptr && strcmp(image->install_name, name) == 0)) {
            return image;
        }
    }
    return nullptr;
}

static void unmap_host(darwin_host_library *host);

typedef struct class_fixup {
    struct class_fixup *next;
    const char *library;
    const char *name;
    uint64_t *slot;
    uint64_t addend;
    bool authenticated;
} class_fixup;

static void image_discard_record(darwin_image *image) {
    while (image->class_fixups) {
        class_fixup *fixup = image->class_fixups;
        image->class_fixups = fixup->next;
        free(fixup);
    }
    if (image->base != 0) {
        munmap((void *)image->base, image->size);
    }
    if (image->file != nullptr) {
        munmap(image->file, image->file_size);
    }
    if (image->tlv_key != 0) {
        pthread_key_delete(image->tlv_key);
    }
    for (uint32_t i = 0; i < image->dep_count; ++i) {
        if (image->deps[i].kind == DARWIN_DEP_HOST) {
            unmap_host(image->deps[i].host);
        }
    }
    free(image->sections);
    free(image->deps);
    free(image->rpaths);
    free(image->path);
    free(image->host_path);
    free(image);
}

typedef struct {
    char path[DARWIN_PATH_MAX];
    darwin_node node;
    darwin_image *candidate;
    int fd;
} library_file;

static void release_library_file(library_file *file) {
    if (file->candidate) {
        image_discard_record(file->candidate);
        close(file->fd);
        file->candidate = nullptr;
    }
    darwin_node_release(&file->node);
}

static darwin_image *loaded_file(const library_file *file) {
    const struct stat *st = &file->node.host;
    for (size_t i = 0; i < images.count; ++i) {
        darwin_image *existing = images.items[i];
        if (existing->dev == st->st_dev && existing->ino == st->st_ino) {
            return existing;
        }
    }
    return nullptr;
}

static int image_open(library_file *file) {
    file->fd = darwin_node_open_host(&file->node, O_RDONLY | O_CLOEXEC);
    if (file->fd < 0) {
        return errno;
    }
    file->candidate = calloc(1, sizeof(darwin_image));
    return darwin_read_image(file->candidate, file->fd);
}

static int image_map(library_file *file, darwin_image **out, char **error_message) {
    int error = file->candidate ? 0 : image_open(file);
    darwin_image *image = file->candidate;
    char host[PATH_MAX];
    if (error == 0 && darwin_node_host_path(&file->node, host) != 0) {
        error = errno;
    }
    if (error == 0) {
        image->path = strdup(file->path);
        image->host_path = strdup(host);
        if (!parse_image(image, error_message)) {
            return ENOEXEC;
        }
        error = darwin_map_segments(image, file->fd);
    }
    if (error == 0 && image->tlv_size != 0) {
        error = pthread_key_create(&image->tlv_key, free);
    }
    if (error != 0) {
        darwin_set_error(error_message, "%s: %s", file->path, strerror(error));
        return error;
    }
    close(file->fd);
    file->candidate = nullptr;
    image->load_order = ++load_order;
    pthread_mutex_lock(&darwin_locks.images);
    image_list_add(&images, image);
    pthread_mutex_unlock(&darwin_locks.images);
    *out = image;
    return 0;
}

// The images whose loading led to the current load, innermost first. An @rpath search tries the LC_RPATHs of each in
// turn and then those of the main executable, as dyld does.
typedef struct load_chain {
    darwin_image *image;
    struct load_chain *previous;
    // The canonical base for @loader_path belongs to this image in this traversal only.
    char *loader_directory;
} load_chain;

static void release_load_chain(load_chain *link) {
    free(link->loader_directory);
}

static load_chain caller_chain(darwin_image *caller, load_chain *main) {
    return (load_chain){
        .image = caller ?: darwin_main_image,
        .previous = caller && caller != darwin_main_image ? main : nullptr,
    };
}

static bool expand_path(load_chain *link, const char *name, char *out, size_t size) {
    const char *image_path = nullptr;
    const char *directory = "";
    char real_guest[DARWIN_PATH_MAX];
    bool remember = false;
    if (strncmp(name, "@executable_path", 16) == 0) {
        name += 16;
        image_path = darwin_main_image->path;
    } else if (strncmp(name, "@loader_path", 12) == 0) {
        name += 12;
        if (link->loader_directory) {
            directory = link->loader_directory;
        } else {
            // Resolve the image itself, even when it was opened through a symbolic link. Retry failures.
            char real_host[PATH_MAX];
            image_path = link->image->path;
            if (realpath(link->image->host_path, real_host) != nullptr) {
                remember = darwin_path_to_guest(real_host, real_guest);
                image_path = real_guest;
            }
        }
    }
    size_t length = strlen(directory);
    if (image_path) {
        const char *slash = strrchr(image_path, '/');
        length = slash ? (size_t)(slash - image_path) : 0;
        directory = image_path;
        if (remember) {
            link->loader_directory = strndup(directory, length);
        }
    }
    if (snprintf(out, size, "%.*s%s", (int)length, directory, name) >= (int)size) {
        return false;
    }
    normalize_path(out);
    return true;
}

static bool is_libsystem(const char *name) {
    return strncmp(name, "/usr/lib/libSystem.", 19) == 0 || strncmp(name, "/usr/lib/system/", 16) == 0;
}

static bool is_host_name(const char *name) {
    return strncmp(name, "@host/", 6) == 0;
}

void darwin_library_flat_name(const char *name, char *out, size_t size) {
    size_t length = 0;
    while (*name != '\0' && length + 1 < size) {
        const char *binary = strncmp(name, ".framework/Versions/", 20) == 0 ? strchr(name + 20, '/') : nullptr;
        if (binary != nullptr) {
            length += strlcpy(out + length, ".framework", size - length);
            length = length < size ? length : size - 1;
            name = binary;
            continue;
        }
        out[length++] = *name++;
    }
    out[length] = '\0';
}

static void host_library_path(const char *name, char *out, size_t size) {
#if TARGET_OS_IOS
    darwin_library_flat_name(name, out, size);
    // iOS 15 ships ColorSync under PrivateFrameworks.
    if (strcmp(out, "/System/Library/Frameworks/ColorSync.framework/ColorSync") == 0 &&
        !_dyld_shared_cache_contains_path(out)) {
        strlcpy(out, "/System/Library/PrivateFrameworks/ColorSync.framework/ColorSync", size);
    }
#else
    strlcpy(out, name, size);
#endif
}

static bool shim__dyld_shared_cache_contains_path(const char *path) {
    char host[DARWIN_PATH_MAX];
    host_library_path(path, host, sizeof(host));
    return _dyld_shared_cache_contains_path(host);
}
DARWIN_SHIM(_dyld_shared_cache_contains_path)

// MARK: - Host libraries

struct darwin_host_library {
    char *path;
    void *handle;
    size_t load_order;
    unsigned mappings;
    unsigned opens;
    bool local;
    char private_handle;
    TAILQ_ENTRY(darwin_host_library) mapping;
};

static darwin_host_library **host_libraries;
static size_t host_library_count;
static TAILQ_HEAD(, darwin_host_library) mapped_hosts = TAILQ_HEAD_INITIALIZER(mapped_hosts);

static void map_host(darwin_host_library *host, bool local) {
    if (!host->mappings++) {
        host->load_order = ++load_order;
        host->local = local;
        TAILQ_INSERT_TAIL(&mapped_hosts, host, mapping);
    } else if (!local) {
        host->local = false;
    }
}

static void unmap_host(darwin_host_library *host) {
    if (!--host->mappings) {
        TAILQ_REMOVE(&mapped_hosts, host, mapping);
    }
}

static darwin_host_library *host_library_named_locked(const char *path) {
    for (size_t index = 0; index < host_library_count; ++index) {
        if (strcmp(host_libraries[index]->path, path) == 0) {
            return host_libraries[index];
        }
    }
    return nullptr;
}

darwin_host_library *darwin_host_library_open(const char *name) {
    char path[DARWIN_PATH_MAX];
    host_library_path(name, path, sizeof(path));
    pthread_mutex_lock(&darwin_locks.host_library);
    darwin_host_library *library = host_library_named_locked(path);
    pthread_mutex_unlock(&darwin_locks.host_library);
    if (library != nullptr) {
        return library;
    }
    void *handle = _dyld_shared_cache_contains_path(path) ? dlopen(path, RTLD_LAZY | RTLD_GLOBAL | RTLD_FIRST) : nullptr;
    if (handle == nullptr) {
        return nullptr;
    }
    pthread_mutex_lock(&darwin_locks.host_library);
    library = host_library_named_locked(path);
    if (library == nullptr) {
        library = calloc(1, sizeof(*library));
        library->path = strdup(path);
        library->handle = handle;
        handle = nullptr;
        host_libraries = realloc(host_libraries, (host_library_count + 1) * sizeof(*host_libraries));
        host_libraries[host_library_count++] = library;
    }
    pthread_mutex_unlock(&darwin_locks.host_library);
    if (handle != nullptr) {
        dlclose(handle);
    }
    return library;
}

darwin_host_library *darwin_host_library_for_handle(const void *handle) {
    pthread_mutex_lock(&darwin_locks.host_library);
    darwin_host_library *found = nullptr;
    for (size_t index = 0; index < host_library_count; ++index) {
        darwin_host_library *host = host_libraries[index];
        if (handle == host || handle == &host->private_handle) {
            found = host;
            break;
        }
    }
    pthread_mutex_unlock(&darwin_locks.host_library);
    return found;
}

void *darwin_host_library_handle(const darwin_host_library *library) {
    return library->handle;
}

typedef enum {
    LIBRARY_NONE,
    LIBRARY_FILE,
    LIBRARY_HOST,
} library_location;

// A library path names a file of the container, or else the image of the host's shared cache at that path.
static library_location locate_library(library_file *file) {
    if (darwin_namespace_resolve(&darwin_runtime, file->path, true, &file->node) &&
        file->node.exists && S_ISREG(file->node.host.st_mode)) {
        return LIBRARY_FILE;
    }
    return shim__dyld_shared_cache_contains_path(file->path) ? LIBRARY_HOST : LIBRARY_NONE;
}

static int load_dependencies(darwin_image *image, load_chain *previous, char **error_message);

static library_location rpath_search(load_chain *link, const char *rest, library_file *file) {
    darwin_image *owner = link->image;
    for (uint32_t index = 0; index < owner->rpath_count; ++index) {
        char base[DARWIN_PATH_MAX];
        if (expand_path(link, owner->rpaths[index], base, sizeof(base)) &&
            snprintf(file->path, sizeof(file->path), "%s/%s", base, rest) < (int)sizeof(file->path)) {
            normalize_path(file->path);
            library_location location = locate_library(file);
            if (location != LIBRARY_NONE) {
                return location;
            }
        }
    }
    return LIBRARY_NONE;
}

// "Foo.framework/Foo" or "Foo.framework/Versions/A/Foo" at the end of `path`, as dyld's getFrameworkPartialPath.
static const char *framework_partial_path(const char *path) {
    const char *suffix = nullptr;
    for (const char *found = strstr(path, ".framework/"); found != nullptr; found = strstr(found + 1, ".framework/")) {
        suffix = found;
    }
    if (suffix == nullptr) {
        return nullptr;
    }
    const char *start = suffix;
    while (start > path && start[-1] != '/') {
        start--;
    }
    const char *leaf = strrchr(path, '/');
    size_t length = (size_t)(suffix - start);
    return strlen(leaf + 1) == length && strncmp(start, leaf + 1, length) == 0 ? start : nullptr;
}

// dyld's standard fallback directories, which it searches for the libraries of binaries built with an SDK older than
// macOS 14.
static library_location fallback_search(const char *name, library_file *file) {
    static const char *const framework_directories[] = {"/Library/Frameworks", "/System/Library/Frameworks"};
    static const char *const library_directories[] = {"/usr/local/lib", "/usr/lib"};
    const char *partial = framework_partial_path(name);
    const char *leaf = strrchr(name, '/');
    leaf = partial != nullptr ? partial : leaf == nullptr ? name : leaf + 1;
    const char *const *directories = partial != nullptr ? framework_directories : library_directories;
    for (size_t index = 0; index < 2; ++index) {
        if (snprintf(file->path, sizeof(file->path), "%s/%s", directories[index], leaf) >= (int)sizeof(file->path) ||
            strcmp(file->path, name) == 0) {
            continue;
        }
        library_location location = locate_library(file);
        if (location != LIBRARY_NONE) {
            return location;
        }
    }
    return LIBRARY_NONE;
}

#if TARGET_OS_IOS
static const char *header_install_name(const struct mach_header_64 *header) {
    const uint8_t *cursor = (const uint8_t *)(header + 1);
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        const struct load_command *lc = (const void *)cursor;
        if (lc->cmd == LC_ID_DYLIB && lc->cmdsize >= sizeof(struct dylib_command)) {
            uint32_t offset = ((const struct dylib_command *)lc)->dylib.name.offset;
            return offset < lc->cmdsize ? (const char *)lc + offset : nullptr;
        }
        cursor += lc->cmdsize;
    }
    return nullptr;
}

// Host frameworks in the dyld shared cache bind directly to the host's own public frameworks and /usr/lib libraries, so
// loading a second guest copy from DYLD_FRAMEWORK_PATH or DYLD_LIBRARY_PATH would split types across two instances.
static bool shadows_host_system_library(const struct mach_header_64 *header) {
    const char *name = header_install_name(header);
    if (name == nullptr) {
        return false;
    }
    if (strncmp(name, "/System/Library/Frameworks/", 27) != 0 && strncmp(name, "/usr/lib/", 9) != 0) {
        return false;
    }
    return shim__dyld_shared_cache_contains_path(name);
}
#endif

// A search directory can contain a framework of the right name and architecture built
// for a different platform, in particular an iOS simulator. Continue to the next directory.
static bool library_candidate(library_file *file) {
    darwin_node *node = &file->node;
    if (!darwin_namespace_resolve(&darwin_runtime, file->path, true, node) || !node->exists ||
        !S_ISREG(node->host.st_mode)) {
        return false;
    }
    darwin_image *image = loaded_file(file);
    const struct mach_header_64 *header = nullptr;
    bool macos = false;
    if (image != nullptr) {
        header = image->header;
        macos = image->macos;
    } else if (image_open(file) == 0) {
        header = file->candidate->header;
        macos = file->candidate->macos;
    }
    bool usable = header != nullptr && macos && header->filetype == MH_DYLIB;
#if TARGET_OS_IOS
    if (usable && shadows_host_system_library(header)) {
        usable = false;
    }
#endif
    if (!usable) {
        release_library_file(file);
    }
    return usable;
}

// Resolve paths relative to the importing image at the head of the chain.
static library_location find_library(load_chain *chain, const char *name, library_file *file) {
    char *path = file->path;
    size_t size = sizeof(file->path);
    if (is_libsystem(name)) {
        strlcpy(path, "/usr/lib/libSystem.B.dylib", size);
        return LIBRARY_HOST;
    }
    if (is_host_name(name)) {
        return strlcpy(path, name + 5, size) < size ? LIBRARY_HOST : LIBRARY_NONE;
    }
    library_location location = LIBRARY_NONE;
    if (library_path != nullptr || framework_path != nullptr) {
        const char *framework = framework_partial_path(name);
        const char *directories = framework != nullptr ? framework_path : library_path;
        const char *leaf = strrchr(name, '/');
        leaf = framework != nullptr ? framework : leaf != nullptr ? leaf + 1 : name;
        for (const char *directory = directories; directory != nullptr && *directory;) {
            size_t length = strcspn(directory, ":");
            if (*directory == '/' && length < size &&
                snprintf(path, size, "%.*s/%s", (int)length, directory, leaf) < (int)size) {
                normalize_path(path);
                if (library_candidate(file)) {
                    return LIBRARY_FILE;
                }
            }
            directory += length;
            if (*directory) {
                ++directory;
            }
        }
    }
    if (strncmp(name, "@rpath/", 7) == 0) {
        for (load_chain *link = chain; link != nullptr && location == LIBRARY_NONE; link = link->previous) {
            location = rpath_search(link, name + 7, file);
        }
    } else if (expand_path(chain, name, path, size)) {
        location = locate_library(file);
    }
    if (location == LIBRARY_NONE && chain->image->sdk_version < 0x000E0000) {
        location = fallback_search(name, file);
    }
    return location;
}

static int open_library_file(library_file *file, darwin_image **out, char **error_message) {
    darwin_image *loaded = image_loaded(file->path, images.count);
    if (!loaded) {
        loaded = loaded_file(file);
    }
    if (loaded) {
        *out = loaded;
        return 0;
    }
    return image_map(file, out, error_message);
}

static int resolve_dependency(darwin_dep *dep, load_chain *chain, char **error_message) {
    // Loaded images are matched by name before any search, so an install name stands for its image wherever it is.
    darwin_image *loaded = image_loaded(dep->name, images.count);
    if (loaded != nullptr) {
        dep->image = loaded;
        dep->kind = DARWIN_DEP_IMAGE;
        return 0;
    }
    library_file file __attribute__((cleanup(release_library_file))) = {};
    switch (find_library(chain, dep->name, &file)) {
    case LIBRARY_FILE: {
        int error = open_library_file(&file, &dep->image, error_message);
        if (error != 0) {
            return error;
        }
        dep->kind = DARWIN_DEP_IMAGE;
        return load_dependencies(dep->image, chain, error_message);
    }
    case LIBRARY_HOST:
        dep->host = darwin_host_library_open(file.path);
        if (!dep->host) {
            dep->kind = DARWIN_DEP_MISSING;
        } else if (is_host_name(dep->name) && !dep->reexport) {
            dep->kind = DARWIN_DEP_PRIVATE_HOST;
        } else {
            dep->kind = DARWIN_DEP_HOST;
            map_host(dep->host, false);
        }
        return 0;
    case LIBRARY_NONE:
        dep->kind = DARWIN_DEP_MISSING;
        return 0;
    }
}

static int load_dependencies(darwin_image *image, load_chain *previous, char **error_message) {
    if (image->visiting) {
        return 0;
    }
    image->visiting = true;
    load_chain chain __attribute__((cleanup(release_load_chain))) = {.image = image, .previous = previous};
    for (uint32_t index = 0; index < image->dep_count; ++index) {
        int error = resolve_dependency(&image->deps[index], &chain, error_message);
        if (error != 0) {
            return error;
        }
    }
    image->visiting = false;
    return 0;
}

// MARK: - Symbols

static const uint8_t *trie_find(const uint8_t *start, const uint8_t *end, const char *name) {
    const uint8_t *node = start;
    while (node < end) {
        const uint8_t *cursor = node;
        uint64_t terminal = read_uleb(&cursor, end);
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
            uint64_t offset = read_uleb(&children, end);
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
    if (image->exports != nullptr) {
        const uint8_t *end = image->exports + image->exports_size;
        const uint8_t *info = trie_find(image->exports, end, name);
        if (info != nullptr) {
            uint64_t flags = read_uleb(&info, end);
            if ((flags & EXPORT_SYMBOL_FLAGS_REEXPORT) != 0) {
                uint64_t ordinal = read_uleb(&info, end);
                const char *imported = (const char *)info;
                if (*imported == '\0') {
                    imported = name;
                }
                if (ordinal == 0 || ordinal > image->dep_count) {
                    return false;
                }
                return darwin_dep_lookup(&image->deps[ordinal - 1], imported, address);
            }
            uint64_t offset = read_uleb(&info, end);
            switch (flags & EXPORT_SYMBOL_FLAGS_KIND_MASK) {
            case EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE:
                *address = (uintptr_t)offset;
                return true;
            default:
                if ((flags & EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER) != 0) {
                    uint64_t resolver = read_uleb(&info, end);
                    if (image->linked) {
                        uintptr_t (*function)(void) = (void *)(image->base + resolver);
                        *address = function();
                        return true;
                    }
                }
                *address = image->base + (uintptr_t)offset;
                return true;
            }
        }
    }
    return false;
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

static Class host_class(const char *library, const char *name) {
    Class cls = objc_lookUpClass(name);
    const char *owner = cls ? class_getImageName(cls) : nullptr;
    if (!owner) return Nil;
    char path[DARWIN_PATH_MAX];
    host_library_path(is_host_name(library) ? library + 5 : library, path, sizeof(path));
    return strcmp(owner, path) == 0 ? cls : Nil;
}

Class darwin_superclass(const char *library, const char *name) {
    darwin_image *image = image_loaded(library, images.count);
    if (!image) return host_class(library, name);
    char symbol[strlen(name) + sizeof("_OBJC_CLASS_$_")];
    snprintf(symbol, sizeof(symbol), "_OBJC_CLASS_$_%s", name);
    uintptr_t address;
    if (!darwin_image_lookup(image, symbol, &address)) return Nil;
    // iOS 17 requires an already realized superclass in objc_allocateClassPair.
    // Looking it up realizes the class without sending +initialize.
    objc_lookUpClass(name);
    return (Class)address;
}

bool darwin_host_library_lookup(darwin_host_library *library, const char *name, uintptr_t *address) {
    return darwin_host_symbol_resolve(library->handle, library->path, name, false, address);
}

bool darwin_dep_lookup(darwin_dep *dep, const char *name, uintptr_t *address) {
    switch (dep->kind) {
    case DARWIN_DEP_IMAGE:
        return darwin_image_lookup(dep->image, name, address);
    case DARWIN_DEP_HOST:
    case DARWIN_DEP_PRIVATE_HOST:
        return darwin_host_library_lookup(dep->host, name, address);
    case DARWIN_DEP_MISSING:
        // Some macOS frameworks have no host image on iOS. Their guest implementations still bind by install name.
        return darwin_override_resolve(dep->name, name, false, address);
    }
}

static bool resolve_flat(darwin_image *caller, const char *name, uintptr_t *address) {
    // dyld searches each image shallowly in load order, including explicit aliases.
    size_t count = caller ? images.count : published;
    darwin_host_library *host = TAILQ_FIRST(&mapped_hosts);
    for (size_t i = 0; i < count || host;) {
        if (host && (i == count || host->load_order < images.items[i]->load_order)) {
            if (!host->local && darwin_host_symbol_resolve(host->handle, host->path, name, true, address)) {
                return true;
            }
            host = TAILQ_NEXT(host, mapping);
        } else {
            darwin_image *image = images.items[i++];
            if ((!image->local || image == caller) && image_export(image, name, address)) {
                return true;
            }
        }
    }
    return false;
}

void *darwin_lookup_default(const char *mangled) {
    uintptr_t address;
    darwin_loader_lock();
    bool found = resolve_flat(nullptr, mangled, &address);
    darwin_loader_unlock();
    return found ? (void *)address : nullptr;
}

// MARK: - Import audit

typedef struct {
    const char *reason;
    const char *importer;
    const char *library;
    const char *name;
    bool weak;
} audit_import;

static struct {
    bool active;
    audit_import *imports;
    size_t count;
    size_t capacity;
} import_audit;

// The host image that defines `mangled` among those loaded, which need not be the library the import names.
static const char *host_definition(const char *mangled) {
    if (mangled[0] != '_') {
        return nullptr;
    }
    void *symbol = dlsym(RTLD_DEFAULT, mangled + 1);
    const char *variant = strchr(mangled, '$');
    if (symbol == nullptr && variant != nullptr) {
        char name[256];
        snprintf(name, sizeof(name), "%.*s", (int)(variant - mangled - 1), mangled + 1);
        symbol = dlsym(RTLD_DEFAULT, name);
    }
    Dl_info info;
    return symbol != nullptr && dladdr(symbol, &info) != 0 ? info.dli_fname : nullptr;
}

static void audit_unresolved(darwin_image *image, const darwin_dep *dep, const char *library, const char *name,
                             bool weak) {
    const char *reason = dep != nullptr && dep->kind == DARWIN_DEP_MISSING ? "library" : "absent";
    if (import_audit.count == import_audit.capacity) {
        import_audit.capacity = import_audit.capacity == 0 ? 256 : import_audit.capacity * 2;
        import_audit.imports = realloc(import_audit.imports, import_audit.capacity * sizeof(*import_audit.imports));
    }
    import_audit.imports[import_audit.count++] = (audit_import){reason, image->path, library, name, weak};
}

typedef struct {
    uintptr_t address;
    const char *library;
    const char *name;
    int64_t addend;
} bind_target;

static void resolve_bind(darwin_image *image, int64_t ordinal, const char *name, bool weak_import, bind_target *target) {
    uintptr_t address = 0;
    bool found = false;
    const char *library = "flat namespace";
    darwin_dep *dep = nullptr;
    if (ordinal > 0 && (uint64_t)ordinal <= image->dep_count) {
        dep = &image->deps[ordinal - 1];
        library = dep->name;
        found = darwin_dep_lookup(dep, name, &address);
        // As with dyld, every symbol of a weakly linked library that is missing binds to 0.
        weak_import = weak_import || (dep->weak && dep->kind == DARWIN_DEP_MISSING);
    } else if (ordinal == BIND_SPECIAL_DYLIB_SELF) {
        found = darwin_image_lookup(image, name, &address);
    } else if (ordinal == BIND_SPECIAL_DYLIB_MAIN_EXECUTABLE) {
        found = darwin_image_lookup(darwin_main_image, name, &address);
    } else {
        found = resolve_flat(image, name, &address);
    }
    if (found) {
        target->address = address;
        return;
    }
    bool meta;
    const char *class_name = weak_import ? nullptr : darwin_class_symbol(name, &meta);
    if (class_name) {
        // Some host frameworks register classes that they do not export. Only strong
        // imports may use them, and only from the framework that owns the class.
        Class cls = host_class(library, class_name);
        if (cls) {
            target->address = (uintptr_t)(meta ? object_getClass((id)cls) : cls);
            return;
        }
    }
    if (import_audit.active) {
        audit_unresolved(image, dep, library, name, weak_import);
    } else if (class_name) {
        target->library = library;
        target->name = name;
    } else if (!weak_import) {
        target->address = darwin_missing_symbol(library, name, image->minimum_version);
    }
}

// MARK: - Fixups

static uint64_t sign_fixup(uint64_t value, const struct dyld_chained_ptr_arm64e_auth_rebase *auth, uint64_t location) {
    if (value == 0) {
        return 0;
    }
    uint64_t discriminator =
        auth->addrDiv != 0 ? (location & 0x0000FFFFFFFFFFFF) | ((uint64_t)auth->diversity << 48) : auth->diversity;
    switch (auth->key) {
    case 0:
        __asm__(".arch_extension pauth\n\tpacia %0, %1" : "+r"(value) : "r"(discriminator));
        break;
    case 1:
        __asm__(".arch_extension pauth\n\tpacib %0, %1" : "+r"(value) : "r"(discriminator));
        break;
    case 2:
        __asm__(".arch_extension pauth\n\tpacda %0, %1" : "+r"(value) : "r"(discriminator));
        break;
    case 3:
        __asm__(".arch_extension pauth\n\tpacdb %0, %1" : "+r"(value) : "r"(discriminator));
        break;
    }
    return value;
}

static void bind_slot(darwin_image *image, uint64_t *slot, const bind_target *target, int64_t addend,
                      const struct dyld_chained_ptr_arm64e_auth_rebase *signing) {
    uint64_t offset = (uint64_t)target->addend + (uint64_t)addend;
    if (target->library) {
        class_fixup *fixup = malloc(sizeof(*fixup));
        *fixup = (class_fixup){image->class_fixups, target->library, target->name, slot, offset, signing != nullptr};
        image->class_fixups = fixup;
        return;
    }
    uint64_t value = target->address ? target->address + offset : 0;
    *slot = signing ? sign_fixup(value, signing, (uintptr_t)slot) : value;
}

static const char *chained_import(const struct dyld_chained_fixups_header *header, uint32_t index, int64_t *ordinal,
                                  bool *weak, int64_t *addend) {
    const char *symbols = (const char *)header + header->symbols_offset;
    const uint8_t *imports = (const uint8_t *)header + header->imports_offset;
    switch (header->imports_format) {
    case DYLD_CHAINED_IMPORT: {
        const struct dyld_chained_import *import = (const void *)(imports + index * sizeof(*import));
        *ordinal = (int8_t)import->lib_ordinal;
        *weak = import->weak_import;
        *addend = 0;
        return symbols + import->name_offset;
    }
    case DYLD_CHAINED_IMPORT_ADDEND: {
        const struct dyld_chained_import_addend *import = (const void *)(imports + index * sizeof(*import));
        *ordinal = (int8_t)import->lib_ordinal;
        *weak = import->weak_import;
        *addend = import->addend;
        return symbols + import->name_offset;
    }
    case DYLD_CHAINED_IMPORT_ADDEND64: {
        const struct dyld_chained_import_addend64 *import = (const void *)(imports + index * sizeof(*import));
        *ordinal = (int16_t)import->lib_ordinal;
        *weak = import->weak_import;
        *addend = (int64_t)import->addend;
        return symbols + import->name_offset;
    }
    default:
        return nullptr;
    }
}

static bool apply_chained_fixups(darwin_image *image, char **error_message) {
    const uint8_t *data = image->slice + image->chained_fixups->dataoff;
    const struct dyld_chained_fixups_header *header = (const void *)data;
    if (header->fixups_version != 0) {
        darwin_set_error(error_message, "%s: unsupported chained fixups version %u", image->path,
                         header->fixups_version);
        return false;
    }
    uint32_t import_count = header->imports_count;
    bind_target *targets = calloc(import_count, sizeof(*targets));
    for (uint32_t index = 0; index < import_count; ++index) {
        int64_t ordinal;
        bool weak;
        const char *name = chained_import(header, index, &ordinal, &weak, &targets[index].addend);
        if (name == nullptr) {
            darwin_set_error(error_message, "%s: unsupported chained import format %u", image->path,
                             header->imports_format);
            free(targets);
            return false;
        }
        resolve_bind(image, ordinal, name, weak, &targets[index]);
    }
    const struct dyld_chained_starts_in_image *starts = (const void *)(data + header->starts_offset);
    bool ok = true;
    for (uint32_t segment = 0; segment < starts->seg_count && ok; ++segment) {
        if (starts->seg_info_offset[segment] == 0) {
            continue;
        }
        const struct dyld_chained_starts_in_segment *info =
            (const void *)((const uint8_t *)starts + starts->seg_info_offset[segment]);
        uint16_t format = info->pointer_format;
        bool arm64e = format == DYLD_CHAINED_PTR_ARM64E || format == DYLD_CHAINED_PTR_ARM64E_USERLAND ||
                      format == DYLD_CHAINED_PTR_ARM64E_USERLAND24;
        if (format != DYLD_CHAINED_PTR_64 && format != DYLD_CHAINED_PTR_64_OFFSET && !arm64e) {
            darwin_set_error(error_message, "%s: unsupported chained pointer format %u", image->path, format);
            ok = false;
            break;
        }
        for (uint32_t page = 0; page < info->page_count; ++page) {
            uint16_t start = info->page_start[page];
            if (start == DYLD_CHAINED_PTR_START_NONE) {
                continue;
            }
            uint64_t offset = info->segment_offset + (uint64_t)page * info->page_size + start;
            for (;;) {
                if (offset + 8 > image->size) {
                    darwin_set_error(error_message, "%s: chained fixup outside the image", image->path);
                    ok = false;
                    break;
                }
                uint64_t raw = *(uint64_t *)(image->base + offset);
                uint64_t next, ordinal = UINT64_MAX;
                int64_t addend = 0;
                uint64_t rebase_target = 0, high8 = 0;
                bool vmaddr_target = false;
                const struct dyld_chained_ptr_arm64e_auth_rebase *signing = nullptr;
                if (arm64e) {
                    const struct dyld_chained_ptr_arm64e_rebase *rebase = (const void *)&raw;
                    bool auth = rebase->auth != 0;
                    if (auth) {
                        signing = (const void *)&raw;
                    }
                    next = rebase->next;
                    if (rebase->bind != 0) {
                        if (format == DYLD_CHAINED_PTR_ARM64E_USERLAND24) {
                            const struct dyld_chained_ptr_arm64e_bind24 *bind = (const void *)&raw;
                            ordinal = bind->ordinal;
                            addend = auth ? 0 : (int64_t)((int32_t)(bind->addend << 13) >> 13);
                        } else {
                            const struct dyld_chained_ptr_arm64e_bind *bind = (const void *)&raw;
                            ordinal = bind->ordinal;
                            addend = auth ? 0 : (int64_t)((int32_t)(bind->addend << 13) >> 13);
                        }
                    } else if (auth) {
                        rebase_target =
                            ((const struct dyld_chained_ptr_arm64e_auth_rebase *)(const void *)&raw)->target;
                    } else {
                        rebase_target = rebase->target;
                        high8 = rebase->high8;
                        vmaddr_target = format == DYLD_CHAINED_PTR_ARM64E;
                    }
                } else if ((raw >> 63) != 0) {
                    const struct dyld_chained_ptr_64_bind *bind = (const void *)&raw;
                    next = bind->next;
                    ordinal = bind->ordinal;
                    addend = bind->addend;
                } else {
                    const struct dyld_chained_ptr_64_rebase *rebase = (const void *)&raw;
                    next = rebase->next;
                    rebase_target = rebase->target;
                    high8 = rebase->high8;
                    vmaddr_target = format == DYLD_CHAINED_PTR_64;
                }
                if (ordinal != UINT64_MAX) {
                    if (ordinal >= import_count) {
                        darwin_set_error(error_message, "%s: bind ordinal out of range", image->path);
                        ok = false;
                        break;
                    }
                    bind_slot(image, (uint64_t *)(image->base + offset), &targets[ordinal], addend, signing);
                } else {
                    if (vmaddr_target) {
                        rebase_target -= image->vm_base;
                    }
                    uint64_t value = (image->base + rebase_target) | (high8 << 56);
                    *(uint64_t *)(image->base + offset) =
                        signing != nullptr ? sign_fixup(value, signing, image->base + offset) : value;
                }
                if (next == 0) {
                    break;
                }
                offset += next * (arm64e ? 8 : 4);
            }
            if (!ok) {
                break;
            }
        }
    }
    free(targets);
    return ok;
}

static bool segment_offset(darwin_image *image, uint32_t index, uint64_t offset, uint64_t *out) {
    const uint8_t *cursor = (const uint8_t *)(image->header + 1);
    uint32_t segment_index = 0;
    for (uint32_t command_index = 0; command_index < image->header->ncmds; ++command_index) {
        const struct load_command *command = (const void *)cursor;
        if (command->cmd == LC_SEGMENT_64) {
            if (segment_index == index) {
                const struct segment_command_64 *segment = (const void *)command;
                *out = segment->vmaddr - image->vm_base + offset;
                return *out + 8 <= image->size;
            }
            segment_index++;
        }
        cursor += command->cmdsize;
    }
    return false;
}

static bool run_rebase_opcodes(darwin_image *image, char **error_message) {
    const struct dyld_info_command *info = image->dyld_info;
    const uint8_t *cursor = image->slice + info->rebase_off;
    const uint8_t *end = cursor + info->rebase_size;
    uint32_t segment = 0;
    uint64_t offset = 0;
    intptr_t slide = (intptr_t)image->base - (intptr_t)image->vm_base;
    while (cursor < end) {
        uint8_t byte = *cursor++;
        uint8_t immediate = byte & REBASE_IMMEDIATE_MASK;
        uint64_t count = 0, skip = 0;
        switch (byte & REBASE_OPCODE_MASK) {
        case REBASE_OPCODE_DONE:
            return true;
        case REBASE_OPCODE_SET_TYPE_IMM:
            break;
        case REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
            segment = immediate;
            offset = read_uleb(&cursor, end);
            break;
        case REBASE_OPCODE_ADD_ADDR_ULEB:
            offset += read_uleb(&cursor, end);
            break;
        case REBASE_OPCODE_ADD_ADDR_IMM_SCALED:
            offset += (uint64_t)immediate * 8;
            break;
        case REBASE_OPCODE_DO_REBASE_IMM_TIMES:
            count = immediate;
            break;
        case REBASE_OPCODE_DO_REBASE_ULEB_TIMES:
            count = read_uleb(&cursor, end);
            break;
        case REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB:
            count = 1;
            skip = read_uleb(&cursor, end);
            break;
        case REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB:
            count = read_uleb(&cursor, end);
            skip = read_uleb(&cursor, end);
            break;
        default:
            darwin_set_error(error_message, "%s: bad rebase opcode 0x%x", image->path, byte);
            return false;
        }
        for (uint64_t index = 0; index < count; ++index) {
            uint64_t location;
            if (!segment_offset(image, segment, offset, &location)) {
                darwin_set_error(error_message, "%s: rebase outside the image", image->path);
                return false;
            }
            *(uint64_t *)(image->base + location) += (uint64_t)slide;
            offset += 8 + skip;
        }
    }
    return true;
}

typedef enum {
    BIND_REGULAR,
    BIND_LAZY,
    BIND_WEAK,
} bind_kind;

static int run_bind_opcodes(darwin_image *image, uint32_t off, uint32_t size, bind_kind kind, char **error_message) {
    const uint8_t *cursor = image->slice + off;
    const uint8_t *end = cursor + size;
    uint32_t segment = 0;
    uint64_t offset = 0;
    int64_t ordinal = 0, addend = 0;
    const char *name = nullptr;
    bool weak_import = false;
    bool strong_definition = false;
    while (cursor < end) {
        uint8_t byte = *cursor++;
        uint8_t immediate = byte & BIND_IMMEDIATE_MASK;
        uint64_t count = 0, skip = 0;
        switch (byte & BIND_OPCODE_MASK) {
        case BIND_OPCODE_DONE:
            if (kind != BIND_LAZY) {
                return 0;
            }
            break;
        case BIND_OPCODE_SET_DYLIB_ORDINAL_IMM:
            ordinal = immediate;
            break;
        case BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB:
            ordinal = (int64_t)read_uleb(&cursor, end);
            break;
        case BIND_OPCODE_SET_DYLIB_SPECIAL_IMM:
            ordinal = immediate == 0 ? 0 : (int8_t)(BIND_OPCODE_MASK | immediate);
            break;
        case BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM:
            name = (const char *)cursor;
            cursor += strnlen(name, (size_t)(end - cursor)) + 1;
            weak_import = (immediate & BIND_SYMBOL_FLAGS_WEAK_IMPORT) != 0;
            strong_definition = (immediate & BIND_SYMBOL_FLAGS_NON_WEAK_DEFINITION) != 0;
            break;
        case BIND_OPCODE_SET_TYPE_IMM:
            break;
        case BIND_OPCODE_SET_ADDEND_SLEB:
            addend = read_sleb(&cursor, end);
            break;
        case BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
            segment = immediate;
            offset = read_uleb(&cursor, end);
            break;
        case BIND_OPCODE_ADD_ADDR_ULEB:
            offset += read_uleb(&cursor, end);
            break;
        case BIND_OPCODE_DO_BIND:
            count = 1;
            break;
        case BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB:
            count = 1;
            skip = read_uleb(&cursor, end);
            break;
        case BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED:
            count = 1;
            skip = (uint64_t)immediate * 8;
            break;
        case BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB:
            count = read_uleb(&cursor, end);
            skip = read_uleb(&cursor, end);
            break;
        case BIND_OPCODE_THREADED:
            darwin_set_error(error_message, "%s: threaded binds are unsupported", image->path);
            return ENOEXEC;
        default:
            darwin_set_error(error_message, "%s: bad bind opcode 0x%x", image->path, byte);
            return ENOEXEC;
        }
        for (uint64_t index = 0; index < count; ++index) {
            uint64_t location;
            if (name == nullptr || !segment_offset(image, segment, offset, &location)) {
                darwin_set_error(error_message, "%s: bind outside the image", image->path);
                return ENOEXEC;
            }

            if (kind == BIND_WEAK) {
                uintptr_t target;
                if (!strong_definition && resolve_flat(image, name, &target)) {
                    *(uint64_t *)(image->base + location) = target + (uint64_t)addend;
                }
            } else {
                bind_target target = {};
                resolve_bind(image, ordinal, name, weak_import, &target);
                bind_slot(image, (uint64_t *)(image->base + location), &target, addend, nullptr);
            }
            offset += 8 + skip;
        }
    }
    return 0;
}

static int run_binds(darwin_image *image, char **error_message) {
    const struct dyld_info_command *info = image->dyld_info;
    int error = run_bind_opcodes(image, info->bind_off, info->bind_size, BIND_REGULAR, error_message);
    if (error == 0) {
        error = run_bind_opcodes(image, info->lazy_bind_off, info->lazy_bind_size, BIND_LAZY, error_message);
    }
    if (error == 0) {
        error = run_bind_opcodes(image, info->weak_bind_off, info->weak_bind_size, BIND_WEAK, error_message);
    }
    return error;
}

static bool apply_fixups(darwin_image *image, char **error_message) {
    if (image->chained_fixups != nullptr) {
        return apply_chained_fixups(image, error_message);
    }
    if (image->dyld_info != nullptr) {
        return run_rebase_opcodes(image, error_message) && run_binds(image, error_message) == 0;
    }
    return true;
}

static void prepare_runtime_sections(darwin_image *image) {
    for (uint32_t index = 0; index < image->section_count; ++index) {
        const struct section_64 *section = &image->sections[index];
        uint64_t offset = section->addr - image->vm_base;
        if ((section->flags & SECTION_TYPE) == S_THREAD_LOCAL_VARIABLES) {
            for (uint64_t entry = 0; entry + 24 <= section->size; entry += 24) {
                uint64_t *descriptor = (uint64_t *)(image->base + offset + entry);
                descriptor[0] = (uint64_t)(uintptr_t)darwin_tlv_get_addr;
                descriptor[1] = image->tlv_key;
            }
        } else if (strncmp(section->sectname, "__objc_imageinfo", 16) == 0 && section->size >= 8) {
            // Clear OptimizedByDyld and DyldCategoriesOptimized; libobjc would otherwise index shared cache tables.
            uint32_t *flags = (uint32_t *)(image->base + offset + 4);
            *flags &= ~(uint32_t)((1U << 3) | (1U << 0));
        } else if (!image->has_objc && strncmp(section->sectname, "__objc_selrefs", 16) == 0) {
            // libobjc does not see an image that defines nothing for it, so its selectors are uniqued here.
            for (uint64_t entry = 0; entry + 8 <= section->size; entry += 8) {
                uint64_t *reference = (uint64_t *)(image->base + offset + entry);
                uint64_t name = *reference & 0x00FFFFFFFFFFFFFF;
                if (name >= image->base && name < image->base + image->size) {
                    *reference = (uint64_t)(uintptr_t)sel_registerName((const char *)(name));
                }
            }
        }
    }
}

static void (*objc_map_images)(unsigned, const char *const[], const struct mach_header *const[]);
static void (*objc_load_image)(const char *, const struct mach_header *);

static bool objc_callbacks(void) {
    objc_map_images = (typeof(objc_map_images))dlsym(RTLD_DEFAULT, "_objc_map_images");
    objc_load_image = (typeof(objc_load_image))dlsym(RTLD_DEFAULT, "_objc_load_image");
    return objc_map_images != nullptr && objc_load_image != nullptr;
}

typedef void (*image_callback)(const struct mach_header *, intptr_t);
static image_callback *added, *removed;
static size_t added_count, removed_count;

static void notify(image_callback callback, darwin_image *image) {
    callback((const struct mach_header *)image->base, (intptr_t)image->base - (intptr_t)image->vm_base);
}

static void shim__dyld_register_func_for_add_image(image_callback callback) {
    darwin_loader_lock();
    added = realloc(added, (added_count + 1) * sizeof(*added));
    added[added_count++] = callback;
    size_t count = published;
    for (size_t i = 0; i < count; ++i) {
        notify(callback, images.items[i]);
    }
    darwin_loader_unlock();
}
DARWIN_SHIM(_dyld_register_func_for_add_image)

static void shim__dyld_register_func_for_remove_image(image_callback callback) {
    darwin_loader_lock();
    removed = realloc(removed, (removed_count + 1) * sizeof(*removed));
    removed[removed_count++] = callback;
    darwin_loader_unlock();
}
DARWIN_SHIM(_dyld_register_func_for_remove_image)

typedef void (*bulk_callback)(unsigned, const struct mach_header **, const char **);
static bulk_callback *bulk_callbacks;
static size_t bulk_count;

static void notify_bulk(bulk_callback callback, size_t first, size_t end) {
    if (first == end) return;
    const struct mach_header *headers[end - first];
    const char *paths[end - first];
    for (size_t i = first; i < end; ++i) {
        headers[i - first] = (const struct mach_header *)images.items[i]->base;
        paths[i - first] = images.items[i]->path;
    }
    callback((unsigned)(end - first), headers, paths);
}

static void shim__dyld_register_for_bulk_image_loads(bulk_callback callback) {
    darwin_loader_lock();
    bulk_callbacks = realloc(bulk_callbacks, (bulk_count + 1) * sizeof(*bulk_callbacks));
    bulk_callbacks[bulk_count++] = callback;
    notify_bulk(callback, 0, published);
    darwin_loader_unlock();
}
DARWIN_SHIM(_dyld_register_for_bulk_image_loads)

// Finish all fallible fixups before exposing any image to libobjc. A failed dlopen
// must still be able to discard the entire group of images.
static bool link_image(darwin_image *image, darwin_image **order, size_t *count, char **error_message) {
    if (image->linked || image->visiting) return true;
    image->visiting = true;
    for (uint32_t i = 0; i < image->dep_count; ++i) {
        darwin_dep *dep = &image->deps[i];
        if (dep->kind == DARWIN_DEP_IMAGE && !link_image(dep->image, order, count, error_message)) return false;
    }
    if (!apply_fixups(image, error_message)) return false;
    prepare_runtime_sections(image);
    order[(*count)++] = image;
    image->linked = true;
    image->visiting = false;
    return true;
}

static int link_images(size_t first, char **error_message) {
    size_t end = images.count;
    darwin_image *order[end - first];
    size_t linked = 0;
    for (size_t i = first; i < end; ++i) {
        if (!link_image(images.items[i], order, &linked, error_message)) return ENOEXEC;
    }
    const char *paths[linked];
    const struct mach_header *headers[linked];
    unsigned mapped = 0, count = 0;
    for (size_t i = 0; i < linked; ++i) {
        darwin_image *image = order[i];
        // A missing class may derive from a real class in any of its dependencies.
        if (image->class_fixups && mapped < count) {
            objc_map_images(count - mapped, paths + mapped, headers + mapped);
            mapped = count;
        }
        while (image->class_fixups) {
            class_fixup *fixup = image->class_fixups;
            image->class_fixups = fixup->next;
            uint64_t value = darwin_missing_symbol(fixup->library, fixup->name, image->minimum_version) + fixup->addend;
            if (fixup->authenticated) {
                value = sign_fixup(value, (const void *)fixup->slot, (uintptr_t)fixup->slot);
            }
            *fixup->slot = value;
            free(fixup);
        }
        if (image->has_objc) {
            paths[count] = image->host_path;
            headers[count++] = (const struct mach_header *)image->base;
        }
    }
    pthread_mutex_lock(&darwin_locks.images);
    published = end;
    pthread_mutex_unlock(&darwin_locks.images);
    darwin_xpc_images_added(images.items + first, end - first);
    darwin_dyld_added(images.items + first, end - first, first == 0);

    if (mapped < count) {
        objc_map_images(count - mapped, paths + mapped, headers + mapped);
    }
    for (unsigned i = 0; i < count; ++i) {
        objc_load_image(paths[i], headers[i]);
    }
    size_t bulk_end = bulk_count;
    for (size_t i = 0; i < bulk_end; ++i) {
        notify_bulk(bulk_callbacks[i], first, end);
    }
    for (size_t i = first; i < end; ++i) {
        for (size_t j = 0; j < added_count; ++j) {
            notify(added[j], images.items[i]);
        }
    }
    return 0;
}

static void initialize_bottom_up(darwin_image *image, image_list *upward) {
    if (image->initialized) {
        return;
    }
    image->initialized = true;
    for (uint32_t index = 0; index < image->dep_count; ++index) {
        darwin_dep *dep = &image->deps[index];
        if (dep->kind != DARWIN_DEP_IMAGE) {
            continue;
        }
        if (dep->upward) {
            image_list_add(upward, dep->image);
        } else {
            initialize_bottom_up(dep->image, upward);
        }
    }

    typedef void (*initializer)(int, char **, char **, char **, const void *);
    for (uint32_t i = 0; i < image->section_count; ++i) {
        const struct section_64 *section = &image->sections[i];
        uintptr_t address = image->base + (section->addr - image->vm_base);
        unsigned type = section->flags & SECTION_TYPE;
        if (type != S_MOD_INIT_FUNC_POINTERS && type != S_INIT_FUNC_OFFSETS) {
            continue;
        }
        size_t width = type == S_INIT_FUNC_OFFSETS ? sizeof(uint32_t) : sizeof(uintptr_t);
        for (size_t offset = 0; offset + width <= section->size; offset += width) {
            initializer fn = type == S_INIT_FUNC_OFFSETS
                                 ? (initializer)(image->base + *(const uint32_t *)(address + offset))
                                 : *(initializer *)(address + offset);
            fn(*program_vars.argc, *program_vars.argv, *program_vars.envp, apple, &program_vars);
        }
    }
}

static void initialize(darwin_image *image) {
    image_list upward = {0};
    initialize_bottom_up(image, &upward);
    // Upward links found along the way may add more.
    for (size_t index = 0; index < upward.count; ++index) {
        initialize_bottom_up(upward.items[index], &upward);
    }
    free(upward.items);
}

static darwin_image *darwin_load_library(library_file *file, load_chain *chain, int mode, char **error_message) {
    if (mode & RTLD_NOLOAD) {
        return loaded_file(file);
    }
    size_t first = images.count;
    darwin_image *image;
    if (open_library_file(file, &image, error_message) != 0) {
        return nullptr;
    }
    if (images.count == first) {
        return image;
    }
    image->local = (mode & RTLD_LOCAL) != 0;
    if (load_dependencies(image, chain, error_message) != 0 || link_images(first, error_message) != 0) {
        while (images.count > first) {
            image_discard_record(images.items[--images.count]);
        }
        return nullptr;
    }
    return image;
}

// Resolve @loader_path and @rpath exactly as dlopen does, but do not map
// the candidate, publish images, or run initializers during a preflight.
static bool shim_dlopen_preflight(const char *path) {
    darwin_image *caller = darwin_image_containing((uintptr_t)__builtin_return_address(0));
    darwin_loader_lock();
    load_chain main __attribute__((cleanup(release_load_chain))) = {.image = darwin_main_image};
    load_chain chain __attribute__((cleanup(release_load_chain))) = caller_chain(caller, &main);
    library_file file __attribute__((cleanup(release_library_file))) = {};
    library_location location = find_library(&chain, path, &file);
    bool present = location == LIBRARY_HOST || (location == LIBRARY_FILE &&
                   (loaded_file(&file) || file.candidate || image_open(&file) == 0));
    darwin_loader_unlock();
    return present;
}
DARWIN_SHIM(dlopen_preflight)

void *darwin_open_library(const char *path, darwin_image *caller, int mode, char **error_message) {
    darwin_loader_lock();
    darwin_image *image = image_loaded(path, published);
    if (!image) {
        load_chain main __attribute__((cleanup(release_load_chain))) = {.image = darwin_main_image};
        load_chain chain __attribute__((cleanup(release_load_chain))) = caller_chain(caller, &main);
        library_file file __attribute__((cleanup(release_library_file))) = {};
        library_location location = find_library(&chain, path, &file);
        // Host frameworks hand guests the host paths of mounted images in bundle URLs.
        if (location == LIBRARY_NONE && path[0] == '/' &&
            darwin_guest_path_from_host(&darwin_runtime, path, file.path)) {
            location = locate_library(&file);
        }
        if (location == LIBRARY_HOST) {
            darwin_host_library *host;
            bool internal = is_host_name(path);
            if (mode & RTLD_NOLOAD) {
                char canonical[DARWIN_PATH_MAX];
                host_library_path(file.path, canonical, sizeof(canonical));
                pthread_mutex_lock(&darwin_locks.host_library);
                host = host_library_named_locked(canonical);
                pthread_mutex_unlock(&darwin_locks.host_library);
                if (host && !internal && !host->mappings) {
                    host = nullptr;
                }
            } else {
                darwin_loader_unlock();
                host = darwin_host_library_open(file.path);
                darwin_loader_lock();
            }
            if (host && !internal) {
                ++host->opens;
                map_host(host, (mode & RTLD_LOCAL) != 0);
            }
            darwin_loader_unlock();
            return host && internal ? &host->private_handle : (void *)host;
        }
        if (location == LIBRARY_FILE) {
            image = darwin_load_library(&file, &chain, mode, error_message);
        } else {
            darwin_set_error(error_message, "%s: image not found", path);
        }
    }
    if (image) {
        ++image->opens;
        if (!(mode & RTLD_LOCAL)) {
            image->local = false;
        }
        image->pinned |= (mode & RTLD_NODELETE) != 0;
        initialize(image);
    }
    darwin_loader_unlock();
    return image;
}

static void mark_dependencies(darwin_image *image) {
    if (image->reachable) {
        return;
    }
    image->reachable = true;
    for (uint32_t i = 0; i < image->dep_count; ++i) {
        if (image->deps[i].kind == DARWIN_DEP_IMAGE) {
            mark_dependencies(image->deps[i].image);
        }
    }
}

extern void __cxa_finalize(void *dso);

int darwin_close_library(void *handle) {
    darwin_host_library *host = darwin_host_library_for_handle(handle);
    if (host && handle == &host->private_handle) {
        return 0;
    }
    darwin_loader_lock();
    if (host) {
        int result = host->opens ? 0 : -1;
        if (host->opens) {
            --host->opens;
            unmap_host(host);
        }
        darwin_loader_unlock();
        return result;
    }
    darwin_image *image = nullptr;
    for (size_t i = 0; i < published; ++i) {
        if (images.items[i] == handle) {
            image = handle;
        }
    }
    if (image == nullptr || image->opens == 0) {
        darwin_loader_unlock();
        return -1;
    }
    --image->opens;
    if (image->opens == 0 && !image->pinned && !image->has_objc) {
        for (size_t i = 0; i < published; ++i) {
            images.items[i]->reachable = false;
        }
        for (size_t i = 0; i < published; ++i) {
            darwin_image *item = images.items[i];
            if (item->opens || item->pinned || item->has_objc) {
                mark_dependencies(item);
            }
        }
        image_list unloaded = {};
        pthread_mutex_lock(&darwin_locks.images);
        size_t kept = 0;
        for (size_t i = 0; i < images.count; ++i) {
            darwin_image *item = images.items[i];
            if (item->reachable) {
                images.items[kept++] = item;
            } else {
                image_list_add(&unloaded, item);
            }
        }
        published = images.count = kept;
        pthread_mutex_unlock(&darwin_locks.images);
        darwin_dyld_removed(unloaded.items, unloaded.count);
        for (size_t i = 0; i < unloaded.count; ++i) {
            darwin_image *item = unloaded.items[i];
            __cxa_finalize((void *)item->base);
            for (size_t j = 0; j < removed_count; ++j) {
                notify(removed[j], item);
            }
            image_discard_record(item);
        }
        free(unloaded.items);
    }
    darwin_loader_unlock();
    return 0;
}

static objc_hook_getImageName previous_image_name_hook;

static BOOL image_name_hook(Class cls, const char **name) {
    darwin_image *image = darwin_image_containing((uintptr_t)cls);
    if (image != nullptr) {
        *name = image->host_path;
        return YES;
    }
    return previous_image_name_hook != nullptr && previous_image_name_hook(cls, name);
}

static const char *guest_class_getImageName(Class cls) {
    darwin_image *image = darwin_image_containing((uintptr_t)cls);
    return image == nullptr ? class_getImageName(cls) : image->path;
}
DARWIN_OVERRIDE(DARWIN_LIBOBJC, "_class_getImageName", .address = guest_class_getImageName)

static const char **guest_objc_copyClassNamesForImage(const char *path, unsigned int *count) {
    darwin_loader_lock();
    darwin_image *image = image_loaded(path, published);
    const char **names = objc_copyClassNamesForImage(image != nullptr ? image->host_path : path, count);
    darwin_loader_unlock();
    return names;
}
DARWIN_OVERRIDE(DARWIN_LIBOBJC, "_objc_copyClassNamesForImage", .address = guest_objc_copyClassNamesForImage)

static int audit_compare(const void *left, const void *right) {
    const audit_import *a = left, *b = right;
    int order = strcmp(a->importer, b->importer);
    order = order ?: strcmp(a->library, b->library);
    order = order ?: strcmp(a->name, b->name);
    return order ?: (int)a->weak - (int)b->weak;
}

// Loads `path` and its dependencies as dlopen from the main executable would, without binding or initializing them.
static bool audit_load(const char *path) {
    load_chain chain __attribute__((cleanup(release_load_chain))) = {.image = darwin_main_image};
    library_file file __attribute__((cleanup(release_library_file))) = {};
    char *message = nullptr;
    int error = ENOENT;
    switch (find_library(&chain, path, &file)) {
    case LIBRARY_FILE: {
        darwin_image *image;
        error = open_library_file(&file, &image, &message);
        if (error == 0) {
            error = load_dependencies(image, &chain, &message);
        }
        break;
    }
    case LIBRARY_HOST:
        dprintf(STDOUT_FILENO, "host\t%s\n", path);
        return true;
    case LIBRARY_NONE:
        darwin_set_error(&message, "%s: image not found", path);
        break;
    }
    if (error != 0) {
        darwin_log("dyld: %s\n", message != nullptr ? message : strerror(error));
        free(message);
        return false;
    }
    return true;
}

// Reports every import of the program's images (and any extra images `paths` loads, as by dlopen from the program)
// that does not resolve, without running image code. Each line on standard output is one tab-separated record:
//
//   image       path
//   host        path                                       (an extra path that names a host image)
//   dependency  importer  install-name  weak|strong        (no image provides the library)
//   symbol      reason    importer      library  name  weak|strong  host-image
//
// The reason of a symbol is `library` when no image provides its library and `absent` when the library does not export
// it. host-image is a loaded host image that defines a symbol of that name elsewhere, or empty. The status is 126 when
// an image fails to load, 1 when a strong import does not resolve, and 0 otherwise.
int darwin_loader_audit(int count, char **paths) {
    if (darwin_symbols_init() != 0) {
        darwin_log("dyld: cannot initialize loader\n");
        return 126;
    }
    const char *path = darwin_guest.path;
    library_file file __attribute__((cleanup(release_library_file))) = {};
    strlcpy(file.path, path, sizeof(file.path));
    if (!darwin_namespace_resolve(&darwin_runtime, path, true, &file.node)) {
        darwin_log("dyld: %s: %s\n", path, strerror(errno));
        return 126;
    }
    char *message = nullptr;
    int error = image_map(&file, &darwin_main_image, &message);
    darwin_node_release(&file.node);
    if (error == 0) {
        const char *library = getenv("DYLD_LIBRARY_PATH");
        const char *framework = getenv("DYLD_FRAMEWORK_PATH");
        library_path = library != nullptr ? strdup(library) : nullptr;
        framework_path = framework != nullptr ? strdup(framework) : nullptr;
        error = load_dependencies(darwin_main_image, nullptr, &message);
    }
    if (error != 0) {
        darwin_log("dyld: %s\n", message != nullptr ? message : strerror(error));
        free(message);
        return 126;
    }
    bool loaded = true;
    for (int index = 0; index < count; ++index) {
        loaded &= audit_load(paths[index]);
    }
    import_audit.active = true;
    bool unresolved = false;
    for (size_t index = 0; index < images.count; ++index) {
        darwin_image *image = images.items[index];
        dprintf(STDOUT_FILENO, "image\t%s\n", image->path);
        for (uint32_t dep = 0; dep < image->dep_count; ++dep) {
            if (image->deps[dep].kind == DARWIN_DEP_MISSING) {
                bool weak = image->deps[dep].weak;
                dprintf(STDOUT_FILENO, "dependency\t%s\t%s\t%s\n", image->path, image->deps[dep].name,
                        weak ? "weak" : "strong");
                unresolved |= !weak;
            }
        }
        char *fixup_error = nullptr;
        if (!apply_fixups(image, &fixup_error)) {
            darwin_log("dyld: %s\n", fixup_error);
            free(fixup_error);
            loaded = false;
        }
    }
    qsort(import_audit.imports, import_audit.count, sizeof(*import_audit.imports), audit_compare);
    for (size_t index = 0; index < import_audit.count; ++index) {
        const audit_import *import = &import_audit.imports[index];
        if (index > 0 && audit_compare(import, &import_audit.imports[index - 1]) == 0) {
            continue;
        }
        const char *host = host_definition(import->name);
        dprintf(STDOUT_FILENO, "symbol\t%s\t%s\t%s\t%s\t%s\t%s\n", import->reason, import->importer, import->library,
                import->name, import->weak ? "weak" : "strong", host != nullptr ? host : "");
        unresolved |= !import->weak;
    }
    return !loaded ? 126 : unresolved ? 1 : 0;
}

int darwin_loader_run(int argc, char **argv, char **envp) {
    if (!objc_callbacks()) {
        darwin_log("dyld: libobjc lacks _objc_map_images or _objc_load_image\n");
        return 126;
    }
    if (darwin_symbols_init() != 0 || darwin_signal_init() != 0) {
        darwin_log("dyld: cannot initialize loader\n");
        return 126;
    }
    typedef int (*add_finder)(int (*)(uintptr_t, unwind_sections *));
    add_finder add = (add_finder)dlsym(RTLD_DEFAULT, "__unw_add_find_dynamic_unwind_sections");
    if (add != nullptr) {
        (void)add(unwind_find);
    }
    objc_setHook_getImageName(image_name_hook, &previous_image_name_hook);
    const char *path = darwin_guest.path;
    library_file file __attribute__((cleanup(release_library_file))) = {};
    strlcpy(file.path, path, sizeof(file.path));
    if (!darwin_namespace_resolve(&darwin_runtime, path, true, &file.node)) {
        darwin_log("dyld: %s: %s\n", path, strerror(errno));
        return 126;
    }
    char *message = nullptr;
    int error = image_map(&file, &darwin_main_image, &message);
    darwin_node_release(&file.node);
    if (error == 0) {
        darwin_main_image->pinned = true;
        program_vars = (typeof(program_vars)){
            .mh = (const struct mach_header *)darwin_main_image->base,
            .argc = _NSGetArgc(),
            .argv = _NSGetArgv(),
            .envp = _NSGetEnviron(),
            .progname = _NSGetProgname(),
        };
        apple = envp;
        while (*apple++) {
        }
        const char *library = darwin_cred_current()->sugid ? nullptr : getenv("DYLD_LIBRARY_PATH");
        const char *framework = darwin_cred_current()->sugid ? nullptr : getenv("DYLD_FRAMEWORK_PATH");
        library_path = library != nullptr ? strdup(library) : nullptr;
        framework_path = framework != nullptr ? strdup(framework) : nullptr;
        error = load_dependencies(darwin_main_image, nullptr, &message);
    }
    if (error == 0) {
        error = link_images(0, &message);
    }
    if (error != 0) {
        darwin_log("dyld: %s\n", message != nullptr ? message : strerror(error));
        free(message);
        return 126;
    }
    initialize(darwin_main_image);
    darwin_dyld_main();
    int (*entry)(int, char **, char **, char **) = (void *)(darwin_main_image->base + darwin_main_image->entry_offset);
    return entry(argc, argv, envp, apple);
}
