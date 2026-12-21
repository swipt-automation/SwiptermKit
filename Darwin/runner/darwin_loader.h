#ifndef DARWIN_LOADER_H
#define DARWIN_LOADER_H

#include <mach-o/loader.h>
#include <objc/objc.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct darwin_image darwin_image;
typedef struct darwin_host_library darwin_host_library;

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
    char *host_path;
    const char *install_name;
    dev_t dev;
    ino_t ino;
    uint8_t *file;
    size_t file_size;
    const uint8_t *slice;
    size_t slice_size;
    const struct mach_header_64 *header;
    const struct linkedit_data_command *signature;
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
    struct class_fixup *class_fixups;
    bool has_objc;
    bool visiting;
    bool linked;
    bool initialized;
    bool pinned;
    bool local;
    bool reachable;
    unsigned opens;
};

extern darwin_image *darwin_main_image;

int darwin_loader_run(int argc, char **argv, char **envp);
int darwin_loader_audit(int count, char **paths);
int darwin_check_executable(int fd, void *page, size_t length, size_t file_size);
int darwin_read_image(darwin_image *image, int fd);
int darwin_map_segments(darwin_image *image, int fd);
darwin_image *darwin_image_at(size_t index);
size_t darwin_image_count(void);
darwin_image *darwin_image_containing(uintptr_t address);
bool darwin_image_lookup(darwin_image *image, const char *name, uintptr_t *address);
Class darwin_superclass(const char *library, const char *name);
void *darwin_lookup_default(const char *mangled);
bool darwin_dep_lookup(darwin_dep *dep, const char *name, uintptr_t *address);
void *darwin_open_library(const char *path, darwin_image *caller, int mode, char **error_message);
int darwin_close_library(void *handle);

darwin_host_library *darwin_host_library_open(const char *name);
darwin_host_library *darwin_host_library_for_handle(const void *handle);
void *darwin_host_library_handle(const darwin_host_library *library);
bool darwin_host_library_lookup(darwin_host_library *library, const char *name, uintptr_t *address);
void darwin_library_flat_name(const char *name, char *out, size_t size);
void darwin_loader_lock(void);
void darwin_loader_unlock(void);

extern void *darwin_libsystem_handle;
bool darwin_host_symbol_resolve(void *handle, const char *library, const char *mangled, bool flat, uintptr_t *address);
bool darwin_override_resolve(const char *library, const char *name, bool flat, uintptr_t *address);
int darwin_symbols_init(void);
const char *darwin_class_symbol(const char *name, bool *meta);
uintptr_t darwin_missing_symbol(const char *library, const char *name, uint32_t minimum_version);
bool darwin_missing_symbol_range(uintptr_t address);
[[noreturn]] void darwin_missing_symbol_trap(uintptr_t address);
void darwin_tlv_get_addr(void);
void *darwin_tlv_address(void *descriptor);

#endif
