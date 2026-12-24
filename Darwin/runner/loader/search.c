#include "runner/loader/search.h"

#include "runner/filesystem/resolve.h"
#include "runner/loader/host.h"
#include "runner/loader/macho.h"
#include "runner/runtime.h"

#include <TargetConditionals.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *library_path, *framework_path;

static const char *search_path(const char *variable) {
    const char *value = darwin_cred_current()->sugid ? nullptr : getenv(variable);
    return value != nullptr ? strdup(value) : nullptr;
}

void darwin_search_init(void) {
    library_path = search_path("DYLD_LIBRARY_PATH");
    framework_path = search_path("DYLD_FRAMEWORK_PATH");
}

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
    free(link->loader_directory);
}

// The directory that @loader_path stands for: the one of the image itself, even when it was opened through a symbolic
// link.
static const char *loader_directory(darwin_load_chain *link) {
    if (link->loader_directory == nullptr) {
        char host[PATH_MAX], guest[DARWIN_PATH_MAX];
        const char *path = realpath(link->image->host_path, host) != nullptr &&
                                   darwin_guest_path_from_host(&darwin_runtime, host, guest)
                               ? guest
                               : link->image->path;
        const char *slash = strrchr(path, '/');
        link->loader_directory = strndup(path, slash != nullptr ? (size_t)(slash - path) : 0);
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
        close(file->fd);
        file->candidate = nullptr;
    }
    darwin_node_release(&file->node);
}

darwin_image *darwin_library_loaded(const darwin_library_file *file) {
    const struct stat *st = &file->node.host;
    for (size_t i = 0; i < darwin_images.count; ++i) {
        darwin_image *existing = darwin_images.items[i];
        if (existing->dev == st->st_dev && existing->ino == st->st_ino) {
            return existing;
        }
    }
    return nullptr;
}

int darwin_library_read(darwin_library_file *file) {
    file->fd = darwin_node_open_host(&file->node, O_RDONLY | O_CLOEXEC);
    if (file->fd < 0) {
        return errno;
    }
    file->candidate = calloc(1, sizeof(darwin_image));
    return darwin_image_read(file->candidate, file->fd);
}

// MARK: - Search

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

// dyld's standard fallback directories, which it searches for the libraries of binaries built with an SDK older than
// macOS 14.
static darwin_library_location fallback_search(const char *name, darwin_library_file *file) {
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
        darwin_library_location location = darwin_library_locate(file);
        if (location != DARWIN_LIBRARY_NONE) {
            return location;
        }
    }
    return DARWIN_LIBRARY_NONE;
}

// Host frameworks in the dyld shared cache bind directly to the host's own public frameworks and /usr/lib libraries, so
// loading a second guest copy from DYLD_FRAMEWORK_PATH or DYLD_LIBRARY_PATH would split types across two instances.
static bool shadows_host_library(const darwin_image *image) {
#if TARGET_OS_IOS
    const char *name = darwin_install_name(image->header);
    return name != nullptr &&
           (strncmp(name, "/System/Library/Frameworks/", 27) == 0 || strncmp(name, "/usr/lib/", 9) == 0) &&
           darwin_host_library_exists(name);
#else
    (void)image;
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
    if (image != nullptr && image->macos && image->header->filetype == MH_DYLIB && !shadows_host_library(image)) {
        return true;
    }
    darwin_library_file_release(file);
    return false;
}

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
    darwin_library_location location = DARWIN_LIBRARY_NONE;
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
                    return DARWIN_LIBRARY_FILE;
                }
            }
            directory += length;
            if (*directory) {
                ++directory;
            }
        }
    }
    if (strncmp(name, "@rpath/", 7) == 0) {
        for (darwin_load_chain *link = chain; link != nullptr && location == DARWIN_LIBRARY_NONE;
             link = link->previous) {
            location = rpath_search(link, name + 7, file);
        }
    } else if (expand_path(chain, name, path, size)) {
        location = darwin_library_locate(file);
    }
    if (location == DARWIN_LIBRARY_NONE && chain->image->sdk_version < 0x000E0000) {
        location = fallback_search(name, file);
    }
    return location;
}
