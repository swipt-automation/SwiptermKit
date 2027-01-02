#include "runner/loader/load.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/resolve.h"
#include "runner/loader/host.h"
#include "runner/loader/macho.h"
#include "runner/runtime.h"
#include "shared/allocation.h"
#include "shared/log.h"
#include "shared/volume.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int image_map(darwin_library_file *file, darwin_image **out, char **error_message) {
    char *cause = nullptr;
    int error = file->candidate != nullptr ? 0 : darwin_library_read(file);
    darwin_image *image = file->candidate;
    char host[PATH_MAX];
    if (error == 0 && !darwin_node_translate(&file->node, "", host)) {
        error = errno;
    }
    if (error == 0) {
        image->path = runtime_strdup(file->path);
        image->host_path = runtime_strdup(host);
        image->real_path = runtime_strdup(file->node.guest);
        image->system = file->node.mount->options.system;
        if (!darwin_image_parse(image, error_message)) {
            return ENOEXEC;
        }
        error = darwin_image_map(image, file->fd, &cause);
    }
    if (error == 0 && image->tlv_size != 0) {
        error = pthread_key_create(&image->tlv_key, runtime_free);
    }
    if (error != 0) {
        darwin_set_error(error_message, "%s: %s", file->path, cause != nullptr ? cause : strerror(error));
        process_free(cause);
        return error;
    }
    shim_close(file->fd);
    file->candidate = nullptr;
    image->load_order = darwin_next_load_order();
    pthread_mutex_lock(&darwin_locks.images);
    darwin_image_list_add(&darwin_images, image);
    pthread_mutex_unlock(&darwin_locks.images);
    *out = image;
    return 0;
}

int darwin_library_open_file(darwin_library_file *file, darwin_image **out, char **error_message) {
    darwin_image *loaded = darwin_image_named(file->path, darwin_images.count);
    if (!loaded) {
        loaded = darwin_library_loaded(file);
    }
    if (loaded) {
        *out = loaded;
        return 0;
    }
    return image_map(file, out, error_message);
}

static int resolve_dependency(darwin_dep *dep, darwin_load_chain *chain, char **error_message) {
    darwin_image *loaded = darwin_image_named(dep->name, darwin_images.count);
    if (loaded != nullptr) {
        dep->image = loaded;
        dep->kind = DARWIN_DEP_IMAGE;
        return 0;
    }
    DARWIN_LIBRARY_FILE_SCOPED(file);
    switch (darwin_library_find(chain, dep->name, &file)) {
    case DARWIN_LIBRARY_FILE: {
        int error = darwin_library_open_file(&file, &dep->image, error_message);
        if (error != 0) {
            return error;
        }
        dep->kind = DARWIN_DEP_IMAGE;
        return darwin_load_dependencies(dep->image, chain, error_message);
    }
    case DARWIN_LIBRARY_HOST: {
        int error = darwin_host_library_open(file.path, &dep->host, error_message);
        if (error != 0) {
            return error;
        }
        if (!dep->host) {
            dep->kind = DARWIN_DEP_MISSING;
        } else if (darwin_is_host_name(dep->name) && !dep->reexport) {
            dep->kind = DARWIN_DEP_PRIVATE_HOST;
        } else {
            dep->kind = DARWIN_DEP_HOST;
            darwin_host_library_map(dep->host, false);
        }
        return 0;
    }
    case DARWIN_LIBRARY_NONE:
        dep->kind = DARWIN_DEP_MISSING;
        return 0;
    }
}

int darwin_load_dependencies(darwin_image *image, darwin_load_chain *previous, char **error_message) {
    if (image->visiting) {
        return 0;
    }
    image->visiting = true;
    DARWIN_LOAD_CHAIN_SCOPED(chain) = {.image = image, .previous = previous};
    for (uint32_t index = 0; index < image->dep_count; ++index) {
        int error = resolve_dependency(&image->deps[index], &chain, error_message);
        if (error != 0) {
            return error;
        }
    }
    image->visiting = false;
    return 0;
}

darwin_image_list darwin_inserted_images;

static int insert_library(const char *name, char **error_message) {
    DARWIN_LOAD_CHAIN_SCOPED(chain) = {.image = darwin_main_image};
    DARWIN_LIBRARY_FILE_SCOPED(file);
    char *cause = nullptr;
    int error = ENOENT;
    switch (darwin_library_find(&chain, name, &file)) {
    case DARWIN_LIBRARY_FILE: {
        darwin_image *image;
        error = darwin_library_open_file(&file, &image, &cause);
        if (error == 0) {
            image->pinned = true;
            darwin_image_list_add(&darwin_inserted_images, image);
        }
        break;
    }
    case DARWIN_LIBRARY_HOST: {
        darwin_host_library *library;
        error = darwin_host_library_open(file.path, &library, &cause);
        if (library != nullptr) {
            darwin_host_library_map(library, false);
        } else if (error == 0) {
            error = ENOENT;
        }
        break;
    }
    case DARWIN_LIBRARY_NONE:
        break;
    }
    if (error != 0) {
        darwin_set_error(error_message, "terminating because inserted dylib '%s' could not be loaded: %s", name,
                         cause != nullptr ? cause : strerror(error));
        process_free(cause);
    }
    return error;
}

// As with dyld, the inserted libraries precede the ones that the main executable needs.
static int load_inserted_libraries(char **error_message) {
    const char *value = darwin_inserted_libraries();
    if (value == nullptr) {
        return 0;
    }
    char *names = runtime_strdup(value);
    int error = 0;
    for (char *rest = names, *name; error == 0 && (name = strsep(&rest, ":")) != nullptr;) {
        if (name[0] != '\0') {
            error = insert_library(name, error_message);
        }
    }
    runtime_free(names);
    return error;
}

bool darwin_load_program(void) {
    const char *path = darwin_guest.path;
    DARWIN_LIBRARY_FILE_SCOPED(file);
    strlcpy(file.path, path, sizeof(file.path));
    if (!darwin_namespace_resolve(&darwin_runtime, path, true, &file.node)) {
        darwin_log("dyld: %s: %s\n", path, strerror(errno));
        return false;
    }
    char *message = nullptr;
    int error = image_map(&file, &darwin_main_image, &message);
    if (error == 0) {
        darwin_main_image->pinned = true;
        darwin_search_init();
        error = load_inserted_libraries(&message);
        if (error == 0) {
            error = darwin_load_dependencies(darwin_main_image, nullptr, &message);
        }
        for (size_t index = 0; index < darwin_inserted_images.count && error == 0; ++index) {
            error = darwin_load_dependencies(darwin_inserted_images.items[index], nullptr, &message);
        }
    }
    if (error != 0) {
        darwin_log("dyld: %s\n", message != nullptr ? message : strerror(error));
        process_free(message);
    }
    return error == 0;
}
