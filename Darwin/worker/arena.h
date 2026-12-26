#pragma once

#include "worker/layout.h"

#include <mach/mach.h>
#include <sys/mman.h>

extern size_t arena_size;
extern uintptr_t arena_data;
extern uintptr_t arena_files;

enum : size_t {
    ARENA_ACTIVE_IMAGES = 256,
    ARENA_IMAGE_EXEC_RANGES = 16,
};

static inline bool arena_contains(const void *address) {
    return (uintptr_t)address - ARENA_BASE < arena_size;
}

static inline bool arena_file_range(uintptr_t address, size_t size) {
    return arena_files && address - arena_files < ARENA_FILE_SIZE && size <= ARENA_FILE_SIZE - (address - arena_files);
}

static inline bool arena_image_range(uintptr_t address, size_t size) {
    return address >= ARENA_IMAGE && address < arena_data && size <= arena_data - address;
}

static inline bool arena_data_range(uintptr_t address, size_t size) {
    uintptr_t end = ARENA_BASE + arena_size;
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
    uintptr_t limit = ARENA_BASE + arena_size;
    uintptr_t end = size > UINTPTR_MAX - address ? UINTPTR_MAX : address + size;
    return (address < limit && end > arena_data) ||
           (arena_files && address < arena_files + ARENA_FILE_SIZE && end > arena_files);
}

// Maps the permanent state within the arena that the process reserved. Returns an errno value.
int arena_init(size_t size, uintptr_t file_base);
// Unmaps everything that belongs to the program.
void arena_reset(void);

void arena_lock(void);
void arena_unlock(void);

void *arena_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset);
void *arena_mmap_aligned(size_t size, size_t alignment, int protection, int flags);
int arena_munmap(void *address, size_t size);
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

typedef struct {
    uint64_t address;
    uint64_t size;
    int64_t offset;
} arena_exec_range;

typedef struct {
    uint64_t image_id;
    uint64_t base;
    uint64_t size;
    arena_exec_range exec_ranges[ARENA_IMAGE_EXEC_RANGES];
    size_t exec_count;
} arena_active_image;

typedef struct {
    uint64_t image_id;
    uint64_t base;
    uint64_t size;
} arena_cached_image;

// Code that comes from a file, which a forked child maps again since the kernel only trusts pages of the file.
typedef struct {
    uint64_t address;
    uint64_t size;
    int64_t offset;
    // The file port, whose name is private to the process.
    mach_port_t port;
} code_mapping;

// Maps the code at an address within a mapping that already exists. Returns an errno value.
int arena_map_code(void *address, size_t size, int protection, int fd, off_t offset);

bool arena_find_cached_by_source(const arena_source_key *key, arena_cached_image *out);
bool arena_find_cached_by_id(uint64_t image_id, arena_cached_image *out);
void arena_cache_update_source(uint64_t image_id, const arena_source_key *key);
bool arena_can_cache_image(void);
bool arena_can_activate_image(void);
bool arena_slot_active(uintptr_t base);
bool arena_image_overlaps_exec(uintptr_t address, size_t size);

int arena_begin_image(uint64_t image_id, uintptr_t base, size_t size);
int arena_activate_cached_image(uint64_t image_id);
int arena_map_image_data(void *address, size_t size, int protection, int fd, off_t offset);
int arena_map_image_code(uint64_t image_id, void *address, size_t size, int protection, int fd, off_t offset);
void arena_undo_image_code(uint64_t image_id, uintptr_t address);
int arena_commit_persistent_image(uint64_t image_id, const arena_source_key *key, int code_fd);
int arena_record_image_port(uint64_t image_id, int code_fd);
void arena_release_image(uintptr_t base, size_t size);

// Require arena_lock() to be held by the caller.
bool arena_is_active_code(uint64_t address);
mach_port_t arena_active_image_port(uint64_t image_id);

int arena_fork_restore_code(uint64_t image_id, uint64_t slot_base, uint64_t slot_size, uint64_t address, uint64_t size,
                            off_t offset, int protection, mach_port_t *port_slot, char **error_message);

typedef struct {
    uint64_t address;
    uint64_t size;
    vm_prot_t protection;
    vm_prot_t max_protection;
    vm_inherit_t inheritance;
    // Never touched, so that only its protection matters.
    bool empty;
} arena_region;

// Visits the mappings of the program and the permanent state in order.
void arena_enumerate(void (^visit)(const arena_region *region));
