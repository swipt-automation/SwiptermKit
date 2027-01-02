#pragma once

#include "worker/launch.h"
#include "worker/layout.h"

#include <mach/mach.h>
#include <sys/mman.h>

extern uintptr_t arena_base;
extern size_t arena_size;
extern uintptr_t arena_data;
extern uintptr_t arena_files;

#define ARENA_MODULE (arena_base + ARENA_MODULE_OFFSET)
#define ARENA_VARIABLES (arena_base + ARENA_VARIABLES_OFFSET)
#define ARENA_CONTROL (arena_base + ARENA_CONTROL_OFFSET)
#define ARENA_STREAMS (arena_base + ARENA_STREAMS_OFFSET)
#define ARENA_PROGRAM (arena_base + ARENA_PROGRAM_OFFSET)
#define ARENA_IMAGE (arena_base + ARENA_IMAGE_OFFSET)

enum : size_t {
    ARENA_ACTIVE_IMAGES = 256,
};

static inline bool arena_contains(const void *address) {
    return (uintptr_t)address - arena_base < arena_size;
}

static inline bool arena_file_range(uintptr_t address, size_t size) {
    return arena_files && address - arena_files < ARENA_FILE_SIZE && size <= ARENA_FILE_SIZE - (address - arena_files);
}

static inline bool arena_image_range(uintptr_t address, size_t size) {
    return address >= ARENA_IMAGE && address < arena_data && size <= arena_data - address;
}

static inline bool arena_data_range(uintptr_t address, size_t size) {
    uintptr_t end = arena_base + arena_size;
    return address >= arena_data && address < end && size <= end - address;
}

static inline bool arena_image_overlaps(uintptr_t address, size_t size) {
    if (!size) {
        return false;
    }
    uintptr_t end = size > UINTPTR_MAX - address ? UINTPTR_MAX : address + size;
    return address < arena_data && end > ARENA_IMAGE;
}

static inline bool arena_data_overlaps(uintptr_t address, size_t size) {
    if (!size) {
        return false;
    }
    uintptr_t limit = arena_base + arena_size;
    uintptr_t end = size > UINTPTR_MAX - address ? UINTPTR_MAX : address + size;
    return (address < limit && end > arena_data) ||
           (arena_files && address < arena_files + ARENA_FILE_SIZE && end > arena_files);
}

// Maps the permanent state within the arena that the process reserved. Returns an errno value.
int arena_init(uint64_t base, size_t size, uintptr_t file_base);
// Unmaps everything that belongs to the program.
void arena_reset(void);

void arena_lock(void);
void arena_unlock(void);

void *arena_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset);
void *arena_mmap_host(void *address, size_t size, int protection, int flags, int fd, off_t offset, bool file);
void *arena_mmap_aligned(size_t size, size_t alignment, int protection, int flags);
void arena_unmap_heap(void *address, size_t size);
int arena_munmap(void *address, size_t size);
// Takes away what is mapped in a range of the program that ends, which has no code. arena_reset still has to follow.
void arena_clear(uintptr_t address, size_t size);
// Reserves a range that something is about to be mapped at.
bool arena_claim(uintptr_t address, size_t size);

typedef struct {
    dev_t dev;
    ino_t ino;
    off_t file_size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    int64_t ctime_sec;
    int64_t ctime_nsec;
    off_t slice_offset;
    size_t slice_size;
} arena_source_key;

// A slot that the program uses, for an image that is the same in every process.
typedef struct {
    uint64_t image_id;
    uint64_t base;
    uint64_t size;
} arena_active_image;

typedef arena_active_image arena_cached_image;

typedef enum {
    // Something else is there.
    ARENA_SLOT_TAKEN,
    ARENA_SLOT_NEW,
    // The code of the image is mapped already.
    ARENA_SLOT_KNOWN,
} arena_slot_state;

bool arena_find_cached_by_source(const arena_source_key *key, arena_cached_image *out);
// Remembers the source of an image that is known.
arena_slot_state arena_check_slot(uint64_t image_id, uintptr_t base, size_t size, const arena_source_key *key);

int arena_begin_image(uint64_t image_id, uintptr_t base, size_t size);
int arena_activate_cached_image(uint64_t image_id);
int arena_map_image_data(void *address, size_t size, int protection, int fd, off_t offset);
// Maps code from a signed file at an address within a mapping that already exists. The program may not get more than
// `maximum`. Returns an errno value.
int arena_map_code(void *address, size_t size, int protection, vm_prot_t maximum, int fd, off_t offset);
int arena_commit_image(uint64_t image_id, const arena_source_key *key, int fd);
int arena_dup_cached_fd(uint64_t image_id);
void arena_release_image(uintptr_t base, size_t size);
// Changes what the program may do with code from a file, or the most that it may.
kern_return_t arena_protect_code(uintptr_t address, size_t size, bool set_maximum, vm_prot_t protection);
// Records that the kernel mapped a range once more.
void arena_copy_code(uintptr_t source, size_t size, uintptr_t target);

// Require arena_lock() to be held by the caller, or the gates to be closed.
const arena_active_image *arena_active_image_at(uint64_t address);
// Whether the program has all of the code of the image as it is in the file.
bool arena_image_complete(const arena_active_image *image);

// For the child of a fork, which gets the code of its parent. They return an errno value.
bool arena_has_code(uint64_t address, uint64_t size);
int arena_restore_code(const fork_region *region, mach_port_t port, char **error_message);
int arena_restore_jit(const fork_region *region);

typedef struct {
    uint64_t address;
    uint64_t size;
    vm_prot_t protection;
    vm_prot_t max_protection;
    vm_inherit_t inheritance;
    // Never touched, so that only its protection matters.
    bool empty;
} arena_region;

// Where the first two find the address may be memory of the program.
kern_return_t shim_mach_vm_allocate(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size, int flags);
kern_return_t guest_vm_map(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size, mach_vm_offset_t mask,
                           int flags, mem_entry_name_port_t object, memory_object_offset_t offset, boolean_t copy,
                           vm_prot_t protection, vm_prot_t maximum, vm_inherit_t inheritance);
kern_return_t guest_vm_remap(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size, mach_vm_offset_t mask,
                             int flags, vm_map_t source, mach_vm_address_t source_address, boolean_t copy,
                             vm_prot_t *protection, vm_prot_t *maximum, vm_inherit_t inheritance);

// Visits the mappings of the program and the permanent state in order.
void arena_enumerate(void (^visit)(const arena_region *region));
