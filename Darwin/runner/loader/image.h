#pragma once

#include "shared/common.h"

#include <mach-o/loader.h>
#include <pthread.h>
#include <time.h>

typedef struct darwin_image darwin_image;
typedef struct darwin_host_library darwin_host_library;
typedef struct darwin_class_fixup darwin_class_fixup;

typedef enum {
    DARWIN_DEP_IMAGE,
    DARWIN_DEP_HOST,
    DARWIN_DEP_PRIVATE_HOST,
    DARWIN_DEP_MISSING,
} darwin_dep_kind;

typedef struct {
    darwin_dep_kind kind;
    darwin_image *image;
    darwin_host_library *host;
    const char *name;
    bool weak;
    bool reexport;
    bool upward;
} darwin_dep;

struct darwin_image {
    char *path;
    // The path that host code has for it.
    char *host_path;
    // Where the file is in the container after symbolic links.
    char *real_path;
    const char *install_name;
    dev_t dev;
    ino_t ino;
    struct timespec mtime;
    struct timespec ctime;
    uint8_t *file;
    size_t file_size;
    const uint8_t *slice;
    size_t slice_size;
    const struct mach_header_64 *header;
    const struct linkedit_data_command *signature;
    uint8_t *xml_entitlements;
    size_t xml_entitlements_size;
    uint8_t *der_entitlements;
    size_t der_entitlements_size;
    char *identifier;
    char *team_identifier;
    uint8_t cdhash[20];
    bool has_cdhash;
    // Whether the signature is one of the components of macOS.
    bool platform;
    struct section_64 *sections;
    uint32_t section_count;
    uint64_t vm_base;
    uintptr_t base;
    size_t size;
    size_t load_order;
    darwin_dep *deps;
    uint32_t dep_count;
    char **rpaths;
    uint32_t rpath_count;
    const uint8_t *exports;
    uint32_t exports_size;
    const struct linkedit_data_command *chained_fixups;
    const struct dyld_info_command *dyld_info;
    uint64_t entry_offset;
    pthread_key_t tlv_key;
    uint64_t tlv_start;
    uint64_t tlv_size;
    uint64_t tlv_init_size;
    uint64_t eh_frame;
    uint64_t eh_frame_size;
    uint64_t unwind_info;
    uint64_t unwind_info_size;
    uint32_t minimum_version;
    uint32_t sdk_version;
    bool macos;
    bool has_opcode_fixups;
    // Whether it belongs to the system volume.
    bool system;
    darwin_class_fixup *class_fixups;
    bool header_owned;
    bool exports_owned;
    bool has_objc;
    bool visiting;
    bool fixed;
    bool linked;
    bool initialized;
    bool pinned;
    bool local;
    bool reachable;
    unsigned opens;
};

typedef struct {
    darwin_image **items;
    size_t count;
    size_t capacity;
} darwin_image_list;

void darwin_image_list_add(darwin_image_list *list, darwin_image *image);

void darwin_loader_lock(void);
void darwin_loader_unlock(void);
#ifdef DARWIN_WORKER
// How often the calling thread holds the lock, which a forked child then holds as well.
unsigned darwin_loader_depth(void);
#endif

extern darwin_image *darwin_main_image;
extern darwin_image_list darwin_images;
extern size_t darwin_images_published;

size_t darwin_image_count(void);
darwin_image *darwin_image_at(size_t index);
darwin_image *darwin_image_containing(uintptr_t address);
darwin_image *darwin_image_for_handle(const void *handle);

darwin_image *darwin_image_named(const char *name, size_t count);

size_t darwin_next_load_order(void);

static inline intptr_t darwin_image_slide(const darwin_image *image) {
    return (intptr_t)image->base - (intptr_t)image->vm_base;
}

static inline uintptr_t darwin_section_address(const darwin_image *image, const struct section_64 *section) {
    return image->base + (section->addr - image->vm_base);
}

// Where the image has `size` bytes from `file_offset` of its slice in memory.
const void *darwin_image_mapped(const darwin_image *image, size_t file_offset, size_t size);

void darwin_image_detach_file(darwin_image *image);
void darwin_image_discard(darwin_image *image);
