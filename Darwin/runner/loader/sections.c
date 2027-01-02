#include "runner/loader/sections.h"

#include "shared/allocation.h"

#include <dlfcn.h>
#include <objc/runtime.h>
#include <stdlib.h>
#include <string.h>

// MARK: - Unwinding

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

void darwin_unwind_init(void) {
    int (*add)(int (*)(uintptr_t, unwind_sections *)) = dlsym(RTLD_DEFAULT, "__unw_add_find_dynamic_unwind_sections");
    if (add != nullptr) {
        (void)add(unwind_find);
    }
}

// MARK: - Thread-local variables

typedef struct {
    void (*thunk)(void);
    uint64_t key;
    uint64_t offset;
} tlv_descriptor;

void *darwin_tlv_address(tlv_descriptor *descriptor);

void *darwin_tlv_address(tlv_descriptor *descriptor) {
    uint8_t *block = pthread_getspecific(descriptor->key);
    if (block == nullptr) {
        darwin_image *image = darwin_image_containing((uintptr_t)descriptor);
        block = runtime_calloc(1, image->tlv_size);
        memcpy(block, (const void *)(image->base + image->tlv_start), image->tlv_init_size);
        pthread_setspecific(descriptor->key, block);
        for (uint32_t i = 0; i < image->section_count; ++i) {
            const struct section_64 *section = &image->sections[i];
            if ((section->flags & SECTION_TYPE) == S_THREAD_LOCAL_INIT_FUNCTION_POINTERS) {
                void (**functions)(void) = (void *)(darwin_section_address(image, section));
                for (size_t j = 0; j < section->size / sizeof(*functions); ++j) {
                    functions[j]();
                }
            }
        }
    }
    return block + descriptor->offset;
}

void darwin_sections_prepare(darwin_image *image) {
    for (uint32_t index = 0; index < image->section_count; ++index) {
        const struct section_64 *section = &image->sections[index];
        uintptr_t start = darwin_section_address(image, section);
        if ((section->flags & SECTION_TYPE) == S_THREAD_LOCAL_VARIABLES) {
            tlv_descriptor *descriptors = (void *)start;
            for (size_t entry = 0; entry < section->size / sizeof(*descriptors); ++entry) {
                descriptors[entry].thunk = darwin_tlv_get_addr;
                descriptors[entry].key = image->tlv_key;
            }
        } else if (strncmp(section->sectname, "__objc_imageinfo", 16) == 0 && section->size >= 8) {
            // Clear OptimizedByDyld and DyldCategoriesOptimized; libobjc would otherwise index shared cache tables.
            uint32_t *flags = (uint32_t *)(start + 4);
            *flags &= ~(uint32_t)((1U << 3) | (1U << 0));
        } else if (!image->has_objc && strncmp(section->sectname, "__objc_selrefs", 16) == 0) {
            // libobjc does not see an image that defines nothing for it, so its selectors are uniqued here.
            uint64_t *references = (void *)start;
            for (size_t entry = 0; entry < section->size / sizeof(*references); ++entry) {
                uint64_t name = references[entry] & 0x00FFFFFFFFFFFFFF;
                if (name - image->base < image->size) {
                    references[entry] = (uint64_t)sel_registerName((const char *)name);
                }
            }
        }
    }
}
