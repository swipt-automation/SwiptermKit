#include "runner/loader/macho.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/vfd.h"
#include "runner/shim.h"
#include "runner/system/jit.h"
#include "shared/allocation.h"
#include "shared/log.h"
#include "shared/region.h"
#ifdef DARWIN_WORKER
#include "worker/control.h"
#endif

#include <errno.h>
#include <mach/mach.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <unistd.h>

darwin_mapping_prepare_fn darwin_mapping_prepare;

// XNU reports success when it maps code that it does not trust without the permission to execute it.
static bool region_is_executable(const void *address) {
    darwin_region region;
    return darwin_region_at((uintptr_t)address, &region) == KERN_SUCCESS &&
           (region.info.protection & VM_PROT_EXECUTE) != 0;
}

static int map_file(const darwin_mapping *mapping, uint8_t *address, const struct segment_command_64 *segment) {
    off_t offset = (off_t)segment->fileoff;
#ifdef DARWIN_WORKER
    if ((segment->initprot & PROT_EXEC) != 0) {
        if (mapping->exec_cached) {
            return 0;
        }
        return arena_map_code(address, segment->filesize, segment->initprot, segment->maxprot, mapping->fd, offset);
    }
    if (mapping->slot_base != 0) {
        return arena_map_image_data(address, segment->filesize, segment->initprot, mapping->fd, offset);
    }
#endif
    return mmap(address, segment->filesize, segment->initprot, MAP_PRIVATE | MAP_FIXED, mapping->fd, offset) ==
                   MAP_FAILED
               ? errno
               : 0;
}

static int map_segment(const darwin_mapping *mapping, uint8_t *address, const struct segment_command_64 *segment) {
    bool executable = (segment->initprot & PROT_EXEC) != 0;
    size_t mapped = DARWIN_PAGE_ROUND(segment->filesize);
    if (segment->filesize != 0) {
        int error = map_file(mapping, address, segment);
        if (error != 0) {
            return error;
        }
        if (executable && !region_is_executable(address)) {
            return EPERM;
        }
    }
    // dyld makes what a segment has beyond its file writable instead of executable.
    int protection = executable ? PROT_READ | PROT_WRITE : segment->initprot;
    if (segment->vmsize > mapped && mprotect(address + mapped, segment->vmsize - mapped, protection) != 0) {
        return errno;
    }
    size_t end = MIN(mapped, segment->vmsize);
    if ((segment->initprot & PROT_WRITE) != 0 && end > segment->filesize) {
        memset(address + segment->filesize, 0, end - segment->filesize);
    }
    return 0;
}

void darwin_image_unmap(darwin_image *image) {
#ifdef DARWIN_WORKER
    arena_release_image(image->base, image->size);
#else
    munmap((void *)image->base, image->size);
#endif
}

static int map_segments(darwin_image *image, const darwin_mapping *mapping, char **error_message) {
#ifdef DARWIN_WORKER
    if (mapping->slot_base != 0) {
        int error = mapping->exec_cached ? arena_activate_cached_image(mapping->image_id)
                                         : arena_begin_image(mapping->image_id, mapping->slot_base, mapping->slot_size);
        if (error != 0) {
            return darwin_error(error_message, "reserve", "the address space", error);
        }
        image->base = mapping->slot_base;
    }
#endif
    if (image->base == 0) {
        void *base = mmap(nullptr, image->size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (base == MAP_FAILED) {
            return darwin_error(error_message, "reserve", "the address space", errno);
        }
        image->base = (uintptr_t)base;
    }
    for (darwin_commands commands = darwin_image_commands(image->header); darwin_next_command(&commands);) {
        const struct segment_command_64 *segment = (const void *)commands.command;
        if (segment->cmd != LC_SEGMENT_64 || segment->initprot == 0 || segment->vmsize == 0) {
            continue;
        }
        int error = map_segment(mapping, (uint8_t *)image->base + (segment->vmaddr - image->vm_base), segment);
        if (error != 0) {
            char name[sizeof(segment->segname) + 1];
            strlcpy(name, segment->segname, sizeof(name));
            return darwin_error(error_message, "map", name, error);
        }
    }
#ifdef DARWIN_WORKER
    if (mapping->slot_base != 0 && !mapping->exec_cached) {
        return darwin_error(error_message, "record", "the code mapping",
                            arena_commit_image(mapping->image_id, &mapping->source_key, mapping->fd));
    }
#endif
    return 0;
}

int darwin_image_map(darwin_image *image, int fd, char **error_message) {
    darwin_mapping mapping;
    int error = darwin_mapping_prepare(image, fd, &mapping, error_message);
    if (error != 0) {
        return darwin_error(error_message, "sign", "the file", error);
    }
    error = map_segments(image, &mapping, error_message);
#ifdef DARWIN_WORKER
    if (error != 0) {
        worker_taint();
    }
#endif
    (close)(mapping.fd);
    return error;
}

// MARK: - Programs

// Maps the signed copy of the slice that the range lies in. Everything else that a program may name has no signature.
static int map_code(void *address, size_t size, int protection, int flags, int fd, off_t offset, void **mapped) {
    if (!darwin_fd_visible(fd)) {
        return EBADF;
    }
    darwin_image image = {};
    darwin_mapping mapping = {.fd = -1};
    char *message = nullptr;
    int error = darwin_image_read(&image, fd);
    if (error == ENOEXEC || error == EBADARCH) {
        error = EPERM;
    }
    if (error == 0) {
        off_t start = image.slice - image.file;
        offset -= start;
        error = offset >= 0 && (size_t)offset < image.slice_size ? 0 : EPERM;
    }
    if (error == 0) {
        darwin_loader_lock();
        error = darwin_mapping_prepare(&image, fd, &mapping, &message);
        darwin_loader_unlock();
        process_free(message);
    }
    if (error == 0) {
        *mapped = darwin_mmap_code(address, size, protection, flags, mapping.fd, offset);
        error = *mapped == MAP_FAILED ? errno : 0;
        (close)(mapping.fd);
    }
    if (image.file != nullptr) {
        darwin_fd_unmap(image.file, image.file_size);
    }
    return error;
}

static void *shim_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset) {
    if ((protection & PROT_EXEC) == 0 || (protection & PROT_WRITE) != 0 || (flags & (MAP_ANON | MAP_JIT)) != 0) {
        return darwin_mmap(address, size, protection, flags, fd, offset);
    }
    int saved = errno;
    void *mapped = MAP_FAILED;
    int error = map_code(address, size, protection, flags, fd, offset, &mapped);
    errno = error ?: saved;
    return mapped;
}
DARWIN_SHIM(mmap)
