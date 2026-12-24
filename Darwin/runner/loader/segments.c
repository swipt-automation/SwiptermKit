#include "runner/loader/macho.h"
#include "runner/loader/signature.h"
#include "runner/state.h"
#include "shared/log.h"

#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <unistd.h>

darwin_mapping_prepare_fn darwin_mapping_prepare;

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

static int map_file(const darwin_mapping *mapping, uint8_t *address, const struct segment_command_64 *segment,
                    bool is_code) {
    if (segment->filesize == 0) {
        return 0;
    }
#ifdef DARWIN_WORKER
    if (is_code) {
        off_t offset = mapping->slice_offset + (off_t)segment->fileoff;
        if (mapping->slot_base != 0) {
            return arena_map_image_code(mapping->image_id, address, segment->filesize, segment->initprot, mapping->fd,
                                        offset);
        }
        return arena_map_code(address, segment->filesize, segment->initprot, mapping->fd, offset);
    }
    off_t offset = mapping->source_slice_offset + (off_t)segment->fileoff;
    if (mapping->slot_base != 0) {
        return arena_map_image_data(address, segment->filesize, segment->initprot, mapping->source_fd, offset);
    }
    return mmap(address, segment->filesize, segment->initprot, MAP_PRIVATE | MAP_FIXED, mapping->source_fd, offset) ==
                   MAP_FAILED
               ? errno
               : 0;
#else
    (void)is_code;
    off_t offset = mapping->slice_offset + (off_t)segment->fileoff;
    return mmap(address, segment->filesize, segment->initprot, MAP_PRIVATE | MAP_FIXED, mapping->fd, offset) ==
                   MAP_FAILED
               ? errno
               : 0;
#endif
}

static int map_copy(const darwin_image *image, const darwin_mapping *mapping, uint8_t *address,
                    const struct segment_command_64 *segment, bool as_bundle) {
    size_t size = DARWIN_PAGE_ROUND(segment->vmsize);
#ifdef DARWIN_WORKER
    if (mapping->slot_base != 0) {
        int error = arena_map_image_data(address, size, PROT_READ | PROT_WRITE, -1, 0);
        if (error != 0) {
            return error;
        }
    } else if (mmap(address, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) {
        return errno;
    }
#else
    (void)mapping;
    if (mmap(address, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) {
        return errno;
    }
#endif
    memcpy(address, image->slice + segment->fileoff, segment->filesize);
    if (as_bundle) {
        ((struct mach_header_64 *)address)->filetype = MH_BUNDLE;
    }
    sys_icache_invalidate(address, segment->filesize);
    return mprotect(address, size, segment->initprot) == 0 ? 0 : errno;
}

static int map_data(const darwin_mapping *mapping, uint8_t *address, const struct segment_command_64 *segment) {
    int error = map_file(mapping, address, segment, false);
    if (error == 0) {
        error = protect_zero_pages(address, segment);
    }
    size_t end = MIN(DARWIN_PAGE_ROUND(segment->filesize), segment->vmsize);
    if (error == 0 && (segment->initprot & PROT_WRITE) != 0 && end > segment->filesize) {
        memset(address + segment->filesize, 0, end - segment->filesize);
    }
    return error;
}

static int map_segments(darwin_image *image, const darwin_mapping *mapping, bool from_file, char **error_message) {
    void *base;
#ifdef DARWIN_WORKER
    bool in_slot = mapping->slot_base != 0;
    bool exec_cached = in_slot && mapping->exec_cached;
    bool persistent_ok = in_slot && !exec_cached;
    bool mapped_exec = false;
    if (in_slot) {
        int error = exec_cached ? arena_activate_cached_image(mapping->image_id)
                                : arena_begin_image(mapping->image_id, mapping->slot_base, mapping->slot_size);
        if (error != 0) {
            return darwin_error(error_message, "reserve", "the address space", error);
        }
        base = (void *)mapping->slot_base;
    } else {
        base = mmap(nullptr, image->size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (base == MAP_FAILED) {
            return darwin_error(error_message, "reserve", "the address space", errno);
        }
    }
#else
    base = mmap(nullptr, image->size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED) {
        return darwin_error(error_message, "reserve", "the address space", errno);
    }
#endif
    image->base = (uintptr_t)base;
    bool as_bundle = image->header->filetype == MH_EXECUTE && image->has_objc;
    for (darwin_commands commands = darwin_image_commands(image->header); darwin_next_command(&commands);) {
        const struct segment_command_64 *segment = (const void *)commands.command;
        if (segment->cmd != LC_SEGMENT_64 || segment->initprot == 0 || segment->vmsize == 0) {
            continue;
        }
        uint8_t *address = (uint8_t *)base + (segment->vmaddr - image->vm_base);
        char name[sizeof(segment->segname) + 1];
        strlcpy(name, segment->segname, sizeof(name));
        if ((segment->initprot & PROT_EXEC) == 0) {
            int error = map_data(mapping, address, segment);
            if (error != 0) {
#ifdef DARWIN_WORKER
                if (mapped_exec) {
                    worker_taint();
                }
#endif
                return darwin_error(error_message, "map", name, error);
            }
            continue;
        }
#ifdef DARWIN_WORKER
        if (exec_cached) {
            continue;
        }
#endif
        if (from_file && segment->filesize != 0) {
            int error = map_file(mapping, address, segment, true);
            bool denied = error == 0 && !region_is_executable(address);
            if (denied) {
                error = EPERM;
#ifdef DARWIN_WORKER
                if (in_slot) {
                    arena_undo_image_code(mapping->image_id, (uintptr_t)address);
                }
#endif
            }
            if (error != 0 && ((error != EPERM && error != EACCES) || !mapping->allow_anonymous)) {
#ifdef DARWIN_WORKER
                if (mapped_exec) {
                    worker_taint();
                }
#endif
                return darwin_error(error_message, denied ? "execute" : "map", name, error);
            }
            from_file = error == 0;
#ifdef DARWIN_WORKER
            if (from_file) {
                mapped_exec = true;
            }
#endif
        } else {
            from_file = false;
        }
        if (!from_file && !mapping->allow_anonymous) {
#ifdef DARWIN_WORKER
            if (mapped_exec) {
                worker_taint();
            }
#endif
            return darwin_error(error_message, "execute", name, EPERM);
        }
#ifdef DARWIN_WORKER
        if (!from_file || segment->vmsize > DARWIN_PAGE_ROUND(segment->filesize)) {
            persistent_ok = false;
            worker_taint();
        }
#endif
        int error = from_file ? protect_zero_pages(address, segment)
                              : map_copy(image, mapping, address, segment, as_bundle && address == base);
        if (error != 0) {
#ifdef DARWIN_WORKER
            if (mapped_exec) {
                worker_taint();
            }
#endif
            return darwin_error(error_message, "map", name, error);
        }
    }
    struct mach_header_64 *header = base;
    if (as_bundle && header->filetype != MH_BUNDLE) {
        if (mprotect(base, DARWIN_PAGE_SIZE, PROT_READ | PROT_WRITE) != 0) {
#ifdef DARWIN_WORKER
            if (mapped_exec) {
                worker_taint();
            }
#endif
            return darwin_error(error_message, "change", "the Mach-O header", errno);
        }
        header->filetype = MH_BUNDLE;
        if (mprotect(base, DARWIN_PAGE_SIZE, PROT_READ | PROT_EXEC) != 0) {
#ifdef DARWIN_WORKER
            if (mapped_exec) {
                worker_taint();
            }
#endif
            return darwin_error(error_message, "execute", "the Mach-O header", errno);
        }
    }
#ifdef DARWIN_WORKER
    if (persistent_ok) {
        int error = arena_commit_persistent_image(mapping->image_id, &mapping->source_key, mapping->fd);
        if (error != 0) {
            worker_taint();
            return darwin_error(error_message, "record", "the code mapping", error);
        }
    } else if (in_slot && mapped_exec) {
        int error = arena_record_image_port(mapping->image_id, mapping->fd);
        if (error != 0) {
            return darwin_error(error_message, "record", "the code mapping", error);
        }
    }
#endif
    return 0;
}

int darwin_image_map(darwin_image *image, int fd, char **error_message) {
    darwin_mapping mapping = {
        .fd = fd,
        .slice_offset = image->slice - image->file,
        .allow_anonymous = true,
#ifdef DARWIN_WORKER
        .source_fd = fd,
        .source_slice_offset = image->slice - image->file,
#endif
    };
    int error =
        darwin_mapping_prepare == nullptr ? ENOTSUP : darwin_mapping_prepare(image, fd, &mapping, error_message);
    if (error == ENOTSUP) {
        return map_segments(image, &mapping, darwin_signature_register(image, fd), error_message);
    }
    if (error != 0) {
        return darwin_error(error_message, "sign", "the file", error);
    }
    bool from_file = true;
#ifdef DARWIN_WORKER
    if (!mapping.exec_cached && mapping.allow_anonymous) {
        from_file = darwin_signature_register(image, mapping.fd);
    }
#endif
    error = map_segments(image, &mapping, from_file, error_message);
    if (mapping.fd != fd) {
        close(mapping.fd);
    }
    return error;
}
