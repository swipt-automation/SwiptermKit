#include "worker/arena.h"

#include "runner/filesystem/vfd.h"
#include "shared/allocation.h"
#include "shared/descriptors.h"
#include "shared/gate.h"
#include "shared/host_call.h"
#include "shared/lock.h"
#include "shared/log.h"
#include "shared/mach_vm_compat.h"
#include "shared/region.h"
#include "worker/code.h"
#include "worker/control.h"

#include <errno.h>
#include <os/lock.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern int fileport_makeport(int fd, mach_port_t *port);
extern int fileport_makefd(mach_port_t port);

uintptr_t arena_base;
DARWIN_UNGATED(arena_base)
size_t arena_size;
DARWIN_UNGATED(arena_size)
uintptr_t arena_data;
DARWIN_UNGATED(arena_data)
uintptr_t arena_files;

static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;

static_assert(((ARENA_SIZE_EXTENDED - ARENA_DATA_OFFSET_EXTENDED) / DARWIN_PAGE_SIZE) <=
              sizeof(worker_control->pages) * 8);
static_assert(((ARENA_SIZE - ARENA_DATA_OFFSET) / DARWIN_PAGE_SIZE) <= sizeof(worker_control->pages) * 8);
static_assert(ARENA_DATA_OFFSET % HEAP_CHUNK_SIZE == 0);
static_assert(ARENA_DATA_OFFSET_EXTENDED % HEAP_CHUNK_SIZE == 0);

// An image whose code this process has mapped, whether the program uses it or not.
typedef struct {
    uint64_t image_id;
    uint64_t base;
    uint64_t size;
    bool has_source_key;
    arena_source_key source_key;
    mach_port_t port;
} known_image;

static known_image *known_images;
static size_t known_image_count;
static size_t known_image_capacity;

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
DARWIN_ENTRY(arena_init)

void arena_lock(void) {
    os_unfair_lock_lock(&lock);
}

void arena_unlock(void) {
    os_unfair_lock_unlock(&lock);
}

static bool clear_range(uintptr_t address, size_t size) {
    if (!size) {
        return true;
    }
    return mmap((void *)address, size, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != MAP_FAILED;
}

void arena_clear(uintptr_t address, size_t size) {
    if (!clear_range(address, size)) {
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

static bool source_key_equal(const arena_source_key *left, const arena_source_key *right) {
    return left->dev == right->dev && left->ino == right->ino && left->file_size == right->file_size &&
           left->mtime_sec == right->mtime_sec && left->mtime_nsec == right->mtime_nsec &&
           left->ctime_sec == right->ctime_sec && left->ctime_nsec == right->ctime_nsec &&
           left->slice_offset == right->slice_offset && left->slice_size == right->slice_size;
}

static known_image *find_known(uint64_t image_id) {
    for (size_t index = 0; index < known_image_count; ++index) {
        if (known_images[index].image_id == image_id) {
            return &known_images[index];
        }
    }
    return nullptr;
}

// Takes over the port.
static int add_known(known_image image) {
    if (known_image_count == known_image_capacity) {
        size_t capacity = known_image_capacity ? known_image_capacity * 2 : 64;
        known_image *grown = process_realloc(known_images, capacity * sizeof(*grown));
        if (!grown) {
            mach_port_deallocate(mach_task_self(), image.port);
            return ENOMEM;
        }
        known_images = grown;
        known_image_capacity = capacity;
    }
    known_images[known_image_count++] = image;
    return 0;
}

static bool is_original(uint64_t base, uint64_t size) {
    const vm_prot_t code_protection = VM_PROT_READ | VM_PROT_EXECUTE;
    for (const code_range *code = code_find(base); code < code_end() && code->address < base + size; ++code) {
        if (code->kind != CODE_FILE || code->modified || (code_protection & ~code->max_protection)) {
            return false;
        }
    }
    return true;
}

static bool can_activate(uint64_t base, uint64_t size, bool known) {
    const worker_state *control = worker_control;
    if (control->active_image_count == ARENA_ACTIVE_IMAGES) {
        return false;
    }
    for (size_t index = 0; index < control->active_image_count; ++index) {
        const arena_active_image *image = &control->active_images[index];
        if (image->base < base + size && base < image->base + image->size) {
            return false;
        }
    }
    return known ? is_original(base, size) : !code_overlaps(base, size);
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

// The kernel keeps what the program gives back, but nothing may use it before the program gets it again.
static bool take_back(uintptr_t address, size_t size) {
    code_range *code = code_split(address, size);
    for (; code < code_end() && code->address < address + size; ++code) {
        if (!code->used) {
            continue;
        }
        if (mach_vm_protect(mach_task_self(), code->address, code->size, false, VM_PROT_NONE) != KERN_SUCCESS) {
            return false;
        }
        code->protection = VM_PROT_NONE;
    }
    code_release(address, size);
    return true;
}

// Clears what lies between code, which stays for its next use, and has allocate() find it again unless `map` is null.
static bool release(arena_page_map *map, uintptr_t address, size_t size) {
    if (!take_back(address, size)) {
        return false;
    }
    uintptr_t end = address + size;
    for (const code_range *code = code_find(address); address < end; ++code) {
        bool found = code < code_end() && code->address < end;
        uintptr_t limit = found ? code->address : end;
        if (limit > address) {
            if (!clear_range(address, limit - address)) {
                return false;
            }
            if (map) {
                mark(map, page_index(map, address), (limit - address) / DARWIN_PAGE_SIZE, false);
            }
        }
        address = found ? code->address + code->size : end;
    }
    return true;
}

static void release_or_exit(arena_page_map *map, uintptr_t address, size_t size) {
    if (!release(map, address, size)) {
        worker_taint();
        (_exit)(0);
    }
}

bool arena_find_cached_by_source(const arena_source_key *key, arena_cached_image *out) {
    arena_lock();
    bool found = false;
    for (size_t index = 0; !found && index < known_image_count; ++index) {
        const known_image *item = &known_images[index];
        if (item->has_source_key && source_key_equal(&item->source_key, key) &&
            can_activate(item->base, item->size, true)) {
            *out = (arena_cached_image){.image_id = item->image_id, .base = item->base, .size = item->size};
            found = true;
        }
    }
    arena_unlock();
    return found;
}
DARWIN_ENTRY(arena_find_cached_by_source)

arena_slot_state arena_check_slot(uint64_t image_id, uintptr_t base, size_t size, const arena_source_key *key) {
    arena_lock();
    known_image *item = find_known(image_id);
    bool usable = (!item || (item->base == base && item->size == size)) && can_activate(base, size, item != nullptr);
    if (usable && item) {
        item->source_key = *key;
        item->has_source_key = true;
    }
    arena_unlock();
    return !usable ? ARENA_SLOT_TAKEN : item ? ARENA_SLOT_KNOWN : ARENA_SLOT_NEW;
}
DARWIN_ENTRY(arena_check_slot)

int arena_begin_image(uint64_t image_id, uintptr_t base, size_t size) {
    arena_active_image entry = {.image_id = image_id, .base = base, .size = size};
    arena_lock();
    int error = insert_active_image(&entry);
    arena_unlock();
    return error;
}
DARWIN_ENTRY(arena_begin_image)

int arena_activate_cached_image(uint64_t image_id) {
    arena_lock();
    const known_image *item = find_known(image_id);
    int error =
        insert_active_image(&(arena_active_image){.image_id = item->image_id, .base = item->base, .size = item->size});
    code_range *code = code_find(item->base);
    for (; !error && code < code_end() && code->address < item->base + item->size; ++code) {
        const int protection = PROT_READ | PROT_EXEC;
        if (code->protection != protection && mprotect((void *)code->address, code->size, protection) != 0) {
            error = errno;
            break;
        }
        code->protection = protection;
        code->used = true;
    }
    arena_unlock();
    return error;
}
DARWIN_ENTRY(arena_activate_cached_image)

int arena_map_image_data(void *address, size_t size, int protection, int fd, off_t offset) {
    return mmap(address, size, protection, MAP_PRIVATE | MAP_FIXED, fd, offset) == MAP_FAILED ? errno : 0;
}
DARWIN_ENTRY(arena_map_image_data)

// Lowers what the kernel allows at most to `maximum`, which becomes less where it allows less already.
static int limit_code(uint64_t address, uint64_t size, vm_prot_t *maximum) {
    darwin_region region;
    if (darwin_region_at(address, &region) != KERN_SUCCESS) {
        return ENOMEM;
    }
    vm_prot_t highest = region.info.max_protection & VM_PROT_ALL;
    *maximum &= highest;
    return *maximum == highest || mach_vm_protect(mach_task_self(), address, size, true, *maximum) == KERN_SUCCESS
               ? 0
               : EACCES;
}

int arena_map_code(void *address, size_t size, int protection, vm_prot_t maximum, int fd, off_t offset) {
    code_range code = {.address = (uintptr_t)address,
                       .size = DARWIN_PAGE_ROUND(size),
                       .kind = CODE_FILE,
                       .used = true,
                       .protection = (uint8_t)protection,
                       .offset = offset};
    if (fileport_makeport(fd, &code.port) != 0) {
        return errno;
    }
    if (!arena_image_range(code.address, code.size)) {
        worker_taint();
    }
    arena_lock();
    int error = 0;
    if (code_overlaps(code.address, code.size)) {
        error = ENOMEM;
    } else if (mmap(address, size, protection, MAP_PRIVATE | MAP_FIXED, fd, offset) == MAP_FAILED) {
        error = errno;
    } else {
        error = limit_code(code.address, code.size, &maximum);
        code.max_protection = (uint8_t)maximum;
        code.protection &= code.max_protection;
        code_add(code);
        code.port = MACH_PORT_NULL;
        if (arena_image_range(code.address, code.size) && !arena_active_image_at(code.address)) {
            worker_control->custom_image_mappings = true;
        }
    }
    arena_unlock();
    if (code.port) {
        mach_port_deallocate(mach_task_self(), code.port);
    }
    return error;
}
DARWIN_ENTRY(arena_map_code)

kern_return_t arena_protect_code(uintptr_t address, size_t size, bool set_maximum, vm_prot_t protection) {
    worker_taint();
    arena_lock();
    kern_return_t result = KERN_SUCCESS;
    code_range part;
    for (uintptr_t cursor = address; result == KERN_SUCCESS && code_part(&cursor, address + size, &part);) {
        result = code_check(&part, set_maximum, protection);
    }
    if (result == KERN_SUCCESS) {
        result = mach_vm_protect(mach_task_self(), address, size, set_maximum, protection);
    }
    if (result == KERN_SUCCESS) {
        code_range *code = code_split(address, size);
        for (; code < code_end() && code->address < address + size; ++code) {
            if (set_maximum) {
                code->max_protection = protection & VM_PROT_ALL;
                code->protection &= code->max_protection;
                continue;
            }
            code->protection = protection & VM_PROT_ALL;
            code->modified |= (protection & VM_PROT_WRITE) != 0;
            if (protection & VM_PROT_COPY) {
                code->max_protection = VM_PROT_ALL;
            }
        }
        code_join(address, size);
    }
    arena_unlock();
    return result;
}

void arena_copy_code(uintptr_t source, size_t size, uintptr_t target) {
    uintptr_t start = source & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1);
    arena_lock();
    code_copy(start, DARWIN_PAGE_ROUND(source + size - start), target & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1));
    arena_unlock();
}

int arena_commit_image(uint64_t image_id, const arena_source_key *key, int fd) {
    known_image image = {.image_id = image_id, .has_source_key = true, .source_key = *key};
    if (fileport_makeport(fd, &image.port) != 0) {
        return errno;
    }
    arena_lock();
    const worker_state *control = worker_control;
    for (size_t index = 0; index < control->active_image_count; ++index) {
        if (control->active_images[index].image_id == image_id) {
            image.base = control->active_images[index].base;
            image.size = control->active_images[index].size;
        }
    }
    int error = add_known(image);
    arena_unlock();
    return error;
}
DARWIN_ENTRY(arena_commit_image)

int arena_dup_cached_fd(uint64_t image_id) {
    arena_lock();
    int fd = HOST_CALL(fileport_makefd(find_known(image_id)->port));
    arena_unlock();
    return darwin_fd_private(fd);
}
DARWIN_ENTRY(arena_dup_cached_fd)

void arena_release_image(uintptr_t base, size_t size) {
    arena_lock();
    worker_state *control = worker_control;
    for (size_t index = 0; index < control->active_image_count; ++index) {
        if (control->active_images[index].base == base) {
            arena_active_image image = control->active_images[index];
            memmove(&control->active_images[index], &control->active_images[index + 1],
                    (control->active_image_count - index - 1) * sizeof(*control->active_images));
            --control->active_image_count;
            release_or_exit(nullptr, image.base, image.size);
            arena_unlock();
            return;
        }
    }
    arena_unlock();
    arena_munmap((void *)base, size);
}
DARWIN_ENTRY(arena_release_image)

const arena_active_image *arena_active_image_at(uint64_t address) {
    const worker_state *control = worker_control;
    for (size_t index = 0; index < control->active_image_count; ++index) {
        const arena_active_image *image = &control->active_images[index];
        if (address - image->base < image->size) {
            return image;
        }
    }
    return nullptr;
}

bool arena_image_complete(const arena_active_image *image) {
    if (!find_known(image->image_id) || !is_original(image->base, image->size)) {
        return false;
    }
    for (const code_range *code = code_find(image->base);
         code < code_end() && code->address < image->base + image->size; ++code) {
        if (!code->used) {
            return false;
        }
    }
    return true;
}

bool arena_has_code(uint64_t address, uint64_t size) {
    arena_lock();
    bool found = code_overlaps(address, size);
    arena_unlock();
    return found;
}
DARWIN_ENTRY(arena_has_code)

static int restore_known(const fork_region *region) {
    uint64_t end = region->address + region->size;
    code_range *code = code_split(region->address, region->size);
    uint64_t address = region->address;
    int error = 0;
    for (; !error && address < end; ++code) {
        vm_prot_t maximum = region->max_protection;
        if (code == code_end() || code->address != address || code->kind != CODE_FILE || code->modified ||
            (region->protection & ~code->max_protection)) {
            error = EEXIST;
        } else if (code->protection != region->protection &&
                   mprotect((void *)code->address, code->size, region->protection) != 0) {
            error = errno;
        } else if (code->max_protection != maximum && limit_code(code->address, code->size, &maximum) != 0) {
            error = EACCES;
        } else {
            code->protection = (uint8_t)region->protection;
            code->max_protection = (uint8_t)maximum;
            code->used = true;
            address += code->size;
        }
    }
    code_join(region->address, region->size);
    return error;
}

static int restore_new(const fork_region *region, mach_port_t port) {
    int fd = fileport_makefd(port);
    if (fd < 0) {
        return errno;
    }
    int error = 0;
    vm_prot_t maximum = region->max_protection;
    if (mmap((void *)region->address, region->size, region->protection, MAP_PRIVATE | MAP_FIXED, fd,
             (off_t)region->offset) == MAP_FAILED) {
        error = errno;
    } else if (mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, 1) != KERN_SUCCESS) {
        error = EAGAIN;
    } else {
        error = limit_code(region->address, region->size, &maximum);
        code_add((code_range){.address = region->address,
                              .size = region->size,
                              .kind = CODE_FILE,
                              .used = true,
                              .protection = (uint8_t)region->protection,
                              .max_protection = (uint8_t)maximum,
                              .port = port,
                              .offset = (int64_t)region->offset});
    }
    close(fd);
    return error;
}

int arena_restore_code(const fork_region *region, mach_port_t port, char **error_message) {
    arena_lock();
    const known_image *known = region->image_id ? find_known(region->image_id) : nullptr;
    int error = !code_overlaps(region->address, region->size) ? restore_new(region, port)
                : known                                       ? restore_known(region)
                                                              : EEXIST;
    if (!error && region->complete && !known) {
        error =
            mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS
                ? add_known((known_image){
                      .image_id = region->image_id, .base = region->slot_base, .size = region->slot_size, .port = port})
                : EAGAIN;
    }
    arena_unlock();
    if (error) {
        char description[DARWIN_ERROR_MAX];
        strerror_r(error, description, sizeof(description));
        darwin_set_error(error_message, "map code at 0x%llx size 0x%llx offset 0x%llx (prot 0x%x): %s (%d)",
                         region->address, region->size, region->offset, (unsigned)region->protection, description,
                         error);
    }
    return error;
}
DARWIN_ENTRY(arena_restore_code)

int arena_restore_jit(const fork_region *region) {
    arena_lock();
    int error = code_overlaps(region->address, region->size) ? EEXIST : 0;
    if (!error) {
        code_add((code_range){.address = region->address,
                              .size = region->size,
                              .kind = CODE_JIT,
                              .used = true,
                              .protection = (uint8_t)region->protection,
                              .max_protection = region->max_protection,
                              .start = region->start,
                              .map_jit = region->map_jit});
    }
    arena_unlock();
    return error;
}
DARWIN_ENTRY(arena_restore_jit)

static void reset_map(arena_page_map *map) {
    if (map->high_water) {
        uintptr_t end = map->base + map->high_water * DARWIN_PAGE_SIZE;
        release_or_exit(map, map->base, end - map->base);
        map->cursor = 0;
        map->high_water = 0;
        for (const code_range *code = code_find(map->base); code < code_end() && code->address < end; ++code) {
            map->high_water = page_index(map, code->address + code->size);
        }
    }
}

void arena_reset(void) {
    worker_state *control = worker_control;
    for (size_t index = 0; index < control->active_image_count; ++index) {
        const arena_active_image *image = &control->active_images[index];
        release_or_exit(nullptr, image->base, image->size);
    }
    control->active_image_count = 0;
    control->custom_image_mappings = false;
    reset_map(&control->data);
    reset_map(&control->files);
}
DARWIN_ENTRY(arena_reset)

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
        arena_lock();
        worker_control->custom_image_mappings = true;
        arena_unlock();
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

void *arena_mmap_host(void *hint, size_t size, int protection, int flags, int fd, off_t offset, bool file) {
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
        void *result = MAP_FAILED;
        errno = ENOMEM;
        arena_lock();
        if (arena_image_range(address, length) && !code_overlaps(address, length)) {
            worker_control->custom_image_mappings = true;
            result = mmap((void *)address, size, protection, flags, fd, offset);
        }
        arena_unlock();
        return result;
    }
    arena_page_map *map = map_for(address, length);
    if (fixed && !map) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    arena_lock();
    if (fixed && code_overlaps(address, length)) {
        arena_unlock();
        errno = ENOMEM;
        return MAP_FAILED;
    }
    arena_page_map *target = file && arena_files ? &worker_control->files : &worker_control->data;
    size_t count = length / DARWIN_PAGE_SIZE;
    size_t page = map ? page_index(map, address) : 0;
    if (fixed || (map == target && next_page(map, page, page + count, true) == page + count)) {
        mark(map, page, count, true);
    } else {
        map = target;
        address = allocate(map, length, DARWIN_PAGE_SIZE);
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
    return darwin_vfd_map_host(hint, size, protection, flags, fd, offset);
}
DARWIN_ENTRY(arena_mmap)

void *arena_mmap_aligned(size_t size, size_t alignment, int protection, int flags) {
    size_t length = DARWIN_PAGE_ROUND(size);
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
DARWIN_ENTRY(arena_mmap_aligned)

void arena_unmap_heap(void *address, size_t size) {
    arena_lock();
    release_or_exit(&worker_control->data, (uintptr_t)address, size);
    arena_unlock();
}

int arena_munmap(void *start, size_t size) {
    uintptr_t address = (uintptr_t)start;
    size_t length = DARWIN_PAGE_ROUND(size);
    if (!size || address % DARWIN_PAGE_SIZE || length < size) {
        errno = EINVAL;
        return -1;
    }
    if (!arena_contains(start) && !arena_file_range(address, 1)) {
        return munmap(start, size);
    }
    arena_page_map *map = nullptr;
    if (arena_image_overlaps(address, length)) {
        worker_taint();
        if (!arena_image_range(address, length)) {
            errno = EINVAL;
            return -1;
        }
    } else if (!(map = map_for(address, length))) {
        errno = EINVAL;
        return -1;
    }
    return darwin_vfd_unmap(address, length,
                            ^bool {
                                arena_lock();
                                bool released = release(map, address, length);
                                arena_unlock();
                                return released;
                            })
               ? 0
               : -1;
}
DARWIN_ENTRY(arena_munmap)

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
    if (control->custom_image_mappings) {
        enumerate(ARENA_PROGRAM, arena_data, visit);
    } else {
        for (size_t index = 0; index < control->active_image_count; ++index) {
            const arena_active_image *image = &control->active_images[index];
            enumerate(image->base, image->base + image->size, visit);
        }
    }
    enumerate_map(&control->data, visit);
    enumerate_map(&control->files, visit);
}
