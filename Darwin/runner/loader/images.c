#include "runner/loader/image.h"

#include "runner/loader/fixups.h"
#include "runner/loader/host.h"
#include "runner/runtime.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

darwin_image *darwin_main_image;
darwin_image_list darwin_images;
size_t darwin_images_published;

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

void darwin_image_list_add(darwin_image_list *list, darwin_image *image) {
    for (size_t i = 0; i < list->count; ++i) {
        if (list->items[i] == image) {
            return;
        }
    }
    if (list->count == list->capacity) {
        list->capacity = list->capacity == 0 ? 8 : list->capacity * 2;
        list->items = realloc(list->items, list->capacity * sizeof(darwin_image *));
    }
    list->items[list->count++] = image;
}

size_t darwin_image_count(void) {
    pthread_mutex_lock(&darwin_locks.images);
    size_t count = darwin_images_published;
    pthread_mutex_unlock(&darwin_locks.images);
    return count;
}

darwin_image *darwin_image_at(size_t index) {
    pthread_mutex_lock(&darwin_locks.images);
    darwin_image *result = index < darwin_images_published ? darwin_images.items[index] : nullptr;
    pthread_mutex_unlock(&darwin_locks.images);
    return result;
}

static darwin_image *find_published(bool (^matches)(const darwin_image *)) {
    pthread_mutex_lock(&darwin_locks.images);
    darwin_image *result = nullptr;
    for (size_t i = 0; i < darwin_images_published && result == nullptr; ++i) {
        if (matches(darwin_images.items[i])) {
            result = darwin_images.items[i];
        }
    }
    pthread_mutex_unlock(&darwin_locks.images);
    return result;
}

darwin_image *darwin_image_containing(uintptr_t address) {
    return find_published(^bool(const darwin_image *image) { return address - image->base < image->size; });
}

darwin_image *darwin_image_for_handle(const void *handle) {
    return find_published(^bool(const darwin_image *image) { return image == handle; });
}

darwin_image *darwin_image_named(const char *name, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        darwin_image *image = darwin_images.items[i];
        if (strcmp(image->path, name) == 0 ||
            (image->install_name != nullptr && strcmp(image->install_name, name) == 0)) {
            return image;
        }
    }
    return nullptr;
}

size_t darwin_next_load_order(void) {
    static size_t order;
    return ++order;
}

void darwin_image_discard(darwin_image *image) {
    darwin_class_fixups_discard(image);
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
            darwin_host_library_unmap(image->deps[i].host);
        }
    }
    free(image->sections);
    free(image->deps);
    free(image->rpaths);
    free(image->path);
    free(image->host_path);
    free(image);
}
