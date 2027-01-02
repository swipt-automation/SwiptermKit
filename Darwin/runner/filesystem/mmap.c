#include "runner/filesystem/vfd.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/resolve.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/fs_client.h"
#include "shared/lock.h"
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

enum : size_t {
    // Smaller mappings are read into memory.
    DIRECT_MIN = 256u << 10,
    // What a mapping may read into memory because the image cannot be mapped there.
    READ_MAX = 16u << 20,
    EXTENTS_STEP = 1024,
    MMAP_INLINE_ENTRIES = 128,
};

// What pages of a file need from the server. Parts of a mapping that was split share it.
typedef struct vfd_mapping {
    struct vfd_mapping *next_unused;
    size_t uses;
    // Unlike a client, it stays valid in a fork of a program that another worker runs.
    dev_t device;
    apfs_ino_t ino;
    bool leased;
    bool writable;
    size_t extent_count;
    apfs_extent extents[];
} vfd_mapping;

typedef struct {
    uintptr_t start;
    size_t length;
    vfd_mapping *mapping;
} vfd_mmap_entry;

static os_unfair_lock mmap_lock = OS_UNFAIR_LOCK_INIT;
static vfd_mmap_entry mmap_inline[MMAP_INLINE_ENTRIES];
static vfd_mmap_entry *mmap_ext;
static size_t mmap_ext_cap;

static vfd_mmap_entry *entry_at_locked(size_t index) {
    return index < MMAP_INLINE_ENTRIES                  ? &mmap_inline[index]
           : index - MMAP_INLINE_ENTRIES < mmap_ext_cap ? &mmap_ext[index - MMAP_INLINE_ENTRIES]
                                                        : nullptr;
}

// Without memory for an entry the server keeps what the pages need until the program exits.
static void entry_add_locked(uintptr_t start, size_t length, vfd_mapping *mapping) {
    ++mapping->uses;
    size_t index = 0;
    vfd_mmap_entry *entry;
    while ((entry = entry_at_locked(index)) != nullptr && entry->mapping != nullptr) {
        ++index;
    }
    if (entry == nullptr) {
        size_t next = mmap_ext_cap ? mmap_ext_cap * 2 : 128;
        vfd_mmap_entry *grown = runtime_realloc(mmap_ext, next * sizeof(*grown));
        if (grown == nullptr) {
            return;
        }
        memset(grown + mmap_ext_cap, 0, (next - mmap_ext_cap) * sizeof(*grown));
        mmap_ext = grown;
        mmap_ext_cap = next;
        entry = entry_at_locked(index);
    }
    *entry = (vfd_mmap_entry){.start = start, .length = length, .mapping = mapping};
}

static vfd_mapping *mapping_create(fs_client *client, apfs_ino_t ino) {
    vfd_mapping *mapping = runtime_calloc(1, sizeof(*mapping));
    if (mapping != nullptr) {
        mapping->device = fs_client_device(client);
        mapping->ino = ino;
    }
    return mapping;
}

static void unmap_extents(fs_client *client, vfd_mapping *mapping) {
    while (mapping->extent_count > 0) {
        fs_client_unmap_extent(client, &mapping->extents[--mapping->extent_count]);
    }
}

static void mapping_destroy(vfd_mapping *mapping) {
    int saved = errno;
    fs_client *client = fs_client_of(mapping->device);
    if (mapping->leased) {
        fs_client_lease_release(client, mapping->ino, mapping->writable);
    }
    unmap_extents(client, mapping);
    runtime_free(mapping);
    errno = saved;
}

static void *raw_map(void *address, size_t size, int protection, int flags, int fd, off_t offset) {
#ifdef DARWIN_WORKER
    return arena_mmap_host(address, size, protection, flags, fd, offset);
#else
    return mmap(address, size, protection, flags, fd, offset);
#endif
}

static void release_range(uintptr_t start, uintptr_t end);

static int raw_unmap(void *address, size_t size) {
#ifdef DARWIN_WORKER
    return arena_munmap(address, size);
#else
    return munmap(address, size);
#endif
}

static void entry_add(void *start, size_t length, int flags, vfd_mapping *mapping) {
    if ((flags & MAP_FIXED) != 0) {
        release_range((uintptr_t)start, (uintptr_t)start + length);
    }
    if (!mapping->leased && mapping->extent_count == 0) {
        runtime_free(mapping);
        return;
    }
    os_unfair_lock_lock(&mmap_lock);
    entry_add_locked((uintptr_t)start, length, mapping);
    os_unfair_lock_unlock(&mmap_lock);
}

static void *map_materialized(void *address, size_t size, size_t length, int protection, int flags, bool writable,
                              fs_client *client, apfs_ino_t ino, off_t offset) {
    vfd_mapping *mapping = mapping_create(client, ino);
    if (mapping == nullptr) {
        return MAP_FAILED;
    }
    char path[PATH_MAX];
    int err = fs_client_materialize(client, ino, writable, path, nullptr);
    if (err != 0) {
        runtime_free(mapping);
        errno = -err;
        return MAP_FAILED;
    }
    mapping->leased = true;
    mapping->writable = writable;
    int fd = (open)(path, (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (fd >= 0) {
        fd = darwin_fd_private(fd);
    }
    void *mapped = fd >= 0 ? raw_map(address, size, protection, flags, fd, offset) : MAP_FAILED;
    if (mapped != MAP_FAILED) {
        entry_add(mapped, length, flags, mapping);
    }
    if (fd >= 0) {
        int saved = errno;
        (close)(fd);
        errno = saved;
    }
    if (mapped == MAP_FAILED) {
        mapping_destroy(mapping);
    }
    return mapped;
}

static int read_data(const darwin_vfd_file *file, uint8_t *target, size_t size, uint64_t offset) {
    for (size_t done = 0; done < size;) {
        fs_io io = fs_client_pread(file->client, file->ino, file->ofd_id, target + done, size - done, offset + done);
        if (io.error != 0) {
            return -io.error;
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
            return err == -ENXIO ? 0 : -err;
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
    size_t done = 0;
    for (size_t i = 0; i < mapping->extent_count; ++i) {
        const apfs_extent *extent = &mapping->extents[i];
        size_t start = (size_t)(extent->logical_offset - offset);
        int error = read_file(file, base + done, start - done, offset + done);
        if (error != 0) {
            return error;
        }
        if (mmap(base + start, extent->length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED,
                 fs_client_image_ro_fd(file->client), (off_t)(extent->phys_block * APFS_BLOCK_SIZE)) == MAP_FAILED) {
            return errno;
        }
        done = start + extent->length;
    }
    return read_file(file, base + done, size - done, offset + done);
}

// Returns how much data the image cannot be mapped for as well.
static int map_extents(fs_client *client, vfd_mapping **io_mapping, uint64_t start, uint64_t end, bool align,
                       uint64_t *out_unmapped) {
    *out_unmapped = 0;
    for (size_t count = EXTENTS_STEP; count == EXTENTS_STEP && start < end;) {
        const size_t known = (*io_mapping)->extent_count;
        vfd_mapping *mapping =
            runtime_realloc(*io_mapping, sizeof(*mapping) + (known + EXTENTS_STEP) * sizeof(apfs_extent));
        if (mapping == nullptr) {
            return ENOMEM;
        }
        *io_mapping = mapping;
        uint64_t unmapped;
        int err = fs_client_map_extents(client, mapping->ino, start, end, align, &mapping->extents[known], EXTENTS_STEP,
                                        &count, &unmapped);
        if (err != 0) {
            return -err;
        }
        *out_unmapped += unmapped;
        mapping->extent_count += count;
        if (count > 0) {
            const apfs_extent *last = &mapping->extents[mapping->extent_count - 1];
            start = last->logical_offset + last->length;
        }
    }
    return 0;
}

static void *map_private(void *address, size_t size, size_t length, int protection, int flags,
                         const darwin_vfd_file *file, uint64_t file_size, uint64_t offset) {
    fs_client *client = file->client;
    size_t used = offset < file_size ? (size_t)MIN((uint64_t)size, file_size - offset) : 0;
    bool direct = used >= DIRECT_MIN && fs_client_image_ro_fd(client) >= 0;
    vfd_mapping *mapping = mapping_create(client, file->ino);
    if (mapping == nullptr) {
        return MAP_FAILED;
    }
    int error = 0;
    if (direct) {
        const uint64_t end = offset + used / DARWIN_PAGE_SIZE * DARWIN_PAGE_SIZE;
        uint64_t unmapped;
        error = map_extents(client, &mapping, offset, end, false, &unmapped);
        if (error == 0 && unmapped > READ_MAX) {
            unmap_extents(client, mapping);
            error = map_extents(client, &mapping, offset, end, true, &unmapped);
        }
        if (error == 0 && unmapped > READ_MAX) {
            error = ENOMEM;
        }
    }
    void *base = MAP_FAILED;
    if (error == 0) {
        base = raw_map(address, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | (flags & MAP_FIXED), -1, 0);
        error = base == MAP_FAILED ? errno : fill_private(base, used, offset, mapping, file);
    }
    if (error == 0 && protection != (PROT_READ | PROT_WRITE) && mprotect(base, length, protection) != 0) {
        error = errno;
    }
    if (error == 0) {
        entry_add(base, length, flags, mapping);
    } else if (base != MAP_FAILED) {
        raw_unmap(base, length);
    }
    if (error != 0) {
        mapping_destroy(mapping);
        errno = error;
        return MAP_FAILED;
    }
    return base;
}

void *darwin_vfd_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset) {
    if ((flags & MAP_ANON) != 0 || fd < 0 || !darwin_vfd_is_virtual(fd)) {
        errno = 0;
        return MAP_FAILED;
    }
    if (size == 0 || offset < 0 || (offset % DARWIN_PAGE_SIZE) != 0 || (flags & (MAP_PRIVATE | MAP_SHARED)) == 0) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    if ((protection & PROT_EXEC) != 0) {
        errno = EACCES;
        return MAP_FAILED;
    }
    darwin_vfd_file file;
    if (!darwin_vfd_get_file(fd, &file)) {
        errno = EBADF;
        return MAP_FAILED;
    }
    fs_client *client = file.client;
    apfs_ino_t ino = file.ino;
    int status = darwin_vfd_get_status_flags(fd);
    int acc = status & O_ACCMODE;
    if (acc == O_WRONLY || ((flags & MAP_SHARED) != 0 && (protection & PROT_WRITE) != 0 && acc != O_RDWR)) {
        errno = EACCES;
        return MAP_FAILED;
    }
    size_t length = DARWIN_PAGE_ROUND(size);
    if (length < size) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    // Writes put data elsewhere in the image, so that only the host copy can show them to a shared mapping. One of a
    // descriptor for writing can become writable later.
    bool shared = (flags & MAP_SHARED) != 0 && !fs_client_read_only(client);
    bool writable = shared && acc == O_RDWR;
    if (shared || fs_client_materialized(client, ino)) {
        return map_materialized(address, size, length, protection, flags, writable, client, ino, offset);
    }
    apfs_stat st = {};
    int err = fs_client_getattr(client, ino, &st);
    if (err != 0) {
        errno = -err;
        return MAP_FAILED;
    }
    return map_private(address, size, length, protection, flags, &file, st.size, (uint64_t)offset);
}
DARWIN_ENTRY(darwin_vfd_mmap)

static void release_range(uintptr_t start, uintptr_t end) {
    vfd_mapping *unused = nullptr;
    os_unfair_lock_lock(&mmap_lock);
    vfd_mmap_entry *entry;
    for (size_t i = 0; (entry = entry_at_locked(i)) != nullptr; ++i) {
        uintptr_t entry_end = entry->start + entry->length;
        if (entry->mapping == nullptr || entry->start >= end || entry_end <= start) {
            continue;
        }
        vfd_mapping *mapping = entry->mapping;
        if (start <= entry->start && end >= entry_end) {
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
                entry_add_locked(end, entry_end - end, mapping);
            }
        }
    }
    os_unfair_lock_unlock(&mmap_lock);
    while (unused != nullptr) {
        vfd_mapping *mapping = unused;
        unused = mapping->next_unused;
        mapping_destroy(mapping);
    }
}

void darwin_vfd_munmap(void *address, size_t size) {
    if (!size) {
        return;
    }
    uintptr_t start = (uintptr_t)address & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1);
    size_t length = DARWIN_PAGE_ROUND((uintptr_t)address + size - start);
    release_range(start, start + length);
}

static bool single_extent(int fd, size_t size, int *image_fd_out, off_t *offset_out) {
    darwin_vfd_file file;
    return darwin_vfd_get_file(fd, &file) &&
           fs_client_single_extent(file.client, file.ino, size, image_fd_out, offset_out);
}

void *darwin_fd_map(int fd, size_t size) {
    int image_fd = -1;
    off_t offset = 0;
    if (single_extent(fd, size, &image_fd, &offset)) {
        return raw_map(nullptr, size, PROT_READ, MAP_PRIVATE, image_fd, offset);
    }
    return darwin_vfd_is_virtual(fd) ? darwin_vfd_mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0)
                                     : raw_map(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
}
DARWIN_ENTRY(darwin_fd_map)

void darwin_fd_unmap(void *address, size_t size) {
    darwin_vfd_munmap(address, size);
    raw_unmap(address, size);
}
DARWIN_ENTRY(darwin_fd_unmap)

// No signal ends it.
static int sync_memory(void *address, size_t size, int flags) {
    darwin_gate_rest();
    int result = msync(address, size, flags);
    darwin_gate_resume();
    return result;
}

bool darwin_vfd_msync(void *address, size_t size, int flags, int *result_out) {
    uintptr_t start = (uintptr_t)address & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1);
    uintptr_t end = start + DARWIN_PAGE_ROUND((uintptr_t)address + size - start);

    struct {
        dev_t device;
        apfs_ino_t ino;
    } stack_files[16], *files = stack_files;

    size_t capacity = sizeof(stack_files) / sizeof(*stack_files);
    size_t count = 0;
    os_unfair_lock_lock(&mmap_lock);
    vfd_mmap_entry *entry;
    for (size_t i = 0; (entry = entry_at_locked(i)) != nullptr; ++i) {
        const vfd_mapping *mapping = entry->mapping;
        if (mapping == nullptr || !mapping->leased || entry->start >= end || entry->start + entry->length <= start) {
            continue;
        }
        if (count == capacity) {
            bool on_stack = files == stack_files;
            capacity *= 2;
            files = runtime_reallocf(on_stack ? nullptr : files, capacity * sizeof(*files));
            if (files == nullptr) {
                break;
            }
            if (on_stack) {
                memcpy(files, stack_files, sizeof(stack_files));
            }
        }
        files[count].device = mapping->device;
        files[count++].ino = mapping->ino;
    }
    os_unfair_lock_unlock(&mmap_lock);
    if (count == 0) {
        return false;
    }
    int error = files == nullptr ? ENOMEM : 0;
    if (error == 0 && sync_memory(address, size, flags) != 0) {
        error = errno;
    }
    if (error == 0) {
        for (size_t i = 0; i < count; ++i) {
            int err = fs_client_materialized_sync(fs_client_of(files[i].device), files[i].ino);
            error = error ?: -err;
        }
    }
    if (files != stack_files) {
        runtime_free(files);
    }
    int res = error != 0 ? shim_fail(error) : 0;
    if (result_out) {
        *result_out = res;
    }
    return true;
}

void darwin_vfd_reset_mmaps(void) {
    darwin_host_paths_reset();
    release_range(0, UINTPTR_MAX);
    os_unfair_lock_lock(&mmap_lock);
    mmap_ext = nullptr;
    mmap_ext_cap = 0;
    memset(mmap_inline, 0, sizeof(mmap_inline));
    os_unfair_lock_unlock(&mmap_lock);
}
DARWIN_ENTRY(darwin_vfd_reset_mmaps)

#ifndef DARWIN_WORKER
static int shim_munmap(void *address, size_t size) {
    darwin_vfd_munmap(address, size);
    int result = munmap(address, size);
    return result;
}
DARWIN_CALL(munmap)
#endif

static int shim_msync(void *address, size_t size, int flags) {
    int result = 0;
    if (darwin_vfd_msync(address, size, flags, &result)) {
        return result;
    }
    return sync_memory(address, size, flags);
}
DARWIN_CALL_CANCELABLE(msync)
