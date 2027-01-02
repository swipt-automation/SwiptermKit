#include "runner/filesystem/resolve.h"
#include "runner/filesystem/root.h"
#include "runner/loader/dyld_process.h"
#include "runner/loader/fixups.h"
#include "runner/loader/host.h"
#include "runner/loader/link.h"
#include "runner/loader/load.h"
#include "runner/loader/symbols.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "runner/state.h"
#include "shared/allocation.h"
#include "shared/log.h"
#ifdef DARWIN_WORKER
#include "worker/shim.h"
#include <mach-o/ldsyms.h>
#include <pthread.h>
#endif

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    bool pending;
    char message[PATH_MAX + 128];
} lookup_failure;
DARWIN_THREAD_STATE(lookup_failure, failure)

static void *lookup_error(const char *message) {
    lookup_failure *failure = failure_state();
    strlcpy(failure->message, message, sizeof(failure->message));
    failure->pending = true;
    return nullptr;
}

static char *shim_dlerror(void) {
    lookup_failure *failure = failure_state();
    if (!failure->pending) {
        return nullptr;
    }
    failure->pending = false;
    return failure->message;
}
DARWIN_SHIM(dlerror)

// MARK: - Opening

static darwin_load_chain caller_chain(darwin_image *caller, darwin_load_chain *main) {
    return (darwin_load_chain){
        .image = caller ?: darwin_main_image,
        .previous = caller && caller != darwin_main_image ? main : nullptr,
    };
}

// The container lacks libraries of macOS that programs link but rarely call, so only the others have to be present.
static bool dependencies_present(size_t first, char **error_message) {
    for (size_t i = first; i < darwin_images.count; ++i) {
        const darwin_image *image = darwin_images.items[i];
        for (uint32_t j = 0; j < image->dep_count; ++j) {
            const darwin_dep *dep = &image->deps[j];
            if (dep->kind == DARWIN_DEP_MISSING && !dep->weak && !darwin_is_host_name(dep->name) &&
                strncmp(dep->name, "/System/", 8) != 0 && strncmp(dep->name, "/usr/lib/", 9) != 0) {
                darwin_set_error(error_message,
                                 "Library not loaded: %s\n  Referenced from: %s\n  Reason: image not found", dep->name,
                                 image->path);
                return false;
            }
        }
    }
    return true;
}

static darwin_image *load_library(darwin_library_file *file, darwin_load_chain *chain, int mode, char **error_message) {
    if (mode & RTLD_NOLOAD) {
        return darwin_library_loaded(file);
    }
    size_t first = darwin_images.count;
    darwin_image *image;
    if (darwin_library_open_file(file, &image, error_message) != 0) {
        return nullptr;
    }
    if (darwin_images.count == first) {
        return image;
    }
    image->local = (mode & RTLD_LOCAL) != 0;
    if (darwin_load_dependencies(image, chain, error_message) != 0 || !dependencies_present(first, error_message) ||
        darwin_link_images(first, error_message) != 0) {
        while (darwin_images.count > first) {
            darwin_image_discard(darwin_images.items[--darwin_images.count]);
        }
        return nullptr;
    }
    return image;
}

static bool shim_dlopen_preflight(const char *path) {
    darwin_image *caller = darwin_image_containing((uintptr_t)__builtin_return_address(0));
    darwin_loader_lock();
    DARWIN_LOAD_CHAIN_SCOPED(main) = {.image = darwin_main_image};
    DARWIN_LOAD_CHAIN_SCOPED(chain) = caller_chain(caller, &main);
    DARWIN_LIBRARY_FILE_SCOPED(file);
    darwin_library_location location = darwin_library_find(&chain, path, &file);
    bool present = location == DARWIN_LIBRARY_HOST ||
                   (location == DARWIN_LIBRARY_FILE &&
                    (darwin_library_loaded(&file) || file.candidate || darwin_library_read(&file) == 0));
    darwin_loader_unlock();
    return present;
}
DARWIN_SHIM(dlopen_preflight)

static void *open_library(const char *path, darwin_image *caller, int mode, char **error_message) {
    darwin_loader_lock();
    darwin_image *image = darwin_image_named(path, darwin_images_published);
    if (!image) {
        DARWIN_LOAD_CHAIN_SCOPED(main) = {.image = darwin_main_image};
        DARWIN_LOAD_CHAIN_SCOPED(chain) = caller_chain(caller, &main);
        DARWIN_LIBRARY_FILE_SCOPED(file);
        darwin_library_location location = darwin_library_find(&chain, path, &file);
        // Host frameworks hand guests the host paths of mounted images in bundle URLs.
        char guest[DARWIN_PATH_MAX];
        if (location == DARWIN_LIBRARY_NONE && path[0] == '/' && darwin_path_to_guest(path, guest) &&
            snprintf(file.path, sizeof(file.path), "%s%s", darwin_root(), guest) < (int)sizeof(file.path)) {
            location = darwin_library_locate(&file);
        }
        if (location == DARWIN_LIBRARY_HOST) {
            darwin_host_library *host;
            bool internal = darwin_is_host_name(path);
            if (mode & RTLD_NOLOAD) {
                host = darwin_host_library_named(file.path);
                if (host && !internal && !host->mappings) {
                    host = nullptr;
                }
            } else {
                darwin_loader_unlock();
                darwin_host_library_open(file.path, &host, error_message);
                darwin_loader_lock();
            }
            if (host && !internal) {
                ++host->opens;
                darwin_host_library_map(host, (mode & RTLD_LOCAL) != 0);
            }
            darwin_loader_unlock();
            return host && internal ? &host->private_handle : (void *)host;
        }
        if (location == DARWIN_LIBRARY_FILE) {
            image = load_library(&file, &chain, mode, error_message);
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
        darwin_initialize(image);
    }
    darwin_loader_unlock();
    return image && (mode & RTLD_FIRST) ? (char *)image + 1 : (void *)image;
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

#ifdef DARWIN_WORKER
#define __cxa_finalize worker_finalize_image
#endif
extern void __cxa_finalize(void *dso);

static void unload_unreachable(void) {
    for (size_t i = 0; i < darwin_images_published; ++i) {
        darwin_images.items[i]->reachable = false;
    }
    for (size_t i = 0; i < darwin_images_published; ++i) {
        darwin_image *item = darwin_images.items[i];
        if (item->opens || item->pinned || item->has_objc) {
            mark_dependencies(item);
        }
    }
    darwin_image_list unloaded = {};
    pthread_mutex_lock(&darwin_locks.images);
    size_t kept = 0;
    for (size_t i = 0; i < darwin_images.count; ++i) {
        darwin_image *item = darwin_images.items[i];
        if (item->reachable) {
            darwin_images.items[kept++] = item;
        } else {
            darwin_image_list_add(&unloaded, item);
        }
    }
    darwin_images_published = darwin_images.count = kept;
    pthread_mutex_unlock(&darwin_locks.images);
    darwin_dyld_removed(unloaded.items, unloaded.count);
    for (size_t i = 0; i < unloaded.count; ++i) {
        darwin_image *item = unloaded.items[i];
        __cxa_finalize((void *)item->base);
        darwin_notify_removed(item);
        darwin_image_discard(item);
    }
    runtime_free(unloaded.items);
}

static bool close_library(void *handle) {
    darwin_host_library *host = darwin_host_library_for_handle(handle);
    if (host && handle == &host->private_handle) {
        return true;
    }
    darwin_loader_lock();
    if (host) {
        bool opened = host->opens != 0;
        if (opened) {
            --host->opens;
            darwin_host_library_unmap(host);
        }
        darwin_loader_unlock();
        return opened;
    }
    darwin_image *image = darwin_image_for_handle(handle);
    if (image == nullptr || image->opens == 0) {
        darwin_loader_unlock();
        return false;
    }
    --image->opens;
    if (image->opens == 0 && !image->pinned && !image->has_objc) {
        unload_unreachable();
    }
    darwin_loader_unlock();
    return true;
}

static void *shim_dlopen(const char *path, int mode) {
    if (path == nullptr) {
        return RTLD_DEFAULT;
    }
    char *error = nullptr;
    darwin_image *caller = darwin_image_containing((uintptr_t)__builtin_return_address(0));
    void *handle = open_library(path, caller, mode, &error);
    if (handle == nullptr) {
        lookup_error(error != nullptr ? error : "image not found");
    }
    process_free(error);
    return handle;
}
DARWIN_SHIM(dlopen)

static int shim_dlclose(void *handle) {
    if (handle == RTLD_DEFAULT) {
        return 0;
    }
    if (!close_library(handle)) {
        lookup_error("invalid handle");
        return -1;
    }
    return 0;
}
DARWIN_SHIM(dlclose)

// MARK: - Symbols

static void *lookup_default(const char *symbol) {
    uintptr_t address;
    darwin_loader_lock();
    bool found = darwin_flat_lookup(nullptr, symbol, &address);
    darwin_loader_unlock();
    return found ? (void *)address : nullptr;
}
DARWIN_SHIM_AS(NSLookupAndBindSymbol, lookup_default)

static void *shim_NSAddressOfSymbol(void *symbol) {
    return symbol;
}
DARWIN_SHIM(NSAddressOfSymbol)

static darwin_image *shim_NSModuleForSymbol(void *symbol) {
    return darwin_image_containing((uintptr_t)symbol);
}
DARWIN_SHIM(NSModuleForSymbol)

static const char *shim_NSLibraryNameForModule(darwin_image *image) {
    return image != nullptr ? image->path : nullptr;
}
DARWIN_SHIM(NSLibraryNameForModule)

static bool lookup_handle(void *handle, darwin_image *caller, const char *symbol, uintptr_t *address) {
    if (handle == RTLD_DEFAULT) {
        *address = (uintptr_t)lookup_default(symbol);
        return *address != 0;
    }
    if (handle == RTLD_NEXT || handle == RTLD_SELF) {
        return caller != nullptr && darwin_tree_lookup(caller, symbol, handle == RTLD_SELF, address);
    }
    if (handle == RTLD_MAIN_ONLY) {
        return darwin_image_lookup(darwin_main_image, symbol, address, nullptr);
    }
    darwin_host_library *host = darwin_host_library_for_handle(handle);
    if (host != nullptr) {
        return darwin_host_library_lookup(host, symbol, false, address, nullptr);
    }
    darwin_image *image = darwin_image_for_handle(handle);
    if (image == nullptr) {
        return false;
    }
    return image == handle ? darwin_tree_lookup(image, symbol, true, address)
                           : darwin_image_lookup(image, symbol, address, nullptr);
}

static void *shim_dlsym(void *handle, const char *name) {
    darwin_image *caller = darwin_image_containing((uintptr_t)__builtin_return_address(0));
    char symbol[1024];
    snprintf(symbol, sizeof(symbol), "_%s", name);
    uintptr_t address;
    return lookup_handle(handle, caller, symbol, &address) ? (void *)darwin_interposed(address)
                                                           : lookup_error("symbol not found");
}
DARWIN_SHIM(dlsym)

static int shim_dladdr(const void *address, Dl_info *info) {
    darwin_image *image = darwin_image_containing((uintptr_t)address);
    if (image != nullptr) {
        *info = (Dl_info){.dli_fname = image->path, .dli_fbase = (void *)image->base};
        const char *name;
        uintptr_t start;
        if ((uintptr_t)address == image->base) {
            info->dli_sname = "__dso_handle";
            info->dli_saddr = info->dli_fbase;
        } else if (darwin_image_symbol(image, (uintptr_t)address, &name, &start) && start != image->base) {
            info->dli_sname = name + (name[0] == '_');
            info->dli_saddr = (void *)start;
        }
        return 1;
    }
#ifdef DARWIN_WORKER
    if (runner_module_contains(address)) {
        *info = (Dl_info){.dli_fname = "/usr/lib/libSystem.B.dylib", .dli_fbase = (void *)&_mh_dylib_header};
        return 1;
    }
#endif
    return dladdr(address, info);
}
DARWIN_SHIM(dladdr)
