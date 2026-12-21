#include "darwin_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach-o/fat.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <unistd.h>

static int select_slice(const void *bytes, size_t length, size_t file_size, size_t *offset, size_t *size) {
    const struct fat_header *fat = bytes;
    if (length < sizeof(*fat)) {
        return ENOEXEC;
    }
    if (fat->magic != FAT_CIGAM) {
        *offset = 0;
        *size = file_size;
        return 0;
    }
    const struct fat_arch *arches = (const void *)(fat + 1);
    uint32_t count = OSSwapBigToHostInt32(fat->nfat_arch);
    if (count > (length - sizeof(*fat)) / sizeof(*arches)) {
        return ENOEXEC;
    }
    const struct fat_arch *selected = nullptr;
    for (uint32_t i = 0; i < count; ++i) {
        if (OSSwapBigToHostInt32(arches[i].cputype) == CPU_TYPE_ARM64) {
            selected = &arches[i];
            if ((OSSwapBigToHostInt32(arches[i].cpusubtype) & ~CPU_SUBTYPE_MASK) != CPU_SUBTYPE_ARM64E) {
                break;
            }
        }
    }
    if (selected == nullptr) {
        return EBADARCH;
    }
    *offset = OSSwapBigToHostInt32(selected->offset);
    *size = OSSwapBigToHostInt32(selected->size);
    return *offset > file_size || *size > file_size - *offset ? ENOEXEC : 0;
}

static int parse_header(darwin_image *image, size_t available) {
    const struct mach_header_64 *header = (const void *)image->slice;
    if (available < sizeof(*header) || header->magic != MH_MAGIC_64 ||
        header->sizeofcmds > image->slice_size - sizeof(*header)) {
        return ENOEXEC;
    }
    if (header->cputype != CPU_TYPE_ARM64) {
        return EBADARCH;
    }
    if ((header->cpusubtype & ~CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64E) {
        int subtype;
        size_t size = sizeof(subtype);
        if (sysctlbyname("hw.cpusubtype", &subtype, &size, nullptr, 0) < 0 || subtype != CPU_SUBTYPE_ARM64E) {
            return EBADARCH;
        }
    }
    image->header = header;
    if (header->sizeofcmds > available - sizeof(*header)) {
        return 0;
    }
    bool platform = false;
    const uint8_t *cursor = (const void *)(header + 1), *end = cursor + header->sizeofcmds;
    uint64_t low = UINT64_MAX, high = 0;
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        const struct load_command *lc = (const void *)cursor;
        if ((size_t)(end - cursor) < sizeof(*lc) || lc->cmdsize < sizeof(*lc) || lc->cmdsize > (size_t)(end - cursor)) {
            return ENOEXEC;
        }
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const void *)lc;
            if (lc->cmdsize < sizeof(*seg) || seg->nsects > (lc->cmdsize - sizeof(*seg)) / sizeof(struct section_64) ||
                seg->vmaddr > UINT64_MAX - seg->vmsize || seg->fileoff > image->slice_size ||
                seg->filesize > image->slice_size - seg->fileoff || seg->filesize > seg->vmsize) {
                return ENOEXEC;
            }
            image->section_count += seg->nsects;
            if (seg->initprot != 0 && seg->vmsize != 0) {
                if (seg->vmaddr < low) {
                    low = seg->vmaddr;
                }
                if (seg->vmaddr + seg->vmsize > high) {
                    high = seg->vmaddr + seg->vmsize;
                }
            }
        } else if (lc->cmd == LC_BUILD_VERSION && lc->cmdsize >= sizeof(struct build_version_command)) {
            platform = true;
            const struct build_version_command *version = (const void *)lc;
            if (version->platform == PLATFORM_MACOS) {
                image->macos = true;
                image->minimum_version = version->minos;
                image->sdk_version = version->sdk;
            }
        } else if (lc->cmd == LC_VERSION_MIN_MACOSX && lc->cmdsize >= sizeof(struct version_min_command)) {
            const struct version_min_command *version = (const void *)lc;
            image->macos = true;
            image->minimum_version = version->version;
            image->sdk_version = version->sdk;
        } else if (lc->cmd == LC_VERSION_MIN_IPHONEOS || lc->cmd == LC_VERSION_MIN_TVOS ||
                   lc->cmd == LC_VERSION_MIN_WATCHOS) {
            platform = true;
        } else if (lc->cmd == LC_CODE_SIGNATURE && lc->cmdsize >= sizeof(*image->signature)) {
            image->signature = (const void *)lc;
        } else if (lc->cmd == LC_MAIN && lc->cmdsize >= sizeof(struct entry_point_command)) {
            image->entry_offset = ((const struct entry_point_command *)lc)->entryoff;
        }
        cursor += lc->cmdsize;
    }
    if (high <= low ||
        (header->filetype == MH_EXECUTE && (!image->entry_offset || image->entry_offset >= high - low))) {
        return ENOEXEC;
    }
    image->macos |= !platform;
    const struct linkedit_data_command *signature = image->signature;
    if (signature == nullptr || signature->datasize == 0 ||
        (uint64_t)signature->dataoff + signature->datasize > image->slice_size) {
        return EBADEXEC;
    }
    image->vm_base = low;
    image->size = DARWIN_PAGE_ROUND(high - low);
    return 0;
}

int darwin_check_executable(int fd, void *page, size_t length, size_t file_size) {
    darwin_image image = {.slice = page};
    size_t offset;
    int error = select_slice(page, length, file_size, &offset, &image.slice_size);
    if (error) {
        return error;
    }
    if (offset) {
        ssize_t n = pread(fd, page, DARWIN_PAGE_SIZE, (off_t)offset);
        if (n < 0) {
            return errno;
        }
        length = (size_t)n;
    }
    error = parse_header(&image, length < image.slice_size ? length : image.slice_size);
    return error ? error : image.header->filetype == MH_EXECUTE ? 0 : ENOEXEC;
}

int darwin_read_image(darwin_image *image, int fd) {
    struct stat st;
    if (fstat(fd, &st) < 0) {
        return errno;
    }
    if (st.st_size < (off_t)sizeof(*image->header)) {
        return ENOEXEC;
    }
    image->dev = st.st_dev;
    image->ino = st.st_ino;
    image->file_size = (size_t)st.st_size;
    image->file = mmap(nullptr, image->file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (image->file == MAP_FAILED) {
        image->file = nullptr;
        return errno;
    }
    size_t offset;
    int error = select_slice(image->file, image->file_size, image->file_size, &offset, &image->slice_size);
    if (error != 0) {
        return error;
    }
    image->slice = image->file + offset;
    return parse_header(image, image->slice_size);
}

static bool region_is_executable(const void *address) {
    vm_address_t query = (vm_address_t)address;
    vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    kern_return_t kr = vm_region_64(mach_task_self(), &query, &size, VM_REGION_BASIC_INFO_64,
                                    (vm_region_info_t)&info, &count, &object);
    if (object != MACH_PORT_NULL) {
        mach_port_deallocate(mach_task_self(), object);
    }
    return kr == KERN_SUCCESS && query <= (vm_address_t)address && (info.protection & VM_PROT_EXECUTE) != 0;
}

static int map_exec_anonymous(const darwin_image *image, uint8_t *address, const struct segment_command_64 *seg,
                              bool patch_header) {
    size_t size = DARWIN_PAGE_ROUND(seg->vmsize);
    if (mmap(address, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) {
        return errno;
    }
    if (seg->filesize != 0) {
        memcpy(address, image->slice + seg->fileoff, seg->filesize);
    }
    if (patch_header) {
        ((struct mach_header_64 *)address)->filetype = MH_BUNDLE;
    }
    sys_icache_invalidate(address, seg->filesize);
    if (mprotect(address, size, seg->initprot) < 0) {
        return errno;
    }
    return 0;
}

int darwin_map_segments(darwin_image *image, int fd) {
    const struct linkedit_data_command *signature = image->signature;
    fsignatures_t sig = {
        .fs_file_start = image->slice - image->file,
        .fs_blob_start = (void *)(uintptr_t)signature->dataoff,
        .fs_blob_size = signature->datasize,
    };
    bool file_exec = fcntl(fd, F_ADDFILESIGS_RETURN, &sig) == 0;
    void *base = mmap(nullptr, image->size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED) {
        return errno;
    }
    image->base = (uintptr_t)base;
    bool patch_header = image->header->filetype == MH_EXECUTE && image->has_objc;
    bool header_patched = false;
    const uint8_t *cursor = (const void *)(image->header + 1);
    for (uint32_t i = 0; i < image->header->ncmds; ++i) {
        const struct load_command *lc = (const void *)cursor;
        cursor += lc->cmdsize;
        if (lc->cmd != LC_SEGMENT_64) {
            continue;
        }
        const struct segment_command_64 *seg = (const void *)lc;
        if (seg->initprot == 0 || seg->vmsize == 0) {
            continue;
        }
        uint8_t *address = (uint8_t *)base + (seg->vmaddr - image->vm_base);
        off_t offset = (image->slice - image->file) + (off_t)seg->fileoff;
        int prot = seg->initprot;
        if ((prot & PROT_EXEC) != 0) {
            bool mapped_file = false;
            if (file_exec && seg->filesize != 0) {
                if (mmap(address, seg->filesize, prot, MAP_PRIVATE | MAP_FIXED, fd, offset) != MAP_FAILED) {
                    if (region_is_executable(address)) {
                        size_t mapped = DARWIN_PAGE_ROUND(seg->filesize);
                        if (seg->vmsize > mapped && mprotect(address + mapped, seg->vmsize - mapped, prot) < 0) {
                            return errno;
                        }
                        mapped_file = true;
                    }
                } else if (errno != EPERM && errno != EACCES) {
                    return errno;
                }
            }
            if (!mapped_file) {
                file_exec = false;
                bool patch = patch_header && address == base;
                int error = map_exec_anonymous(image, address, seg, patch);
                if (error != 0) {
                    return error;
                }
                header_patched |= patch;
            }
            continue;
        }
        if (seg->filesize != 0 &&
            mmap(address, seg->filesize, prot, MAP_PRIVATE | MAP_FIXED, fd, offset) == MAP_FAILED) {
            return errno;
        }
        size_t mapped = DARWIN_PAGE_ROUND(seg->filesize);
        if (seg->vmsize > mapped && mprotect(address + mapped, seg->vmsize - mapped, prot) < 0) {
            return errno;
        }
        if ((prot & PROT_WRITE) != 0 && seg->vmsize > seg->filesize && mapped > seg->filesize) {
            memset(address + seg->filesize, 0, (mapped < seg->vmsize ? mapped : seg->vmsize) - seg->filesize);
        }
    }
    if (patch_header && !header_patched) {
        if (mprotect(base, DARWIN_PAGE_SIZE, PROT_READ | PROT_WRITE) < 0) {
            return errno;
        }
        ((struct mach_header_64 *)base)->filetype = MH_BUNDLE;
        if (mprotect(base, DARWIN_PAGE_SIZE, PROT_READ | PROT_EXEC) < 0) {
            return errno;
        }
    }
    return 0;
}

bool darwin_loader_supported(const char *probe_path) {
    int fd = open(probe_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    darwin_image image = {.has_objc = true};
    int error = darwin_read_image(&image, fd);
    if (error == 0) {
        error = darwin_map_segments(&image, fd);
    }
    close(fd);
    bool supported = false;
    if (error == 0) {
        int (*entry)(void) = (void *)(image.base + image.entry_offset);
        supported = entry() == 42;
    }
    if (image.base != 0) {
        munmap((void *)image.base, image.size);
    }
    if (image.file != nullptr) {
        munmap(image.file, image.file_size);
    }
    return supported;
}
