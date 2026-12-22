#include "runner/loader/macho.h"
#include "runner/loader/signature.h"

#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/param.h>

static bool region_is_executable(const void *address) {
    vm_address_t query = (vm_address_t)address;
    vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    kern_return_t kr = vm_region_64(mach_task_self(), &query, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info,
                                    &count, &object);
    if (object != MACH_PORT_NULL) {
        mach_port_deallocate(mach_task_self(), object);
    }
    return kr == KERN_SUCCESS && query <= (vm_address_t)address && (info.protection & VM_PROT_EXECUTE) != 0;
}

static int protect_zero_pages(uint8_t *address, const struct segment_command_64 *segment) {
    size_t mapped = DARWIN_PAGE_ROUND(segment->filesize);
    return segment->vmsize > mapped && mprotect(address + mapped, segment->vmsize - mapped, segment->initprot) != 0
               ? errno
               : 0;
}

static int map_file(const darwin_image *image, int fd, uint8_t *address, const struct segment_command_64 *segment) {
    off_t offset = (image->slice - image->file) + (off_t)segment->fileoff;
    if (segment->filesize != 0 &&
        mmap(address, segment->filesize, segment->initprot, MAP_PRIVATE | MAP_FIXED, fd, offset) == MAP_FAILED) {
        return errno;
    }
    return 0;
}

static int map_copy(const darwin_image *image, uint8_t *address, const struct segment_command_64 *segment,
                    bool as_bundle) {
    size_t size = DARWIN_PAGE_ROUND(segment->vmsize);
    if (mmap(address, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) {
        return errno;
    }
    memcpy(address, image->slice + segment->fileoff, segment->filesize);
    if (as_bundle) {
        ((struct mach_header_64 *)address)->filetype = MH_BUNDLE;
    }
    sys_icache_invalidate(address, segment->filesize);
    return mprotect(address, size, segment->initprot) == 0 ? 0 : errno;
}

static int map_data(const darwin_image *image, int fd, uint8_t *address, const struct segment_command_64 *segment) {
    int error = map_file(image, fd, address, segment);
    if (error == 0) {
        error = protect_zero_pages(address, segment);
    }
    size_t end = MIN(DARWIN_PAGE_ROUND(segment->filesize), segment->vmsize);
    if (error == 0 && (segment->initprot & PROT_WRITE) != 0 && end > segment->filesize) {
        memset(address + segment->filesize, 0, end - segment->filesize);
    }
    return error;
}

int darwin_image_map(darwin_image *image, int fd) {
    bool from_file = darwin_signature_register(image, fd);
    void *base = mmap(nullptr, image->size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED) {
        return errno;
    }
    image->base = (uintptr_t)base;
    bool as_bundle = image->header->filetype == MH_EXECUTE && image->has_objc;
    for (darwin_commands commands = darwin_image_commands(image->header); darwin_next_command(&commands);) {
        const struct segment_command_64 *segment = (const void *)commands.command;
        if (segment->cmd != LC_SEGMENT_64 || segment->initprot == 0 || segment->vmsize == 0) {
            continue;
        }
        uint8_t *address = (uint8_t *)base + (segment->vmaddr - image->vm_base);
        if ((segment->initprot & PROT_EXEC) == 0) {
            int error = map_data(image, fd, address, segment);
            if (error != 0) {
                return error;
            }
            continue;
        }
        if (from_file && segment->filesize != 0) {
            int error = map_file(image, fd, address, segment);
            if (error != 0 && error != EPERM && error != EACCES) {
                return error;
            }
            from_file = error == 0 && region_is_executable(address);
        } else {
            from_file = false;
        }
        int error = from_file ? protect_zero_pages(address, segment)
                              : map_copy(image, address, segment, as_bundle && address == base);
        if (error != 0) {
            return error;
        }
    }
    struct mach_header_64 *header = base;
    if (as_bundle && header->filetype != MH_BUNDLE) {
        if (mprotect(base, DARWIN_PAGE_SIZE, PROT_READ | PROT_WRITE) != 0) {
            return errno;
        }
        header->filetype = MH_BUNDLE;
        if (mprotect(base, DARWIN_PAGE_SIZE, PROT_READ | PROT_EXEC) != 0) {
            return errno;
        }
    }
    return 0;
}
