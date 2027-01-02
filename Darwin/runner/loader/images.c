#include "runner/loader/image.h"

#include "runner/filesystem/vfd.h"
#include "runner/loader/fixups.h"
#include "runner/loader/host.h"
#include "runner/loader/macho.h"
#include "runner/loader/signature.h"
#include "runner/runtime.h"
#include "runner/state.h"
#include "shared/allocation.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

darwin_image *darwin_main_image;
darwin_image_list darwin_images;
size_t darwin_images_published;

// A recursive pthread mutex still identifies the parent thread as its owner in the fork child.
DARWIN_PROCESS_LOCAL static pthread_mutex_t loader_lock = PTHREAD_MUTEX_INITIALIZER;
DARWIN_THREAD_STATE(unsigned, loader_depth)

void darwin_loader_lock(void) {
    if (!(*loader_depth_state())++) {
        pthread_mutex_lock(&loader_lock);
    }
}

void darwin_loader_unlock(void) {
    if (!--*loader_depth_state()) {
        pthread_mutex_unlock(&loader_lock);
    }
}

#ifdef DARWIN_WORKER
unsigned darwin_loader_depth(void) {
    return *loader_depth_state();
}
#endif

void darwin_image_list_add(darwin_image_list *list, darwin_image *image) {
    for (size_t i = 0; i < list->count; ++i) {
        if (list->items[i] == image) {
            return;
        }
    }
    if (list->count == list->capacity) {
        list->capacity = list->capacity == 0 ? 8 : list->capacity * 2;
        list->items = runtime_realloc(list->items, list->capacity * sizeof(darwin_image *));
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
    // The lowest bit marks a handle that dlopen returned for RTLD_FIRST.
    const void *item = (const void *)((uintptr_t)handle & ~(uintptr_t)1);
    return find_published(^bool(const darwin_image *image) { return image == item; });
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

const void *darwin_image_mapped(const darwin_image *image, size_t file_offset, size_t size) {
    if (image->base == 0) {
        return nullptr;
    }
    for (darwin_commands commands = darwin_image_commands(image->header); darwin_next_command(&commands);) {
        const struct segment_command_64 *segment = (const void *)commands.command;
        if (segment->cmd != LC_SEGMENT_64 || segment->initprot == 0 || segment->vmsize == 0) {
            continue;
        }
        if (file_offset >= segment->fileoff && file_offset - segment->fileoff <= segment->filesize &&
            size <= segment->filesize - (file_offset - segment->fileoff)) {
            return (const uint8_t *)image->base + (segment->vmaddr - image->vm_base) + (file_offset - segment->fileoff);
        }
    }
    return nullptr;
}

void darwin_image_detach_file(darwin_image *image) {
    if (image == nullptr || image->file == nullptr) {
        return;
    }
    if (image == darwin_main_image) {
        darwin_signature_detach(image);
    }
    const struct mach_header_64 *old_header = image->header;
    const uint8_t *old_slice = image->slice;
    if (old_header != nullptr && old_slice != nullptr) {
        size_t header_size = sizeof(*old_header) + old_header->sizeofcmds;
        const uint8_t *new_header = darwin_image_mapped(image, 0, header_size);
        if (new_header == nullptr) {
            uint8_t *copy = runtime_malloc(header_size);
            if (copy != nullptr) {
                memcpy(copy, old_slice, header_size);
                new_header = copy;
                image->header_owned = true;
            }
        }
        if (new_header != nullptr) {
            image->header = (const struct mach_header_64 *)new_header;
            if (image->install_name != nullptr) {
                size_t offset = (size_t)((const uint8_t *)image->install_name - old_slice);
                if (offset < header_size) {
                    image->install_name = (const char *)(new_header + offset);
                }
            }
            for (uint32_t i = 0; i < image->rpath_count; ++i) {
                if (image->rpaths[i] != nullptr) {
                    size_t offset = (size_t)((const uint8_t *)image->rpaths[i] - old_slice);
                    if (offset < header_size) {
                        image->rpaths[i] = (char *)(uintptr_t)(new_header + offset);
                    }
                }
            }
            for (uint32_t i = 0; i < image->dep_count; ++i) {
                if (image->deps[i].name != nullptr) {
                    size_t offset = (size_t)((const uint8_t *)image->deps[i].name - old_slice);
                    if (offset < header_size) {
                        image->deps[i].name = (const char *)(new_header + offset);
                    }
                }
            }
        }
        if (image->exports != nullptr && image->exports_size != 0) {
            size_t export_offset = (size_t)(image->exports - old_slice);
            const uint8_t *mapped = darwin_image_mapped(image, export_offset, image->exports_size);
            if (mapped != nullptr) {
                image->exports = mapped;
            } else if (export_offset <= image->slice_size && image->exports_size <= image->slice_size - export_offset) {
                uint8_t *copy = runtime_malloc(image->exports_size);
                if (copy != nullptr) {
                    memcpy(copy, image->exports, image->exports_size);
                    image->exports = copy;
                    image->exports_owned = true;
                } else {
                    image->exports = nullptr;
                    image->exports_size = 0;
                }
            } else {
                image->exports = nullptr;
                image->exports_size = 0;
            }
        }
    }
    image->signature = nullptr;
    image->chained_fixups = nullptr;
    image->dyld_info = nullptr;
    image->slice = nullptr;
    darwin_fd_unmap(image->file, image->file_size);
    image->file = nullptr;
    image->file_size = 0;
}

void darwin_image_discard(darwin_image *image) {
    darwin_class_fixups_discard(image);
    if (image->header_owned) {
        runtime_free((void *)(uintptr_t)image->header);
    }
    if (image->exports_owned) {
        runtime_free((void *)(uintptr_t)image->exports);
    }
    runtime_free(image->xml_entitlements);
    runtime_free(image->der_entitlements);
    runtime_free(image->identifier);
    runtime_free(image->team_identifier);
    if (image->base != 0) {
        darwin_image_unmap(image);
    }
    if (image->file != nullptr) {
        darwin_fd_unmap(image->file, image->file_size);
    }
    if (image->tlv_key != 0) {
        pthread_key_delete(image->tlv_key);
    }
    for (uint32_t i = 0; i < image->dep_count; ++i) {
        if (image->deps[i].kind == DARWIN_DEP_HOST) {
            darwin_host_library_unmap(image->deps[i].host);
        }
    }
    runtime_free(image->sections);
    runtime_free(image->deps);
    runtime_free(image->rpaths);
    runtime_free(image->path);
    runtime_free(image->host_path);
    runtime_free(image->real_path);
    runtime_free(image);
}
