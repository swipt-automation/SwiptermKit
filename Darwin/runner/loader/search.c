#include "runner/loader/search.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/resolve.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/host.h"
#include "runner/loader/macho.h"
#include "runner/runtime.h"
#include "shared/allocation.h"
#include "shared/volume.h"

#include <TargetConditionals.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Colon-separated directories.
static const char *library_path, *framework_path, *fallback_library_path, *fallback_framework_path;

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
            while (out > path && *--out != '/') {}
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

void darwin_load_chain_release(darwin_load_chain *link) {
    runtime_free(link->loader_directory);
}

// The directory that @loader_path stands for: the one of the image itself, even when it was opened through a symbolic
// link.
static const char *loader_directory(darwin_load_chain *link) {
    if (link->loader_directory == nullptr) {
        const char *path = link->image->real_path;
        const char *slash = strrchr(path, '/');
        link->loader_directory = runtime_strndup(path, slash != nullptr ? (size_t)(slash - path) : 0);
    }
    return link->loader_directory;
}

static bool expand_path(darwin_load_chain *link, const char *name, char *out, size_t size) {
    const char *directory = "";
    size_t length = 0;
    if (strncmp(name, "@executable_path", 16) == 0) {
        name += 16;
        directory = darwin_main_image->path;
        const char *slash = strrchr(directory, '/');
        length = slash != nullptr ? (size_t)(slash - directory) : 0;
    } else if (strncmp(name, "@loader_path", 12) == 0) {
        name += 12;
        directory = loader_directory(link);
        length = strlen(directory);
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

// MARK: - Library files

void darwin_library_file_release(darwin_library_file *file) {
    if (file->candidate != nullptr) {
        darwin_image_discard(file->candidate);
        shim_close(file->fd);
        file->candidate = nullptr;
    }
    darwin_node_release(&file->node);
}

darwin_image *darwin_library_loaded(const darwin_library_file *file) {
    const darwin_mount *mount = file->node.mount;
    dev_t dev = mount != nullptr && mount->ops->host_files ? mount->device : file->node.host.st_dev;
    ino_t ino = file->node.host.st_ino;
    for (size_t i = 0; i < darwin_images.count; ++i) {
        darwin_image *existing = darwin_images.items[i];
        if (existing->dev == dev && existing->ino == ino) {
            return existing;
        }
    }
    return nullptr;
}

int darwin_library_read(darwin_library_file *file) {
    file->fd = darwin_node_open(&file->node, O_RDONLY | O_CLOEXEC);
    if (file->fd < 0) {
        return errno;
    }
    file->candidate = runtime_calloc(1, sizeof(darwin_image));
    return darwin_image_read(file->candidate, file->fd);
}

// MARK: - Locations

darwin_library_location darwin_library_locate(darwin_library_file *file) {
    if (darwin_namespace_resolve(&darwin_runtime, file->path, true, &file->node) && file->node.exists &&
        S_ISREG(file->node.host.st_mode)) {
        return DARWIN_LIBRARY_FILE;
    }
    return darwin_host_library_exists(file->path) ? DARWIN_LIBRARY_HOST : DARWIN_LIBRARY_NONE;
}

static darwin_library_location rpath_search(darwin_load_chain *link, const char *rest, darwin_library_file *file) {
    darwin_image *owner = link->image;
    for (uint32_t index = 0; index < owner->rpath_count; ++index) {
        char base[DARWIN_PATH_MAX];
        if (expand_path(link, owner->rpaths[index], base, sizeof(base)) &&
            snprintf(file->path, sizeof(file->path), "%s/%s", base, rest) < (int)sizeof(file->path)) {
            normalize_path(file->path);
            darwin_library_location location = darwin_library_locate(file);
            if (location != DARWIN_LIBRARY_NONE) {
                return location;
            }
        }
    }
    return DARWIN_LIBRARY_NONE;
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

// Moves on to the file that the next directory of a list has for `leaf`.
static bool next_path(const char **directories, const char *leaf, darwin_library_file *file) {
    while (*directories != nullptr && **directories != '\0') {
        const char *directory = *directories;
        size_t length = strcspn(directory, ":");
        *directories += length + (directory[length] == ':');
        if (*directory == '/' && length < sizeof(file->path) &&
            snprintf(file->path, sizeof(file->path), "%.*s/%s", (int)length, directory, leaf) <
                (int)sizeof(file->path)) {
            normalize_path(file->path);
            return true;
        }
    }
    return false;
}

// Host frameworks in the dyld shared cache bind directly to the host's own public frameworks and /usr/lib libraries, so
// loading a second guest copy from the directories of dyld's variables would split types across two instances.
static bool shadows_host_library(const struct mach_header_64 *header) {
#if TARGET_OS_IOS
    const char *name = darwin_install_name(header);
    return name != nullptr &&
           (strncmp(name, "/System/Library/Frameworks/", 27) == 0 || strncmp(name, "/usr/lib/", 9) == 0) &&
           darwin_host_library_exists(name);
#else
    (void)header;
    return false;
#endif
}

static bool library_candidate(darwin_library_file *file) {
    if (darwin_library_locate(file) != DARWIN_LIBRARY_FILE) {
        return false;
    }
    const darwin_image *image = darwin_library_loaded(file);
    if (image == nullptr && darwin_library_read(file) == 0) {
        image = file->candidate;
    }
    if (image != nullptr && image->macos && image->header->filetype == MH_DYLIB &&
        !shadows_host_library(image->header)) {
        return true;
    }
    darwin_library_file_release(file);
    return false;
}

// MARK: - Versioned libraries

// A library that DYLD_VERSIONED_FRAMEWORK_PATH or DYLD_VERSIONED_LIBRARY_PATH offers for the case that the system has
// none with its install name or an older one.
typedef struct {
    // A copy of the header and the load commands.
    struct mach_header_64 *header;
    char *path;
} versioned_library;

static versioned_library *versioned;
static size_t versioned_count;

static versioned_library *versioned_named(const char *name) {
    for (size_t index = 0; index < versioned_count; ++index) {
        if (versioned[index].header != nullptr && strcmp(darwin_install_name(versioned[index].header), name) == 0) {
            return &versioned[index];
        }
    }
    return nullptr;
}

static void add_versioned(darwin_library_file *file) {
    if (darwin_library_locate(file) != DARWIN_LIBRARY_FILE || darwin_library_read(file) != 0 ||
        !file->candidate->macos) {
        return;
    }
    const struct mach_header_64 *header = file->candidate->header;
    const char *name = darwin_install_name(header);
    if (name == nullptr) {
        return;
    }
    versioned_library *library = versioned_named(name);
    if (library == nullptr) {
        versioned = runtime_realloc(versioned, (versioned_count + 1) * sizeof(*versioned));
        library = &versioned[versioned_count++];
    } else if (darwin_library_version(header) > darwin_library_version(library->header)) {
        runtime_free(library->header);
        runtime_free(library->path);
    } else {
        return;
    }
    size_t size = sizeof(*header) + header->sizeofcmds;
    library->header = memcpy(runtime_malloc(size), header, size);
    library->path = runtime_strdup(file->path);
}

static void add_versioned_directory(const char *directory, bool frameworks) {
    DIR *entries = shim_opendir(directory);
    if (entries == nullptr) {
        return;
    }
    for (struct dirent *entry; (entry = shim_readdir(entries)) != nullptr;) {
        DARWIN_LIBRARY_FILE_SCOPED(file);
        const char *extension = strrchr(entry->d_name, '.');
        int length;
        if (!frameworks) {
            length = snprintf(file.path, sizeof(file.path), "%s/%s", directory, entry->d_name);
        } else if (extension != nullptr && strcmp(extension, ".framework") == 0) {
            length = snprintf(file.path, sizeof(file.path), "%s/%s/%.*s", directory, entry->d_name,
                              (int)(extension - entry->d_name), entry->d_name);
        } else {
            continue;
        }
        if (length < (int)sizeof(file.path)) {
            add_versioned(&file);
        }
    }
    darwin_closedir(entries);
}

// What a library of the host was built with has to come from the host as well.
static void withdraw_versioned(versioned_library *library) {
    struct mach_header_64 *header = library->header;
    if (!darwin_host_library_exists(darwin_install_name(header))) {
        return;
    }
    library->header = nullptr;
    for (darwin_commands commands = darwin_image_commands(header); darwin_next_command(&commands);) {
        const struct dylib_command *dylib = (const void *)commands.command;
        if (dylib->cmd == LC_LOAD_DYLIB || dylib->cmd == LC_LOAD_WEAK_DYLIB || dylib->cmd == LC_REEXPORT_DYLIB ||
            dylib->cmd == LC_LOAD_UPWARD_DYLIB) {
            versioned_library *dependency = versioned_named((const char *)dylib + dylib->dylib.name.offset);
            if (dependency != nullptr) {
                withdraw_versioned(dependency);
            }
        }
    }
    runtime_free(header);
    runtime_free(library->path);
}

static bool newer_than_system(const versioned_library *library) {
    const char *name = darwin_install_name(library->header);
    uint32_t version = darwin_library_version(library->header);
    DARWIN_LIBRARY_FILE_SCOPED(file);
    strlcpy(file.path, name, sizeof(file.path));
    switch (darwin_library_locate(&file)) {
    case DARWIN_LIBRARY_FILE:
        return darwin_library_read(&file) != 0 || version > darwin_library_version(file.candidate->header);
    case DARWIN_LIBRARY_HOST:
        return version > darwin_host_library_version(name);
    case DARWIN_LIBRARY_NONE:
        return true;
    }
}

// MARK: - Settings

// The value of a variable of dyld in the environment and then what the main executable adds to it.
static const char *search_path(const char *variable) {
    if (darwin_cred_current()->sugid) {
        return nullptr;
    }
    const char *value = getenv(variable);
    char *path = value != nullptr ? runtime_strdup(value) : nullptr;
    DARWIN_LOAD_CHAIN_SCOPED(chain) = {.image = darwin_main_image};
    size_t length = strlen(variable);
    for (darwin_commands commands = darwin_image_commands(darwin_main_image->header); darwin_next_command(&commands);) {
        const struct dylinker_command *command = (const void *)commands.command;
        if (command->cmd != LC_DYLD_ENVIRONMENT) {
            continue;
        }
        const char *setting = (const char *)command + command->name.offset;
        if (strncmp(setting, variable, length) != 0 || setting[length] != '=') {
            continue;
        }
        char *list = runtime_strdup(setting + length + 1);
        char *rest = list;
        for (char *directory; (directory = strsep(&rest, ":")) != nullptr;) {
            char expanded[DARWIN_PATH_MAX], *joined;
            if (expand_path(&chain, directory, expanded, sizeof(expanded)) &&
                runtime_asprintf(&joined, "%s:%s", path != nullptr ? path : "", expanded) >= 0) {
                runtime_free(path);
                path = joined;
            }
        }
        runtime_free(list);
    }
    return path;
}

void darwin_search_init(void) {
    library_path = search_path("DYLD_LIBRARY_PATH");
    framework_path = search_path("DYLD_FRAMEWORK_PATH");
    fallback_library_path = search_path("DYLD_FALLBACK_LIBRARY_PATH");
    fallback_framework_path = search_path("DYLD_FALLBACK_FRAMEWORK_PATH");
    DARWIN_LIBRARY_FILE_SCOPED(directory);
    for (const char *list = search_path("DYLD_VERSIONED_LIBRARY_PATH"); next_path(&list, "", &directory);) {
        add_versioned_directory(directory.path, false);
    }
    for (const char *list = search_path("DYLD_VERSIONED_FRAMEWORK_PATH"); next_path(&list, "", &directory);) {
        add_versioned_directory(directory.path, true);
    }
    for (size_t index = 0; index < versioned_count; ++index) {
        if (versioned[index].header != nullptr && shadows_host_library(versioned[index].header)) {
            withdraw_versioned(&versioned[index]);
        }
    }
}

const char *darwin_inserted_libraries(void) {
    return darwin_cred_current()->sugid ? nullptr : getenv("DYLD_INSERT_LIBRARIES");
}

// MARK: - Search

darwin_library_location darwin_library_find(darwin_load_chain *chain, const char *name, darwin_library_file *file) {
    char *path = file->path;
    size_t size = sizeof(file->path);
    if (is_libsystem(name)) {
        strlcpy(path, "/usr/lib/libSystem.B.dylib", size);
        return DARWIN_LIBRARY_HOST;
    }
    if (darwin_is_host_name(name)) {
        return strlcpy(path, name + 5, size) < size ? DARWIN_LIBRARY_HOST : DARWIN_LIBRARY_NONE;
    }
    const char *framework = framework_partial_path(name);
    const char *leaf = strrchr(name, '/');
    leaf = framework != nullptr ? framework : leaf != nullptr ? leaf + 1 : name;
    for (const char *directories = framework != nullptr ? framework_path : library_path;
         next_path(&directories, leaf, file);) {
        if (library_candidate(file)) {
            return DARWIN_LIBRARY_FILE;
        }
    }
    const versioned_library *candidate = versioned_named(name);
    if (candidate != nullptr && newer_than_system(candidate)) {
        strlcpy(path, candidate->path, size);
        if (library_candidate(file)) {
            return DARWIN_LIBRARY_FILE;
        }
    }
    darwin_library_location location = DARWIN_LIBRARY_NONE;
    if (strncmp(name, "@rpath/", 7) == 0) {
        for (darwin_load_chain *link = chain; link != nullptr && location == DARWIN_LIBRARY_NONE;
             link = link->previous) {
            location = rpath_search(link, name + 7, file);
        }
    } else if (expand_path(chain, name, path, size)) {
        location = darwin_library_locate(file);
    }
    const char *fallback = framework != nullptr ? fallback_framework_path : fallback_library_path;
    // The standard directories of dyld are only for binaries built with an SDK older than macOS 14.
    if (fallback == nullptr && chain->image->sdk_version < 0x000E0000) {
        fallback = framework != nullptr ? "/Library/Frameworks:/System/Library/Frameworks" : "/usr/local/lib:/usr/lib";
    }
    while (location == DARWIN_LIBRARY_NONE && next_path(&fallback, leaf, file)) {
        if (strcmp(path, name) != 0) {
            location = darwin_library_locate(file);
        }
    }
    return location;
}
