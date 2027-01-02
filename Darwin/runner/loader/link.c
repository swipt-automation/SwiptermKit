#include "runner/loader/link.h"

#include "runner/loader/dyld_process.h"
#include "runner/loader/fixups.h"
#include "runner/loader/load.h"
#include "runner/loader/sections.h"
#include "runner/runtime.h"
#include "runner/services/jobs.h"
#include "runner/shim.h"
#include "shared/allocation.h"

#include <crt_externs.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#ifdef DARWIN_WORKER
#include "worker/control.h"
#endif

// The ProgramVars of dyld, which initializers get.
static struct {
    const struct mach_header *mh;
    int *argc;
    char ***argv, ***envp, **progname;
} program_vars;

static char **apple;

static void (*objc_map_images)(unsigned, const char *const[], const struct mach_header *const[]);
static void (*objc_load_image)(const char *, const struct mach_header *);

bool darwin_link_init(char **apple_strings) {
    apple = apple_strings;
    program_vars = (typeof(program_vars)){
        .mh = (const struct mach_header *)darwin_main_image->base,
        .argc = _NSGetArgc(),
        .argv = _NSGetArgv(),
        .envp = _NSGetEnviron(),
        .progname = _NSGetProgname(),
    };
    objc_map_images = dlsym(RTLD_DEFAULT, "_objc_map_images");
    objc_load_image = dlsym(RTLD_DEFAULT, "_objc_load_image");
    return objc_map_images != nullptr && objc_load_image != nullptr;
}

#ifdef DARWIN_WORKER
void *darwin_link_program_vars(void) {
    return &program_vars;
}
#endif

typedef void (*image_callback)(const struct mach_header *, intptr_t);
static image_callback *added, *removed;
static size_t added_count, removed_count;

static void notify(image_callback callback, darwin_image *image) {
    callback((const struct mach_header *)image->base, darwin_image_slide(image));
}

static void shim__dyld_register_func_for_add_image(image_callback callback) {
    darwin_loader_lock();
    added = runtime_realloc(added, (added_count + 1) * sizeof(*added));
    added[added_count++] = callback;
    size_t count = darwin_images_published;
    for (size_t i = 0; i < count; ++i) {
        notify(callback, darwin_images.items[i]);
    }
    darwin_loader_unlock();
}
DARWIN_SHIM(_dyld_register_func_for_add_image)

static void shim__dyld_register_func_for_remove_image(image_callback callback) {
    darwin_loader_lock();
    removed = runtime_realloc(removed, (removed_count + 1) * sizeof(*removed));
    removed[removed_count++] = callback;
    darwin_loader_unlock();
}
DARWIN_SHIM(_dyld_register_func_for_remove_image)

typedef void (*bulk_callback)(unsigned, const struct mach_header **, const char **);
static bulk_callback *bulk_callbacks;
static size_t bulk_count;

static void notify_bulk(bulk_callback callback, size_t first, size_t end) {
    if (first == end) {
        return;
    }
    const struct mach_header *headers[end - first];
    const char *paths[end - first];
    for (size_t i = first; i < end; ++i) {
        headers[i - first] = (const struct mach_header *)darwin_images.items[i]->base;
        paths[i - first] = darwin_images.items[i]->path;
    }
    callback((unsigned)(end - first), headers, paths);
}

static void shim__dyld_register_for_bulk_image_loads(bulk_callback callback) {
    darwin_loader_lock();
    bulk_callbacks = runtime_realloc(bulk_callbacks, (bulk_count + 1) * sizeof(*bulk_callbacks));
    bulk_callbacks[bulk_count++] = callback;
    notify_bulk(callback, 0, darwin_images_published);
    darwin_loader_unlock();
}
DARWIN_SHIM(_dyld_register_for_bulk_image_loads)

static bool link_image(darwin_image *image, darwin_image **order, size_t *count, char **error_message) {
    if (image->linked || image->visiting) {
        return true;
    }
    image->visiting = true;
    for (uint32_t i = 0; i < image->dep_count; ++i) {
        darwin_dep *dep = &image->deps[i];
        if (dep->kind == DARWIN_DEP_IMAGE && !link_image(dep->image, order, count, error_message)) {
            return false;
        }
    }
    if (!darwin_fixups_apply(image, error_message)) {
        return false;
    }
    darwin_sections_prepare(image);
    order[(*count)++] = image;
    image->linked = true;
    image->visiting = false;
    return true;
}

int darwin_link_images(size_t first, char **error_message) {
    if (first == 0 && !darwin_interpose(error_message)) {
        return ENOEXEC;
    }
    size_t end = darwin_images.count;
    darwin_image *order[end - first];
    size_t linked = 0;
    for (size_t i = first; i < end; ++i) {
        if (!link_image(darwin_images.items[i], order, &linked, error_message)) {
            return ENOEXEC;
        }
    }
    const char *paths[linked];
    const struct mach_header *headers[linked];
    unsigned mapped = 0, count = 0;
    for (size_t i = 0; i < linked; ++i) {
        darwin_image *image = order[i];
        if (image->class_fixups && mapped < count) {
            objc_map_images(count - mapped, paths + mapped, headers + mapped);
            mapped = count;
        }
        darwin_class_fixups_apply(image);
        if (image->has_objc) {
            paths[count] = image->host_path;
            headers[count++] = (const struct mach_header *)image->base;
        }
    }
    pthread_mutex_lock(&darwin_locks.images);
    darwin_images_published = end;
    pthread_mutex_unlock(&darwin_locks.images);
    darwin_xpc_images_added(darwin_images.items + first, end - first);
    darwin_dyld_added(darwin_images.items + first, end - first, first == 0);

    for (size_t i = first; i < end; ++i) {
        darwin_image_detach_file(darwin_images.items[i]);
    }

    if (mapped < count) {
        objc_map_images(count - mapped, paths + mapped, headers + mapped);
    }
    size_t bulk_end = bulk_count;
    for (size_t i = 0; i < bulk_end; ++i) {
        notify_bulk(bulk_callbacks[i], first, end);
    }
    for (size_t i = first; i < end; ++i) {
        for (size_t j = 0; j < added_count; ++j) {
            notify(added[j], darwin_images.items[i]);
        }
    }
    return 0;
}

static void run_initializer(void *function, const uintptr_t arguments[5]) {
#ifdef DARWIN_WORKER
    // A program may fork in its initializers, so they run without a caller in the runner.
    if (worker_control->calls.loading) {
        calls_add_initializer(function, arguments);
        return;
    }
#endif
    ((void (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))function)(
        arguments[0], arguments[1], arguments[2], arguments[3], arguments[4]);
}

static void initialize_bottom_up(darwin_image *image, darwin_image_list *upward) {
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
            darwin_image_list_add(upward, dep->image);
        } else {
            initialize_bottom_up(dep->image, upward);
        }
    }

    if (image->has_objc) {
        run_initializer((void *)objc_load_image, (uintptr_t[5]){(uintptr_t)image->host_path, image->base});
    }
    for (uint32_t i = 0; i < image->section_count; ++i) {
        const struct section_64 *section = &image->sections[i];
        uintptr_t address = darwin_section_address(image, section);
        unsigned type = section->flags & SECTION_TYPE;
        if (type != S_MOD_INIT_FUNC_POINTERS && type != S_INIT_FUNC_OFFSETS) {
            continue;
        }
        size_t width = type == S_INIT_FUNC_OFFSETS ? sizeof(uint32_t) : sizeof(uintptr_t);
        for (size_t offset = 0; offset + width <= section->size; offset += width) {
            void *function = type == S_INIT_FUNC_OFFSETS ? (void *)(image->base + *(const uint32_t *)(address + offset))
                                                         : *(void **)(address + offset);
            run_initializer(function,
                            (uintptr_t[5]){(uintptr_t)*program_vars.argc, (uintptr_t)*program_vars.argv,
                                           (uintptr_t)*program_vars.envp, (uintptr_t)apple, (uintptr_t)&program_vars});
        }
    }
}

void darwin_initialize(darwin_image *image) {
    darwin_image_list upward = {0};
    initialize_bottom_up(image, &upward);
    for (size_t index = 0; index < upward.count; ++index) {
        initialize_bottom_up(upward.items[index], &upward);
    }
    runtime_free(upward.items);
}

void darwin_initialize_program(void) {
    darwin_dyld_initializing();
    for (size_t index = 0; index < darwin_inserted_images.count; ++index) {
        darwin_initialize(darwin_inserted_images.items[index]);
    }
    darwin_initialize(darwin_main_image);
}

void darwin_notify_removed(darwin_image *image) {
    for (size_t i = 0; i < removed_count; ++i) {
        notify(removed[i], image);
    }
}
