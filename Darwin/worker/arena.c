#include "worker/arena.h"

#include "runner/filesystem/vfd.h"
#include "shared/descriptors.h"
#include "shared/hold.h"
#include "shared/log.h"
#include "shared/mach_vm_compat.h"
#include "worker/control.h"

#include <errno.h>
#include <os/lock.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern int fileport_makeport(int fd, mach_port_t *port);
extern int fileport_makefd(mach_port_t port);

uintptr_t arena_base;
size_t arena_size;
uintptr_t arena_data;
uintptr_t arena_files;

static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;

static_assert(((ARENA_SIZE_EXTENDED - ARENA_DATA_OFFSET_EXTENDED) / DARWIN_PAGE_SIZE) <=
              sizeof(worker_control->pages) * 8);
static_assert(((ARENA_SIZE - ARENA_DATA_OFFSET) / DARWIN_PAGE_SIZE) <= sizeof(worker_control->pages) * 8);
static_assert(ARENA_DATA_OFFSET % HEAP_CHUNK_SIZE == 0);
static_assert(ARENA_DATA_OFFSET_EXTENDED % HEAP_CHUNK_SIZE == 0);

enum : size_t {
    PERSISTENT_IMAGES_MAX = 1024,
};

typedef struct {
    uint64_t image_id;
    uint64_t base;
    uint64_t size;
    bool has_source_key;
    arena_source_key source_key;
    arena_exec_range exec_ranges[ARENA_IMAGE_EXEC_RANGES];
    size_t exec_count;
    off_t data_offset;
    mach_port_t signed_fileport;
} persistent_image;

typedef struct {
    uint64_t image_id;
    mach_port_t port;
} overflow_port;

// Process-private cache outside __GUEST and worker_control; survives arena_reset() and fork_restore().
static persistent_image persistent_images[PERSISTENT_IMAGES_MAX];
static size_t persistent_image_count;
static overflow_port *overflow_ports;
static size_t overflow_port_count;
static size_t overflow_port_capacity;

static int map_state(uint64_t address, size_t size) {
    return mmap((void *)address, DARWIN_PAGE_ROUND(size), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED,
                -1, 0) == MAP_FAILED
               ? errno
               : 0;
}

int arena_init(uint64_t base, size_t size, uintptr_t file_base) {
    arena_base = (uintptr_t)base;
    arena_size = size;
    arena_data = (uintptr_t)arena_data_base(base, size);
    arena_files = file_base;
    int error = map_state(ARENA_CONTROL, sizeof(worker_state)) ?: map_state(ARENA_STREAMS, sizeof(stdio_state));
    if (error) {
        return error;
    }
    worker_control->data = (arena_page_map){
        .base = arena_data,
        .page_count = (arena_base + arena_size - arena_data) / DARWIN_PAGE_SIZE,
        .pages = worker_control->pages,
    };
    if (arena_files) {
        worker_control->files = (arena_page_map){
            .base = arena_files,
            .page_count = ARENA_FILE_SIZE / DARWIN_PAGE_SIZE,
            .pages = worker_control->file_pages,
        };
    }
    return 0;
}

void arena_lock(void) {
    darwin_unfair_lock(&lock);
}

void arena_unlock(void) {
    darwin_unfair_unlock(&lock);
}

static bool clear_range(uintptr_t address, size_t size) {
    if (!size) {
        return true;
    }
    return mmap((void *)address, size, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != MAP_FAILED;
}

static void clear_or_exit(uintptr_t address, size_t size) {
    if (size && !clear_range(address, size)) {
        worker_taint();
        (_exit)(0);
    }
}

static arena_page_map *map_for(uintptr_t address, size_t size) {
    if (arena_data_range(address, size)) {
        return &worker_control->data;
    }
    return arena_file_range(address, size) ? &worker_control->files : nullptr;
}

static size_t page_index(const arena_page_map *map, uintptr_t address) {
    return (address - map->base) / DARWIN_PAGE_SIZE;
}

static void mark(arena_page_map *map, size_t first, size_t count, bool used) {
    if (used && first + count > map->high_water) {
        map->high_water = first + count;
    } else if (!used && first < map->cursor) {
        map->cursor = first;
    }
    uint64_t *pages = map->pages;
    while (count) {
        size_t bit = first % 64;
        size_t bits = count < 64 - bit ? count : 64 - bit;
        uint64_t mask = (bits == 64 ? UINT64_MAX : (1ull << bits) - 1) << bit;
        if (used) {
            pages[first / 64] |= mask;
        } else {
            pages[first / 64] &= ~mask;
        }
        first += bits;
        count -= bits;
    }
}

static size_t next_page(const arena_page_map *map, size_t page, size_t count, bool used) {
    while (page < count) {
        uint64_t word = map->pages[page / 64];
        word = (used ? word : ~word) >> (page % 64);
        if (word) {
            page += (size_t)__builtin_ctzll(word);
            return page < count ? page : count;
        }
        page = (page / 64 + 1) * 64;
    }
    return count;
}

static bool find(const arena_page_map *map, size_t start, size_t count, size_t alignment, size_t *found) {
    size_t page = start;
    for (;;) {
        page = next_page(map, page, map->page_count, false);
        uintptr_t address = map->base + page * DARWIN_PAGE_SIZE;
        page += (-address & (alignment - 1)) / DARWIN_PAGE_SIZE;
        if (page + count > map->page_count) {
            return false;
        }
        size_t used = next_page(map, page, page + count, true);
        if (used >= page + count) {
            *found = page;
            return true;
        }
        page = used;
    }
}

static uintptr_t allocate(arena_page_map *map, size_t size, size_t alignment) {
    size_t count = size / DARWIN_PAGE_SIZE;
    size_t page;
    if (count > map->page_count ||
        (!find(map, map->cursor, count, alignment, &page) && !find(map, 0, count, alignment, &page))) {
        return 0;
    }
    mark(map, page, count, true);
    map->cursor = page + count;
    return map->base + page * DARWIN_PAGE_SIZE;
}

static void forget_code(uintptr_t address, size_t size) {
    worker_state *control = worker_control;
    for (size_t index = 0; index < control->code_count;) {
        code_mapping *mapping = &control->code[index];
        if (mapping->address >= address && mapping->address + mapping->size <= address + size) {
            mach_port_deallocate(mach_task_self(), mapping->port);
            *mapping = control->code[--control->code_count];
        } else {
            ++index;
        }
    }
}

static bool source_key_equal(const arena_source_key *left, const arena_source_key *right) {
    return left->dev == right->dev && left->ino == right->ino && left->file_size == right->file_size &&
           left->mtime_sec == right->mtime_sec && left->mtime_nsec == right->mtime_nsec &&
           left->ctime_sec == right->ctime_sec && left->ctime_nsec == right->ctime_nsec &&
           left->slice_offset == right->slice_offset && left->slice_size == right->slice_size;
}

static persistent_image *find_persistent_by_id(uint64_t image_id) {
    for (size_t index = 0; index < persistent_image_count; ++index) {
        if (persistent_images[index].image_id == image_id) {
            return &persistent_images[index];
        }
    }
    return nullptr;
}

static arena_active_image *find_active_by_id(uint64_t image_id) {
    worker_state *control = worker_control;
    for (size_t index = 0; index < control->active_image_count; ++index) {
        if (control->active_images[index].image_id == image_id) {
            return &control->active_images[index];
        }
    }
    return nullptr;
}

static bool has_exec_range(const arena_exec_range *ranges, size_t count, uint64_t address, uint64_t size) {
    for (size_t index = 0; index < count; ++index) {
        if (ranges[index].address == address && ranges[index].size == size) {
            return true;
        }
    }
    return false;
}

static bool insert_exec_range(arena_exec_range *ranges, size_t *count, arena_exec_range range) {
    if (has_exec_range(ranges, *count, range.address, range.size)) {
        return true;
    }
    if (*count == ARENA_IMAGE_EXEC_RANGES) {
        return false;
    }
    size_t pos = *count;
    while (pos > 0 && ranges[pos - 1].address > range.address) {
        ranges[pos] = ranges[pos - 1];
        --pos;
    }
    ranges[pos] = range;
    ++*count;
    return true;
}

static int insert_active_image(const arena_active_image *image) {
    worker_state *control = worker_control;
    if (control->active_image_count == ARENA_ACTIVE_IMAGES) {
        return ENOMEM;
    }
    size_t pos = control->active_image_count;
    while (pos > 0 && control->active_images[pos - 1].base > image->base) {
        control->active_images[pos] = control->active_images[pos - 1];
        --pos;
    }
    control->active_images[pos] = *image;
    ++control->active_image_count;
    return 0;
}

static void record_overflow_port(uint64_t image_id, mach_port_t *port_slot) {
    for (size_t index = 0; index < overflow_port_count; ++index) {
        if (overflow_ports[index].image_id == image_id) {
            if (overflow_ports[index].port == MACH_PORT_NULL) {
                overflow_ports[index].port = *port_slot;
                *port_slot = MACH_PORT_NULL;
            }
            return;
        }
    }
    if (overflow_port_count == overflow_port_capacity) {
        size_t capacity = overflow_port_capacity ? overflow_port_capacity * 2 : 16;
        overflow_port *grown = realloc(overflow_ports, capacity * sizeof(*grown));
        if (!grown) {
            return;
        }
        overflow_ports = grown;
        overflow_port_capacity = capacity;
    }
    overflow_ports[overflow_port_count++] = (overflow_port){.image_id = image_id, .port = *port_slot};
    *port_slot = MACH_PORT_NULL;
}

static void clear_except_exec(uintptr_t base, size_t size, const arena_exec_range *exec_ranges, size_t exec_count) {
    uintptr_t cursor = base;
    uintptr_t end = base + size;
    for (size_t index = 0; index < exec_count; ++index) {
        uintptr_t exec_start = (uintptr_t)exec_ranges[index].address;
        uintptr_t exec_end = exec_start + (size_t)exec_ranges[index].size;
        if (exec_start < base) {
            exec_start = base;
        }
        if (exec_end > end) {
            exec_end = end;
        }
        if (exec_start > cursor) {
            clear_or_exit(cursor, exec_start - cursor);
        }
        if (exec_end > cursor) {
            cursor = exec_end;
        }
    }
    if (cursor < end) {
        clear_or_exit(cursor, end - cursor);
    }
}

bool arena_find_cached_by_source(const arena_source_key *key, arena_cached_image *out) {
    arena_lock();
    bool found = false;
    for (size_t index = 0; index < persistent_image_count; ++index) {
        const persistent_image *item = &persistent_images[index];
        if (item->has_source_key && source_key_equal(&item->source_key, key)) {
            *out = (arena_cached_image){
                .image_id = item->image_id, .base = item->base, .size = item->size, .data_offset = item->data_offset};
            found = true;
            break;
        }
    }
    arena_unlock();
    return found;
}

bool arena_find_cached_by_id(uint64_t image_id, arena_cached_image *out) {
    arena_lock();
    const persistent_image *item = find_persistent_by_id(image_id);
    bool found = item != nullptr;
    if (found) {
        *out = (arena_cached_image){
            .image_id = item->image_id, .base = item->base, .size = item->size, .data_offset = item->data_offset};
    }
    arena_unlock();
    return found;
}

void arena_cache_update_source(uint64_t image_id, const arena_source_key *key, off_t data_offset) {
    arena_lock();
    persistent_image *item = find_persistent_by_id(image_id);
    if (item) {
        item->source_key = *key;
        item->has_source_key = true;
        item->data_offset = data_offset;
    }
    arena_unlock();
}

bool arena_can_cache_image(void) {
    arena_lock();
    bool room = persistent_image_count < PERSISTENT_IMAGES_MAX;
    arena_unlock();
    return room;
}

bool arena_can_activate_image(void) {
    arena_lock();
    bool room = worker_control->active_image_count < ARENA_ACTIVE_IMAGES;
    arena_unlock();
    return room;
}

bool arena_slot_active(uintptr_t base) {
    arena_lock();
    worker_state *control = worker_control;
    bool active = false;
    for (size_t index = 0; index < control->active_image_count; ++index) {
        if (control->active_images[index].base == base) {
            active = true;
            break;
        }
    }
    arena_unlock();
    return active;
}

static bool ranges_overlap(uintptr_t address, uintptr_t end, const arena_exec_range *ranges, size_t count) {
    for (size_t index = 0; index < count; ++index) {
        uintptr_t start = (uintptr_t)ranges[index].address;
        uintptr_t limit = start + (size_t)ranges[index].size;
        if (address < limit && end > start) {
            return true;
        }
    }
    return false;
}

bool arena_image_overlaps_exec(uintptr_t address, size_t size) {
    if (!size) {
        return false;
    }
    uintptr_t end = size > UINTPTR_MAX - address ? UINTPTR_MAX : address + size;
    arena_lock();
    bool hit = false;
    for (size_t index = 0; index < persistent_image_count && !hit; ++index) {
        hit = ranges_overlap(address, end, persistent_images[index].exec_ranges, persistent_images[index].exec_count);
    }
    worker_state *control = worker_control;
    for (size_t index = 0; index < control->active_image_count && !hit; ++index) {
        hit = ranges_overlap(address, end, control->active_images[index].exec_ranges,
                             control->active_images[index].exec_count);
    }
    arena_unlock();
    return hit;
}

int arena_begin_image(uint64_t image_id, uintptr_t base, size_t size) {
    arena_active_image entry = {.image_id = image_id, .base = base, .size = size};
    arena_lock();
    int error = insert_active_image(&entry);
    arena_unlock();
    return error;
}

int arena_activate_cached_image(uint64_t image_id) {
    arena_lock();
    const persistent_image *cached = find_persistent_by_id(image_id);
    int error = ENOENT;
    if (cached) {
        arena_active_image entry = {
            .image_id = cached->image_id,
            .base = cached->base,
            .size = cached->size,
            .exec_count = cached->exec_count,
        };
        memcpy(entry.exec_ranges, cached->exec_ranges, cached->exec_count * sizeof(*entry.exec_ranges));
        error = insert_active_image(&entry);
    }
    arena_unlock();
    return error;
}

int arena_map_image_data(void *address, size_t size, int protection, int fd, off_t offset) {
    if (fd >= 0 && darwin_vfd_is_virtual(fd)) {
        size_t rounded = DARWIN_PAGE_ROUND(size);
        if (mmap(address, rounded, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) {
            return errno;
        }
        size_t done = 0;
        while (done < size) {
            ssize_t n = darwin_vfd_pread(fd, (uint8_t *)address + done, size - done, offset + (off_t)done);
            if (n <= 0) {
                return n < 0 ? errno : EIO;
            }
            done += (size_t)n;
        }
        return protection != (PROT_READ | PROT_WRITE) && mprotect(address, rounded, protection) != 0 ? errno : 0;
    }
    int flags = MAP_PRIVATE | MAP_FIXED | (fd < 0 ? MAP_ANON : 0);
    return mmap(address, size, protection, flags, fd, offset) == MAP_FAILED ? errno : 0;
}

int arena_map_image_code(uint64_t image_id, void *address, size_t size, int protection, int fd, off_t offset) {
    arena_lock();
    arena_active_image *active = find_active_by_id(image_id);
    int error = 0;
    if (!active || active->exec_count == ARENA_IMAGE_EXEC_RANGES) {
        error = ENOMEM;
    } else if (mmap(address, size, protection, MAP_PRIVATE | MAP_FIXED, fd, offset) == MAP_FAILED) {
        error = errno;
    } else {
        insert_exec_range(active->exec_ranges, &active->exec_count,
                          (arena_exec_range){
                              .address = (uintptr_t)address,
                              .size = DARWIN_PAGE_ROUND(size),
                              .offset = offset,
                          });
    }
    arena_unlock();
    return error;
}

void arena_undo_image_code(uint64_t image_id, uintptr_t address) {
    arena_lock();
    arena_active_image *active = find_active_by_id(image_id);
    if (active) {
        for (size_t index = 0; index < active->exec_count; ++index) {
            if (active->exec_ranges[index].address == address) {
                memmove(&active->exec_ranges[index], &active->exec_ranges[index + 1],
                        (active->exec_count - index - 1) * sizeof(*active->exec_ranges));
                --active->exec_count;
                break;
            }
        }
    }
    arena_unlock();
}

int arena_commit_persistent_image(uint64_t image_id, const arena_source_key *key, int code_fd, off_t data_offset) {
    mach_port_t port = MACH_PORT_NULL;
    if (fileport_makeport(code_fd, &port) != 0) {
        return errno;
    }
    arena_lock();
    const arena_active_image *active = find_active_by_id(image_id);
    persistent_image *existing = find_persistent_by_id(image_id);
    int error = 0;
    if (!active) {
        error = ENOENT;
    } else if (existing) {
        existing->source_key = *key;
        existing->has_source_key = true;
        existing->data_offset = data_offset;
        if (existing->signed_fileport == MACH_PORT_NULL) {
            existing->signed_fileport = port;
            port = MACH_PORT_NULL;
        }
    } else if (persistent_image_count == PERSISTENT_IMAGES_MAX) {
        worker_taint();
        record_overflow_port(image_id, &port);
    } else {
        persistent_image *entry = &persistent_images[persistent_image_count++];
        *entry = (persistent_image){
            .image_id = active->image_id,
            .base = active->base,
            .size = active->size,
            .has_source_key = true,
            .source_key = *key,
            .exec_count = active->exec_count,
            .data_offset = data_offset,
            .signed_fileport = port,
        };
        memcpy(entry->exec_ranges, active->exec_ranges, active->exec_count * sizeof(*entry->exec_ranges));
        port = MACH_PORT_NULL;
    }
    arena_unlock();
    if (MACH_PORT_VALID(port)) {
        mach_port_deallocate(mach_task_self(), port);
    }
    return error;
}

int arena_record_image_port(uint64_t image_id, int code_fd) {
    mach_port_t port = MACH_PORT_NULL;
    if (fileport_makeport(code_fd, &port) != 0) {
        return errno;
    }
    arena_lock();
    record_overflow_port(image_id, &port);
    arena_unlock();
    if (MACH_PORT_VALID(port)) {
        mach_port_deallocate(mach_task_self(), port);
    }
    return 0;
}

int arena_dup_cached_fd(uint64_t image_id) {
    arena_lock();
    mach_port_t port = arena_active_image_port(image_id);
    int fd = MACH_PORT_VALID(port) ? fileport_makefd(port) : -1;
    arena_unlock();
    return fd >= 0 ? darwin_fd_private(fd) : -1;
}

void arena_release_image(uintptr_t base, size_t size) {
    arena_lock();
    worker_state *control = worker_control;
    for (size_t index = 0; index < control->active_image_count; ++index) {
        if (control->active_images[index].base == base) {
            arena_active_image image = control->active_images[index];
            memmove(&control->active_images[index], &control->active_images[index + 1],
                    (control->active_image_count - index - 1) * sizeof(*control->active_images));
            --control->active_image_count;
            clear_except_exec((uintptr_t)image.base, (size_t)image.size, image.exec_ranges, image.exec_count);
            arena_unlock();
            return;
        }
    }
    size_t length = DARWIN_PAGE_ROUND(size);
    if (size && length >= size && arena_data_range(base, length)) {
        arena_exec_range exec_ranges[CONTROL_CODE_MAPPINGS];
        size_t exec_count = 0;
        for (size_t index = 0; index < control->code_count; ++index) {
            const code_mapping *mapping = &control->code[index];
            if (mapping->address >= base && mapping->address + mapping->size <= base + length) {
                size_t pos = exec_count;
                while (pos > 0 && exec_ranges[pos - 1].address > mapping->address) {
                    exec_ranges[pos] = exec_ranges[pos - 1];
                    --pos;
                }
                exec_ranges[pos] =
                    (arena_exec_range){.address = mapping->address, .size = mapping->size, .offset = mapping->offset};
                ++exec_count;
            }
        }
        forget_code(base, length);
        uintptr_t cursor = base;
        uintptr_t end = base + length;
        for (size_t index = 0; index < exec_count; ++index) {
            uintptr_t exec_start = (uintptr_t)exec_ranges[index].address;
            uintptr_t exec_end = exec_start + (size_t)exec_ranges[index].size;
            if (exec_start > cursor) {
                clear_or_exit(cursor, exec_start - cursor);
                mark(&control->data, page_index(&control->data, cursor), (exec_start - cursor) / DARWIN_PAGE_SIZE,
                     false);
            }
            if (exec_end > cursor) {
                cursor = exec_end;
            }
        }
        if (cursor < end) {
            clear_or_exit(cursor, end - cursor);
            mark(&control->data, page_index(&control->data, cursor), (end - cursor) / DARWIN_PAGE_SIZE, false);
        }
    }
    arena_unlock();
}

bool arena_is_active_code(uint64_t address) {
    const worker_state *control = worker_control;
    for (size_t index = 0; index < control->active_image_count; ++index) {
        const arena_active_image *image = &control->active_images[index];
        for (size_t seg = 0; seg < image->exec_count; ++seg) {
            const arena_exec_range *range = &image->exec_ranges[seg];
            if (address - range->address < range->size) {
                return true;
            }
        }
    }
    for (size_t index = 0; index < control->code_count; ++index) {
        const code_mapping *mapping = &control->code[index];
        if (address - mapping->address < mapping->size) {
            return true;
        }
    }
    return false;
}

mach_port_t arena_active_image_port(uint64_t image_id) {
    const persistent_image *item = find_persistent_by_id(image_id);
    if (item && MACH_PORT_VALID(item->signed_fileport)) {
        return item->signed_fileport;
    }
    for (size_t index = 0; index < overflow_port_count; ++index) {
        if (overflow_ports[index].image_id == image_id) {
            return overflow_ports[index].port;
        }
    }
    return MACH_PORT_NULL;
}

int arena_fork_restore_code(uint64_t image_id, uint64_t slot_base, uint64_t slot_size, uint64_t address, uint64_t size,
                            off_t offset, int protection, mach_port_t *port_slot, char **error_message) {
    arena_lock();
    persistent_image *cached = find_persistent_by_id(image_id);
    if (cached && has_exec_range(cached->exec_ranges, cached->exec_count, address, size)) {
        if (cached->signed_fileport == MACH_PORT_NULL && MACH_PORT_VALID(*port_slot)) {
            cached->signed_fileport = *port_slot;
            *port_slot = MACH_PORT_NULL;
        }
        arena_unlock();
        return 0;
    }
    int fd = fileport_makefd(*port_slot);
    if (fd < 0) {
        int error = errno;
        arena_unlock();
        darwin_set_error(error_message, "fileport_makefd (code) at 0x%llx size 0x%llx (prot 0x%x): %s (%d)", address,
                         size, (unsigned)protection, strerror(error), error);
        return error;
    }
    void *result = mmap((void *)address, size, protection, MAP_PRIVATE | MAP_FIXED, fd, offset);
    int error = result == MAP_FAILED ? errno : 0;
    close(fd);
    if (error) {
        arena_unlock();
        darwin_set_error(error_message, "mmap (code) at 0x%llx size 0x%llx offset 0x%llx (prot 0x%x): %s (%d)", address,
                         size, (uint64_t)offset, (unsigned)protection, strerror(error), error);
        return error;
    }
    if (cached) {
        if (!insert_exec_range(cached->exec_ranges, &cached->exec_count,
                               (arena_exec_range){.address = address, .size = size, .offset = offset})) {
            worker_taint();
        }
        if (cached->signed_fileport == MACH_PORT_NULL && MACH_PORT_VALID(*port_slot)) {
            cached->signed_fileport = *port_slot;
            *port_slot = MACH_PORT_NULL;
        }
    } else if (persistent_image_count < PERSISTENT_IMAGES_MAX && slot_base != 0 &&
               arena_image_range((uintptr_t)slot_base, (size_t)slot_size)) {
        persistent_image *entry = &persistent_images[persistent_image_count++];
        *entry = (persistent_image){
            .image_id = image_id,
            .base = slot_base,
            .size = slot_size,
            .has_source_key = false,
            .exec_count = 1,
            .data_offset = -1,
            .signed_fileport = *port_slot,
        };
        entry->exec_ranges[0] = (arena_exec_range){.address = address, .size = size, .offset = offset};
        *port_slot = MACH_PORT_NULL;
    } else {
        worker_taint();
        record_overflow_port(image_id, port_slot);
    }
    arena_unlock();
    return 0;
}

int arena_map_code(void *address, size_t size, int protection, int fd, off_t offset) {
    worker_state *control = worker_control;
    code_mapping mapping = {.address = (uintptr_t)address, .size = DARWIN_PAGE_ROUND(size), .offset = offset};
    if (fileport_makeport(fd, &mapping.port) != 0) {
        return errno;
    }
    worker_taint();
    int error = 0;
    arena_lock();
    if (control->code_count == CONTROL_CODE_MAPPINGS) {
        error = ENOMEM;
    } else if (mmap(address, size, protection, MAP_PRIVATE | MAP_FIXED, fd, offset) == MAP_FAILED) {
        error = errno;
    } else {
        control->code[control->code_count++] = mapping;
    }
    arena_unlock();
    if (error) {
        mach_port_deallocate(mach_task_self(), mapping.port);
    }
    return error;
}

static void release(arena_page_map *map, uintptr_t address, size_t size) {
    forget_code(address, size);
    if (!clear_range(address, size)) {
        worker_taint();
        return;
    }
    mark(map, page_index(map, address), size / DARWIN_PAGE_SIZE, false);
}

static void reset_map(arena_page_map *map) {
    if (map->high_water) {
        size_t size = map->high_water * DARWIN_PAGE_SIZE;
        forget_code(map->base, size);
        clear_or_exit(map->base, size);
        memset(map->pages, 0, ((map->high_water + 63) / 64) * sizeof(*map->pages));
        map->cursor = 0;
        map->high_water = 0;
    }
}

void arena_reset(void) {
    worker_state *control = worker_control;
    for (size_t index = 0; index < control->active_image_count; ++index) {
        const arena_active_image *image = &control->active_images[index];
        clear_except_exec((uintptr_t)image->base, (size_t)image->size, image->exec_ranges, image->exec_count);
    }
    control->active_image_count = 0;
    reset_map(&control->data);
    reset_map(&control->files);
}

bool arena_claim(uintptr_t address, size_t size) {
    if (!size) {
        return false;
    }
    uintptr_t start = address & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1);
    size_t span = size + (address - start);
    size_t length = DARWIN_PAGE_ROUND(span);
    if (span < size || length < span) {
        return false;
    }
    if (arena_image_overlaps(start, length)) {
        worker_taint();
        return false;
    }
    arena_page_map *map = map_for(start, length);
    if (!map) {
        return false;
    }
    arena_lock();
    mark(map, page_index(map, start), length / DARWIN_PAGE_SIZE, true);
    arena_unlock();
    return true;
}

void *arena_mmap_host(void *hint, size_t size, int protection, int flags, int fd, off_t offset) {
    uintptr_t address = (uintptr_t)hint;
    size_t length = DARWIN_PAGE_ROUND(size);
    if (!size || length < size) {
        errno = size ? ENOMEM : EINVAL;
        return MAP_FAILED;
    }
    bool fixed = (flags & MAP_FIXED) != 0;
    if (!fixed) {
        address &= ~(uintptr_t)(DARWIN_PAGE_SIZE - 1);
    } else if (arena_image_overlaps(address, length)) {
        worker_taint();
        if (arena_image_range(address, length)) {
            return mmap((void *)address, size, protection, flags, fd, offset);
        }
        errno = ENOMEM;
        return MAP_FAILED;
    }
    arena_page_map *map = map_for(address, length);
    if (fixed && !map) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    if ((protection & PROT_EXEC) != 0) {
        worker_taint();
    }
    arena_lock();
    size_t count = length / DARWIN_PAGE_SIZE;
    size_t page = map ? page_index(map, address) : 0;
    if (map && (fixed || next_page(map, page, page + count, true) == page + count)) {
        mark(map, page, count, true);
    } else {
        address = 0;
        if (!(flags & MAP_ANON) && arena_files) {
            map = &worker_control->files;
            address = allocate(map, length, DARWIN_PAGE_SIZE);
        }
        if (!address) {
            map = &worker_control->data;
            address = allocate(map, length, DARWIN_PAGE_SIZE);
        }
    }
    void *result = MAP_FAILED;
    if (!address) {
        errno = ENOMEM;
    } else {
        result = mmap((void *)address, size, protection, flags | MAP_FIXED, fd, offset);
        if (result == MAP_FAILED && !fixed) {
            int error = errno;
            release(map, address, length);
            errno = error;
        }
    }
    arena_unlock();
    return result;
}

void *arena_mmap(void *hint, size_t size, int protection, int flags, int fd, off_t offset) {
    if (!(flags & MAP_ANON) && fd >= 0 && darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_mmap(hint, size, protection, flags, fd, offset);
    }
    return arena_mmap_host(hint, size, protection, flags, fd, offset);
}

void *arena_mmap_aligned(size_t size, size_t alignment, int protection, int flags) {
    size_t length = DARWIN_PAGE_ROUND(size);
    if ((protection & PROT_EXEC) != 0) {
        worker_taint();
    }
    arena_lock();
    arena_page_map *map = &worker_control->data;
    uintptr_t address = length >= size && length ? allocate(map, length, alignment) : 0;
    void *result = MAP_FAILED;
    if (address) {
        result = mmap((void *)address, length, protection, flags | MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        if (result == MAP_FAILED) {
            release(map, address, length);
        }
    }
    arena_unlock();
    if (result == MAP_FAILED) {
        errno = ENOMEM;
    }
    return result;
}

int arena_munmap(void *start, size_t size) {
    uintptr_t address = (uintptr_t)start;
    size_t length = DARWIN_PAGE_ROUND(size);
    if (!size || address % DARWIN_PAGE_SIZE || length < size) {
        errno = EINVAL;
        return -1;
    }
    darwin_vfd_munmap(start, size);
    if (!arena_contains(start) && !arena_file_range(address, 1)) {
        return munmap(start, size);
    }
    if (arena_image_overlaps(address, length)) {
        worker_taint();
        if (arena_image_range(address, length)) {
            return clear_range(address, length) ? 0 : -1;
        }
        errno = EINVAL;
        return -1;
    }
    arena_page_map *map = map_for(address, length);
    if (!map) {
        errno = EINVAL;
        return -1;
    }
    arena_lock();
    release(map, address, length);
    arena_unlock();
    return 0;
}

static bool region_empty(mach_vm_address_t address) {
    mach_vm_size_t size;
    vm_region_extended_info_data_t info;
    mach_msg_type_number_t count = VM_REGION_EXTENDED_INFO_COUNT;
    mach_port_t object;
    return mach_vm_region(mach_task_self(), &address, &size, VM_REGION_EXTENDED_INFO, (vm_region_info_t)&info, &count,
                          &object) == KERN_SUCCESS &&
           !info.pages_resident && !info.pages_swapped_out && !info.external_pager;
}

static void enumerate(uint64_t start, uint64_t end, void (^visit)(const arena_region *)) {
    for (mach_vm_address_t address = start; address < end;) {
        mach_vm_size_t size;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object;
        if (mach_vm_region(mach_task_self(), &address, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count,
                           &object) != KERN_SUCCESS ||
            address >= end) {
            return;
        }
        uint64_t limit = address + size < end ? address + size : end;
        uint64_t first = address > start ? address : start;
        arena_region region = {
            .address = first,
            .size = limit - first,
            .protection = info.protection,
            .max_protection = info.max_protection,
            .inheritance = info.inheritance,
            .empty = info.protection == VM_PROT_NONE && region_empty(address),
        };
        visit(&region);
        address = limit;
    }
}

static void enumerate_map(const arena_page_map *map, void (^visit)(const arena_region *)) {
    size_t end = map->high_water;
    for (size_t page = next_page(map, 0, end, true); page < end;) {
        size_t limit = next_page(map, page, end, false);
        enumerate(map->base + page * DARWIN_PAGE_SIZE, map->base + limit * DARWIN_PAGE_SIZE, visit);
        page = next_page(map, limit, end, true);
    }
}

void arena_enumerate(void (^visit)(const arena_region *region)) {
    enumerate(ARENA_VARIABLES, ARENA_PROGRAM, visit);
    const worker_state *control = worker_control;
    for (size_t index = 0; index < control->active_image_count; ++index) {
        const arena_active_image *image = &control->active_images[index];
        enumerate(image->base, image->base + image->size, visit);
    }
    enumerate_map(&control->data, visit);
    enumerate_map(&control->files, visit);
}
