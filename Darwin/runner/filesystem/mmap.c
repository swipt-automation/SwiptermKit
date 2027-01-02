#include "runner/filesystem/vfd.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/resolve.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/fs_client.h"
#include "shared/host_call.h"
#include "shared/mach_vm_compat.h"
#include "shared/region.h"
#ifdef DARWIN_WORKER
#include "worker/arena.h"
#undef mmap
#undef munmap
#endif

#include <errno.h>
#include <fcntl.h>
#include <os/lock.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <unistd.h>

#include "shared/kernel_errno.h"

enum : size_t {
    // Smaller mappings are read into memory.
    DIRECT_MIN = 256u << 10,
    FAULT_PAGES = (1u << 20) / DARWIN_PAGE_SIZE,
    EXTENTS_STEP = 1024,
    MMAP_INLINE_ENTRIES = 128,
};

// What the server has for an mmap. Parts of a mapping that was split share it.
typedef struct vfd_mapping {
    struct vfd_mapping *next_unused;
    size_t uses;
    // Unlike a client, it stays valid in a fork of a program that another worker runs.
    dev_t device;
    apfs_ino_t ino;
    uint64_t id;
    bool writable;
    bool shared;
    // Whether the program was ever allowed to write to it, which the server knows.
    bool opened;
    int image_fd;
    uintptr_t address;
    uint64_t offset;
    size_t pin_count;
    apfs_extent *pins;
} vfd_mapping;

typedef struct {
    uintptr_t start;
    size_t length;
    vfd_mapping *mapping;
    int protection;
    int maximum;
} vfd_mmap_entry;

// A range of pages, by their numbers.
typedef struct {
    uintptr_t start;
    uintptr_t end;
} vfd_pages;

static os_unfair_lock mmap_lock = OS_UNFAIR_LOCK_INIT;
static vfd_mmap_entry mmap_inline[MMAP_INLINE_ENTRIES];
static vfd_mmap_entry *mmap_ext;
static size_t mmap_ext_cap;

static vfd_pages entry_pages(const vfd_mmap_entry *entry) {
    uintptr_t start = entry->start / DARWIN_PAGE_SIZE;
    return (vfd_pages){start, start + entry->length / DARWIN_PAGE_SIZE};
}

static vfd_mmap_entry *entry_at_locked(size_t index) {
    return index < MMAP_INLINE_ENTRIES                  ? &mmap_inline[index]
           : index - MMAP_INLINE_ENTRIES < mmap_ext_cap ? &mmap_ext[index - MMAP_INLINE_ENTRIES]
                                                        : nullptr;
}

static bool entry_add_locked(vfd_mmap_entry value) {
    size_t index = 0;
    vfd_mmap_entry *entry;
    while ((entry = entry_at_locked(index)) != nullptr && entry->mapping != nullptr) {
        ++index;
    }
    if (entry == nullptr) {
        size_t next = mmap_ext_cap ? mmap_ext_cap * 2 : 128;
        vfd_mmap_entry *grown;
        HOST_CALL((grown = runtime_realloc(mmap_ext, next * sizeof(*grown))) ? 0 : -1);
        if (grown == nullptr) {
            return false;
        }
        memset(grown + mmap_ext_cap, 0, (next - mmap_ext_cap) * sizeof(*grown));
        mmap_ext = grown;
        mmap_ext_cap = next;
        entry = entry_at_locked(index);
    }
    *entry = value;
    ++value.mapping->uses;
    return true;
}

static vfd_mapping *mapping_create(fs_client *client, apfs_ino_t ino) {
    vfd_mapping *mapping;
    HOST_CALL((mapping = runtime_calloc(1, sizeof(*mapping))) ? 0 : -1);
    if (mapping != nullptr) {
        mapping->device = fs_client_device(client);
        mapping->ino = ino;
    }
    return mapping;
}

// Nothing may be mapped any more.
static void mapping_destroy(vfd_mapping *mapping) {
    fs_client *client = fs_client_of(mapping->device);
    fs_map_slot slot;
    if (mapping->id != 0 && fs_client_map_begin(client, false, &slot) == 0) {
        fs_client_unmap(slot, mapping->id);
        fs_client_map_end(slot);
    }
    HOST_CALL((runtime_free(mapping->pins), 0));
    HOST_CALL((runtime_free(mapping), 0));
}

static void unmap_and_unlock(uintptr_t start, uintptr_t end);

static void destroy_unused(vfd_mapping *unused) {
    while (unused != nullptr) {
        vfd_mapping *mapping = unused;
        unused = mapping->next_unused;
        mapping_destroy(mapping);
    }
}

static int map_host(void *address, size_t size, int protection, int flags, int fd, off_t offset, bool file,
                    void **out) {
    if (flags & MAP_FIXED) {
        os_unfair_lock_lock(&mmap_lock);
    }
#ifdef DARWIN_WORKER
    int result =
        HOST_CALL((*out = arena_mmap_host(address, size, protection, flags, fd, offset, file)) == MAP_FAILED ? -1 : 0);
#else
    (void)file;
    int result = HOST_CALL((*out = mmap(address, size, protection, flags, fd, offset)) == MAP_FAILED ? -1 : 0);
#endif
    if (flags & MAP_FIXED) {
        uintptr_t start = (uintptr_t)*out;
        if (result) {
            os_unfair_lock_unlock(&mmap_lock);
        } else {
            unmap_and_unlock(start, start + DARWIN_PAGE_ROUND(size));
        }
    }
    return result;
}

int darwin_map_host(void *address, size_t size, int protection, int flags, int fd, off_t offset, void **out) {
    return map_host(address, size, protection, flags, fd, offset, !(flags & MAP_ANON), out);
}

int darwin_reserve_file(void *address, size_t size, int protection, int flags, void **out) {
    return map_host(address, size, protection, MAP_PRIVATE | MAP_ANON | (flags & MAP_FIXED), -1, 0, true, out);
}

static bool entry_add(void *start, size_t length, int protection, vfd_mapping *mapping) {
    os_unfair_lock_lock(&mmap_lock);
    bool added = entry_add_locked((vfd_mmap_entry){.start = (uintptr_t)start,
                                                   .length = length,
                                                   .mapping = mapping,
                                                   .protection = protection,
                                                   .maximum = mapping->writable ? VM_PROT_DEFAULT : VM_PROT_READ});
    os_unfair_lock_unlock(&mmap_lock);
    return added;
}

static int read_data(const darwin_vfd_file *file, uint8_t *target, size_t size, uint64_t offset) {
    for (size_t done = 0; done < size;) {
        fs_io io = fs_client_pread(file->client, file->ino, file->ofd_id, target + done, size - done, offset + done);
        if (io.error != 0) {
            return io.error;
        }
        if (io.done == 0) {
            break;
        }
        done += io.done;
    }
    return 0;
}

// Leaves holes in large ranges out, which then take no memory.
static int read_file(const darwin_vfd_file *file, uint8_t *target, size_t size, uint64_t offset) {
    if (size < DIRECT_MIN) {
        return read_data(file, target, size, offset);
    }
    const uint64_t end = offset + size;
    for (uint64_t start = offset, hole; start < end; start = hole) {
        int err = fs_client_seek_data_hole(file->client, file->ino, start, false, &start);
        if (err == 0 && start < end) {
            err = fs_client_seek_data_hole(file->client, file->ino, start, true, &hole);
        }
        if (err != 0 || start >= end) {
            return err == -ENXIO ? 0 : err;
        }
        int error = read_data(file, target + (start - offset), (size_t)(MIN(hole, end) - start), start);
        if (error != 0) {
            return error;
        }
    }
    return 0;
}

// Fills the first `size` bytes at `base` from `offset` of the file: maps what `mapping` has, and reads the rest.
static int fill_private(uint8_t *base, size_t size, uint64_t offset, const vfd_mapping *mapping,
                        const darwin_vfd_file *file) {
    int fd;
    int error = fs_client_image_fd(file->client, false, &fd);
    if (error) {
        return error;
    }
    size_t done = 0;
    for (size_t i = 0; i < mapping->pin_count; ++i) {
        const apfs_extent *extent = &mapping->pins[i];
        size_t start = (size_t)(extent->logical_offset - offset);
        error = read_file(file, base + done, start - done, offset + done);
        if (error) {
            return error;
        }
        off_t physical = (off_t)(extent->phys_block * APFS_BLOCK_SIZE);
        error = HOST_CALL(mmap(base + start, extent->length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd,
                               physical) == MAP_FAILED
                              ? -1
                              : 0);
        if (error) {
            return error;
        }
        done = start + extent->length;
    }
    return read_file(file, base + done, size - done, offset + done);
}

static int map_extents(fs_map_slot slot, vfd_mapping *mapping, apfs_map_request request) {
    while (request.start < request.end) {
        size_t capacity = MIN(EXTENTS_STEP, request.end - request.start);
        const apfs_extent *extents;
        apfs_map_batch batch;
        int err = fs_client_map_extents(slot, mapping->id, request, capacity, &extents, &batch);
        if (err) {
            return err;
        }
        if (batch.count > 0) {
            apfs_extent *pins;
            size_t size = (mapping->pin_count + batch.count) * sizeof(*pins);
            HOST_CALL((pins = runtime_realloc(mapping->pins, size)) ? 0 : -1);
            if (!pins) {
                return -ENOMEM;
            }
            mapping->pins = pins;
            memcpy(pins + mapping->pin_count, extents, batch.count * sizeof(*pins));
            mapping->pin_count += batch.count;
        }
        if (batch.done) {
            break;
        }
        request.start = batch.next;
    }
    return 0;
}

static int map_private(void *address, size_t size, size_t length, int protection, int flags,
                       const darwin_vfd_file *file, uint64_t file_size, uint64_t offset, void **out) {
    fs_client *client = file->client;
    size_t used = offset < file_size ? (size_t)MIN((uint64_t)size, file_size - offset) : 0;
    vfd_mapping *mapping = mapping_create(client, file->ino);
    if (!mapping) {
        return -ENOMEM;
    }
    int error = 0;
    if (used >= DIRECT_MIN) {
        fs_map_slot slot;
        error = fs_client_map_begin(client, false, &slot);
        if (!error) {
            // What is left of the last page is read.
            uint64_t start = offset / DARWIN_PAGE_SIZE;
            uint64_t end = start + used / DARWIN_PAGE_SIZE;
            error = fs_client_map(slot, file->ino, false, false, &mapping->id)
                        ?: map_extents(slot, mapping,
                                       (apfs_map_request){.start = start, .end = end, .kind = APFS_MAP_PRIVATE});
            fs_client_map_end(slot);
        }
    }
    void *base = MAP_FAILED;
    if (!error) {
        error = darwin_reserve_file(address, length, PROT_READ | PROT_WRITE, flags, &base)
                    ?: fill_private(base, used, offset, mapping, file);
    }
    if (!error && protection != (PROT_READ | PROT_WRITE)) {
        error = HOST_CALL(mprotect(base, length, protection));
    }
    if (!error && mapping->pin_count > 0 && !entry_add(base, length, protection, mapping)) {
        error = -ENOMEM;
    }
    if (error) {
        if (base != MAP_FAILED) {
            darwin_fd_unmap(base, length);
        }
        mapping_destroy(mapping);
        return error;
    }
    // Everything was read, so that nothing of the file is mapped.
    if (mapping->pin_count == 0) {
        mapping_destroy(mapping);
    }
    *out = base;
    return 0;
}

static uintptr_t pin_address(const vfd_mapping *mapping, const apfs_extent *pin) {
    return mapping->address + (pin->logical_offset - mapping->offset);
}

static int map_pin(const vfd_mmap_entry *entry, const apfs_extent *pin) {
    const vfd_mapping *mapping = entry->mapping;
    uintptr_t first = pin_address(mapping, pin);
    uintptr_t start = MAX(first, entry->start);
    uintptr_t end = MIN(first + pin->length, entry->start + entry->length);
    if (start >= end) {
        return 0;
    }
    off_t physical = (off_t)(pin->phys_block * APFS_BLOCK_SIZE + (start - first));
    int error = HOST_CALL(mmap((void *)start, end - start, entry->protection, MAP_SHARED | MAP_FIXED, mapping->image_fd,
                               physical) == MAP_FAILED
                              ? -1
                              : 0);
    if (error) {
        return error;
    }
    if (entry->maximum != (mapping->writable ? VM_PROT_DEFAULT : VM_PROT_READ) &&
        mach_vm_protect(mach_task_self(), start, end - start, true, entry->maximum) != KERN_SUCCESS) {
        HOST_CALL(mmap((void *)start, end - start, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED
                      ? -1
                      : 0);
        return -EACCES;
    }
    return 0;
}

static int map_shared(void *address, size_t length, int protection, int flags, bool writable, fs_client *client,
                      apfs_ino_t ino, uint64_t offset, void **out) {
    vfd_mapping *mapping = mapping_create(client, ino);
    if (!mapping) {
        return -ENOMEM;
    }
    mapping->shared = true;
    mapping->writable = writable;
    mapping->opened = (protection & PROT_WRITE) != 0;
    mapping->offset = offset;
    fs_map_slot slot;
    int error = fs_client_map_begin(client, false, &slot);
    if (!error) {
        uint64_t start = offset / DARWIN_PAGE_SIZE;
        uint64_t end = start + length / DARWIN_PAGE_SIZE;
        error =
            fs_client_map(slot, ino, true, mapping->opened, &mapping->id)
                ?: map_extents(slot, mapping, (apfs_map_request){.start = start, .end = end, .kind = APFS_MAP_SHARED});
        fs_client_map_end(slot);
    }
    if (!error) {
        error = fs_client_image_fd(client, writable, &mapping->image_fd);
    }
    void *base = MAP_FAILED;
    if (!error && mapping->pin_count == 1 && mapping->pins[0].length == length) {
        off_t physical = (off_t)(mapping->pins[0].phys_block * APFS_BLOCK_SIZE);
        error = darwin_map_host(address, length, protection, flags, mapping->image_fd, physical, &base);
    } else if (!error) {
        error = darwin_reserve_file(address, length, PROT_NONE, flags, &base);
        mapping->address = (uintptr_t)base;
        vfd_mmap_entry entry = {.start = mapping->address,
                                .length = length,
                                .mapping = mapping,
                                .protection = protection,
                                .maximum = writable ? VM_PROT_DEFAULT : VM_PROT_READ};
        for (size_t i = 0; !error && i < mapping->pin_count; ++i) {
            error = map_pin(&entry, &mapping->pins[i]);
        }
    }
    if (!error) {
        mapping->address = (uintptr_t)base;
        if (entry_add(base, length, protection, mapping)) {
            *out = base;
            return 0;
        }
        error = -ENOMEM;
    }
    if (base != MAP_FAILED && (flags & MAP_FIXED)) {
        darwin_reserve_file(base, length, PROT_NONE, MAP_FIXED, &base);
    } else if (base != MAP_FAILED) {
        darwin_fd_unmap(base, length);
    }
    mapping_destroy(mapping);
    return error;
}

static vfd_pages pin_pages(const vfd_mapping *mapping, const apfs_extent *pin) {
    uintptr_t start = pin_address(mapping, pin) / DARWIN_PAGE_SIZE;
    return (vfd_pages){start, start + pin->length / DARWIN_PAGE_SIZE};
}

// Without a pin at `page`, `gap` has the pages around it that have none either.
static const apfs_extent *pin_at(const vfd_mapping *mapping, uintptr_t page, vfd_pages *gap) {
    *gap = (vfd_pages){0, UINTPTR_MAX};
    for (size_t i = 0; i < mapping->pin_count; ++i) {
        vfd_pages pages = pin_pages(mapping, &mapping->pins[i]);
        if (page < pages.start) {
            gap->end = MIN(gap->end, pages.start);
        } else if (page < pages.end) {
            return &mapping->pins[i];
        } else {
            gap->start = MAX(gap->start, pages.end);
        }
    }
    return nullptr;
}

static kern_return_t protect_pages(vfd_pages pages, bool set_maximum, vm_prot_t protection) {
#ifdef DARWIN_WORKER
    arena_lock();
#endif
    kern_return_t result = mach_vm_protect(mach_task_self(), pages.start * DARWIN_PAGE_SIZE,
                                           (pages.end - pages.start) * DARWIN_PAGE_SIZE, set_maximum, protection);
#ifdef DARWIN_WORKER
    arena_unlock();
#endif
    return result;
}

static int allow_writes_locked(vfd_mapping *mapping) {
    if (mapping->opened) {
        return 0;
    }
    fs_client *client = fs_client_of(mapping->device);
    fs_map_slot slot;
    int error = client ? fs_client_map_begin(client, true, &slot) : -EIO;
    if (error) {
        return error;
    }
    error = fs_client_map_writable(slot, mapping->id);
    fs_client_map_end(slot);
    mapping->opened = !error;
    return error;
}

// Gets a pin for `page`, and for what it can of `gap`, which has none.
static int resolve_locked(fs_map_slot slot, const vfd_mmap_entry *entry, uintptr_t page, vfd_pages gap) {
    vfd_mapping *mapping = entry->mapping;
    const size_t known = mapping->pin_count;
    const vfd_pages mapped = entry_pages(entry);
    const uintptr_t base = mapping->address / DARWIN_PAGE_SIZE;
    const uint64_t first = mapping->offset / DARWIN_PAGE_SIZE;
    const uint64_t fault = first + (page - base);
    const uint64_t window = fault - fault % FAULT_PAGES;
    const apfs_map_request request = {
        .start = MAX(window, first + (MAX(gap.start, mapped.start) - base)),
        .end = MIN(window + FAULT_PAGES, first + (MIN(gap.end, mapped.end) - base)),
        .fault = fault,
        .kind = APFS_MAP_FAULT,
    };
    int error = map_extents(slot, mapping, request);
    bool resolved = false;
    size_t used = known;
    for (size_t i = known; i < mapping->pin_count; ++i) {
        const apfs_extent *pin = &mapping->pins[i];
        int failed = map_pin(entry, pin);
        // The server keeps what this forgets, and has it again for the next fault.
        if (failed) {
            error = error ?: failed;
            continue;
        }
        vfd_pages pages = pin_pages(mapping, pin);
        resolved = resolved || (page >= pages.start && page < pages.end);
        mapping->pins[used++] = *pin;
    }
    mapping->pin_count = used;
    return resolved ? 0 : error ?: -EFAULT;
}

// Without an entry at `page`, `next` is the page where the next one starts.
static vfd_mmap_entry *shared_entry_locked(uintptr_t page, uintptr_t *next, size_t *index) {
    *next = UINTPTR_MAX;
    vfd_mmap_entry *entry;
    for (size_t i = 0; (entry = entry_at_locked(i)) != nullptr; ++i) {
        vfd_pages pages = entry_pages(entry);
        if (!entry->mapping || !entry->mapping->shared || page >= pages.end) {
            continue;
        }
        if (page >= pages.start) {
            if (index) {
                *index = i;
            }
            return entry;
        }
        *next = MIN(*next, pages.start);
    }
    return nullptr;
}

#ifdef DARWIN_WORKER
bool darwin_vfd_shared_range(uintptr_t start, uintptr_t *end) {
    uintptr_t next;
    const vfd_mmap_entry *entry = shared_entry_locked(start / DARWIN_PAGE_SIZE, &next, nullptr);
    uintptr_t limit = entry ? entry_pages(entry).end : next;
    if (limit < *end / DARWIN_PAGE_SIZE) {
        *end = limit * DARWIN_PAGE_SIZE;
    }
    return entry != nullptr;
}
#endif

static int resolve_access_locked(const vfd_mmap_entry *entry, uintptr_t page, int access) {
    const int allowed = access == PROT_WRITE ? PROT_WRITE : PROT_READ | PROT_WRITE;
    if (!(entry->protection & allowed)) {
        return -EFAULT;
    }
    vfd_pages gap;
    if (pin_at(entry->mapping, page, &gap)) {
        // Another thread may have been faster.
        darwin_region region;
        return darwin_region_at(page * DARWIN_PAGE_SIZE, &region) == KERN_SUCCESS && (region.info.protection & allowed)
                   ? 0
                   : -EFAULT;
    }
    fs_client *client = fs_client_of(entry->mapping->device);
    fs_map_slot slot;
    int error = client ? fs_client_map_begin(client, true, &slot) : -EIO;
    if (!error) {
        error = resolve_locked(slot, entry, page, gap);
        fs_client_map_end(slot);
    }
    return error;
}

bool darwin_vfd_resolve(uintptr_t address, int access) {
    uintptr_t page = address / DARWIN_PAGE_SIZE;
    uintptr_t next;
    os_unfair_lock_lock(&mmap_lock);
    const vfd_mmap_entry *entry = shared_entry_locked(page, &next, nullptr);
    bool handled = entry && !resolve_access_locked(entry, page, access);
    os_unfair_lock_unlock(&mmap_lock);
    return handled;
}
DARWIN_ENTRY(darwin_vfd_resolve)

#ifdef DARWIN_WORKER
int darwin_vfd_mappings_forked(void) {
    const vfd_mmap_entry *entry;
    for (size_t i = 0; (entry = entry_at_locked(i)) != nullptr; ++i) {
        vfd_mapping *mapping = entry->mapping;
        if (!mapping || !mapping->shared) {
            continue;
        }
        fs_client *client = fs_client_of(mapping->device);
        int error = client ? -fs_client_image_fd(client, mapping->writable, &mapping->image_fd) : ENOMEM;
        if (error) {
            return error;
        }
        for (size_t j = 0; j < mapping->pin_count; ++j) {
            error = -map_pin(entry, &mapping->pins[j]);
            if (error) {
                return error;
            }
        }
    }
    return 0;
}
DARWIN_ENTRY(darwin_vfd_mappings_forked)
#endif

int darwin_vfd_map(void *address, size_t size, int protection, int flags, int fd, off_t offset, void **out) {
    if (size == 0 || offset < 0 || (offset % DARWIN_PAGE_SIZE) != 0 || (flags & (MAP_PRIVATE | MAP_SHARED)) == 0 ||
        (flags & MAP_ANON) != 0) {
        return -EINVAL;
    }
    if (protection & PROT_EXEC) {
        return -EACCES;
    }
    darwin_vfd_file file;
    if (!darwin_vfd_get_file(fd, &file)) {
        return -EBADF;
    }
    fs_client *client = file.client;
    apfs_ino_t ino = file.ino;
    int status = darwin_vfd_get_status_flags(fd);
    if (status < 0) {
        return status;
    }
    int acc = status & O_ACCMODE;
    if (acc == O_WRONLY || ((flags & MAP_SHARED) != 0 && (protection & PROT_WRITE) != 0 && acc != O_RDWR)) {
        return -EACCES;
    }
    size_t length = DARWIN_PAGE_ROUND(size);
    if (length < size) {
        return -ENOMEM;
    }
    bool shared = (flags & MAP_SHARED) != 0 && !fs_client_read_only(client);
    // A mapping of a descriptor for writing can become writable later.
    bool writable = shared && acc == O_RDWR;
    if (shared) {
        return map_shared(address, length, protection, flags, writable, client, ino, (uint64_t)offset, out);
    }
    apfs_stat st = {};
    int error = fs_client_getattr(client, ino, &st);
    if (error) {
        return error;
    }
    return map_private(address, size, length, protection, flags, &file, st.size, (uint64_t)offset, out);
}

typedef struct {
    vfd_mapping *local[16];
    vfd_mapping **items;
    size_t count;
    size_t capacity;
    int error;
} vfd_sync_list;

static void queue_sync(vfd_sync_list *list, vfd_mapping *mapping) {
    for (size_t i = 0; i < list->count; ++i) {
        if (list->items[i] == mapping) {
            return;
        }
    }
    if (!list->items) {
        list->items = list->local;
        list->capacity = sizeof(list->local) / sizeof(*list->local);
    }
    if (list->count == list->capacity) {
        bool local = list->items == list->local;
        vfd_mapping **items;
        size_t size = 2 * list->capacity * sizeof(*items);
        HOST_CALL((items = runtime_realloc(local ? nullptr : list->items, size)) ? 0 : -1);
        if (!items) {
            list->error = -ENOMEM;
            return;
        }
        if (local) {
            memcpy(items, list->local, sizeof(list->local));
        }
        list->items = items;
        list->capacity *= 2;
    }
    ++mapping->uses;
    list->items[list->count++] = mapping;
}

static int record_mapping(const vfd_mapping *mapping) {
    if (!mapping->opened) {
        return 0;
    }
    fs_map_slot slot;
    int error = fs_client_map_begin(fs_client_of(mapping->device), false, &slot);
    if (!error) {
        error = fs_client_map_record(slot, mapping->id);
        fs_client_map_end(slot);
    }
    return error;
}

static int sync_mappings(vfd_sync_list *list, bool durable) {
    int error = list->error;
    for (size_t i = 0; i < list->count; ++i) {
        int err = record_mapping(list->items[i]);
        error = error ?: err;
    }
    for (size_t i = 0; durable && i < list->count; ++i) {
        const vfd_mapping *mapping = list->items[i];
        size_t first = 0;
        while (list->items[first]->device != mapping->device || list->items[first]->ino != mapping->ino) {
            ++first;
        }
        int err = first == i ? fs_client_fsync(fs_client_of(mapping->device), mapping->ino, false) : 0;
        error = error ?: err;
    }
    for (size_t i = 0; i < list->count; ++i) {
        vfd_mapping *mapping = list->items[i];
        os_unfair_lock_lock(&mmap_lock);
        bool unused = --mapping->uses == 0;
        os_unfair_lock_unlock(&mmap_lock);
        if (unused) {
            mapping_destroy(mapping);
        }
    }
    if (list->items && list->items != list->local) {
        HOST_CALL((runtime_free(list->items), 0));
    }
    return error;
}

static vfd_mapping *release_locked(uintptr_t start, uintptr_t end, vfd_sync_list *sync) {
    vfd_mapping *unused = nullptr;
    vfd_mmap_entry *entry;
    for (size_t i = 0; (entry = entry_at_locked(i)) != nullptr; ++i) {
        uintptr_t entry_end = entry->start + entry->length;
        if (entry->mapping == nullptr || entry->start >= end || entry_end <= start) {
            continue;
        }
        vfd_mapping *mapping = entry->mapping;
        bool whole = start <= entry->start && end >= entry_end;
        if (sync && mapping->opened && (!whole || mapping->uses > 1)) {
            queue_sync(sync, mapping);
        }
        if (whole) {
            entry->mapping = nullptr;
            if (--mapping->uses == 0) {
                mapping->next_unused = unused;
                unused = mapping;
            }
        } else if (start <= entry->start) {
            entry->start = end;
            entry->length = entry_end - end;
        } else {
            entry->length = start - entry->start;
            if (end < entry_end) {
                vfd_mmap_entry rest = *entry;
                rest.start = end;
                rest.length = entry_end - end;
                if (!entry_add_locked(rest)) {
                    ++mapping->uses;
                }
            }
        }
    }
    return unused;
}

static void unmap_and_unlock(uintptr_t start, uintptr_t end) {
    vfd_sync_list sync = {};
    vfd_mapping *unused = release_locked(start, end, &sync);
    os_unfair_lock_unlock(&mmap_lock);
    destroy_unused(unused);
    sync_mappings(&sync, false);
}

void darwin_vfd_munmap(void *address, size_t size) {
    if (!size) {
        return;
    }
    uintptr_t start = (uintptr_t)address & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1);
    size_t length = DARWIN_PAGE_ROUND((uintptr_t)address + size - start);
    os_unfair_lock_lock(&mmap_lock);
    unmap_and_unlock(start, start + length);
}

bool darwin_vfd_unmap(uintptr_t address, size_t size, bool (^unmap)(void)) {
    os_unfair_lock_lock(&mmap_lock);
    if (!unmap()) {
        os_unfair_lock_unlock(&mmap_lock);
        return false;
    }
    unmap_and_unlock(address & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1), DARWIN_PAGE_ROUND(address + size));
    return true;
}

static vfd_mmap_entry *isolate_locked(size_t index, vfd_pages pages) {
    uintptr_t start = pages.start * DARWIN_PAGE_SIZE;
    uintptr_t end = pages.end * DARWIN_PAGE_SIZE;
    vfd_mmap_entry *entry = entry_at_locked(index);
    uintptr_t limit = entry->start + entry->length;
    if (entry->start < start) {
        vfd_mmap_entry before = *entry;
        before.length = start - entry->start;
        if (!entry_add_locked(before)) {
            return nullptr;
        }
        entry = entry_at_locked(index);
        entry->start = start;
        entry->length = limit - start;
    }
    if (end < limit) {
        vfd_mmap_entry after = *entry;
        after.start = end;
        after.length = limit - end;
        if (!entry_add_locked(after)) {
            return nullptr;
        }
        entry = entry_at_locked(index);
        entry->length = end - start;
    }
    return entry;
}

bool darwin_vfd_protect(uintptr_t address, size_t size, bool set_maximum, vm_prot_t protection, kern_return_t *result) {
    const uintptr_t end = DARWIN_PAGE_ROUND(address + size) / DARWIN_PAGE_SIZE;
    kern_return_t status = KERN_SUCCESS;
    bool found = false;
    os_unfair_lock_lock(&mmap_lock);
    for (uintptr_t page = address / DARWIN_PAGE_SIZE; page < end && status == KERN_SUCCESS;) {
        uintptr_t next;
        size_t index;
        vfd_mmap_entry *entry = shared_entry_locked(page, &next, &index);
        if (!found && !entry && next >= end) {
            break;
        }
        found = true;
        if (!entry) {
            next = MIN(next, end);
            status = protect_pages((vfd_pages){page, next}, set_maximum, protection);
            page = next;
            continue;
        }
        if (protection & VM_PROT_ALL & ~entry->maximum) {
            status = KERN_PROTECTION_FAILURE;
            break;
        }
        const uintptr_t entry_end = MIN(entry_pages(entry).end, end);
        entry = isolate_locked(index, (vfd_pages){page, entry_end});
        if (!entry || (!set_maximum && (protection & VM_PROT_WRITE) && allow_writes_locked(entry->mapping))) {
            status = KERN_RESOURCE_SHORTAGE;
            break;
        }
        while (page < entry_end && status == KERN_SUCCESS) {
            vfd_pages gap;
            const apfs_extent *pin = pin_at(entry->mapping, page, &gap);
            const uintptr_t part_end = MIN(pin ? pin_pages(entry->mapping, pin).end : gap.end, entry_end);
            if (pin) {
                status = protect_pages((vfd_pages){page, part_end}, set_maximum, protection);
            }
            page = part_end;
        }
        if (status == KERN_SUCCESS) {
            if (set_maximum) {
                entry->maximum = protection & VM_PROT_ALL;
                entry->protection &= entry->maximum;
            } else {
                entry->protection = protection & VM_PROT_ALL;
            }
        }
    }
    os_unfair_lock_unlock(&mmap_lock);
    *result = status;
    return found;
}

void darwin_fd_unmap(void *address, size_t size) {
#ifdef DARWIN_WORKER
    HOST_CALL(arena_munmap(address, size));
#else
    darwin_unmap_host(address, size);
#endif
}
DARWIN_ENTRY(darwin_fd_unmap)

int darwin_vfd_msync(void *address, size_t size, int flags) {
    darwin_gate_rest();
    int result = HOST_CALL(msync(address, size, flags));
    darwin_gate_resume();
    if (result) {
        return result;
    }
    uintptr_t start = (uintptr_t)address & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1);
    uintptr_t end = DARWIN_PAGE_ROUND((uintptr_t)address + size);
    vfd_sync_list sync = {};
    os_unfair_lock_lock(&mmap_lock);
    const vfd_mmap_entry *entry;
    for (size_t i = 0; (entry = entry_at_locked(i)) != nullptr; ++i) {
        if (!entry->mapping || entry->start >= end || entry->start + entry->length <= start ||
            !entry->mapping->shared) {
            continue;
        }
        queue_sync(&sync, entry->mapping);
    }
    os_unfair_lock_unlock(&mmap_lock);
    return sync_mappings(&sync, !(flags & (MS_ASYNC | MS_KILLPAGES | MS_DEACTIVATE)));
}

void darwin_vfd_reset_mmaps(void) {
    darwin_host_paths_reset();
    os_unfair_lock_lock(&mmap_lock);
#ifdef DARWIN_WORKER
    const vfd_mmap_entry *entry;
    for (size_t i = 0; (entry = entry_at_locked(i)) != nullptr; ++i) {
        if (entry->mapping) {
            arena_clear(entry->start, entry->length);
        }
    }
#endif
    vfd_mapping *unused = release_locked(0, UINTPTR_MAX, nullptr);
    mmap_ext = nullptr;
    mmap_ext_cap = 0;
    memset(mmap_inline, 0, sizeof(mmap_inline));
    os_unfair_lock_unlock(&mmap_lock);
    destroy_unused(unused);
}
DARWIN_ENTRY(darwin_vfd_reset_mmaps)

#ifndef DARWIN_WORKER
int darwin_unmap_host(void *address, size_t size) {
    if (!size) {
        return HOST_CALL(munmap(address, size));
    }
    __block int result;
    darwin_vfd_unmap((uintptr_t)address, size, ^bool {
        result = HOST_CALL(munmap(address, size));
        return result == 0;
    });
    return result;
}

static kern_return_t shim_mach_vm_deallocate(vm_map_t task, mach_vm_address_t address, mach_vm_size_t size) {
    if (task != mach_task_self() || !size) {
        return mach_vm_deallocate(task, address, size);
    }
    __block kern_return_t result;
    darwin_vfd_unmap(address, size, ^bool {
        result = mach_vm_deallocate(task, address, size);
        return result == KERN_SUCCESS;
    });
    return result;
}
DARWIN_CALL(mach_vm_deallocate)
DARWIN_CALL_AS(vm_deallocate, shim_mach_vm_deallocate)
DARWIN_CALL_AS(_kernelrpc_mach_vm_deallocate_trap, shim_mach_vm_deallocate)
#endif
