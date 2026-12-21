#include "darwin_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach-o/fat.h>
#include <stdlib.h>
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
                seg->filesize > image->slice_size - seg->fileoff) {
                return ENOEXEC;
            }
            image->section_count += seg->nsects;
            if (seg->initprot != 0 && seg->vmsize != 0) {
                if (seg->filesize > seg->vmsize) {
                    return ENOEXEC;
                }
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
    if (signature != nullptr && (uint64_t)signature->dataoff + signature->datasize > image->slice_size) {
        return ENOEXEC;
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

static uint32_t read_be32(const uint8_t *bytes) {
    return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) | ((uint32_t)bytes[2] << 8) | bytes[3];
}

static uint64_t read_be64(const uint8_t *bytes) {
    return ((uint64_t)read_be32(bytes) << 32) | read_be32(bytes + 4);
}

static void write_be32(uint8_t *bytes, uint32_t value) {
    bytes[0] = (uint8_t)(value >> 24);
    bytes[1] = (uint8_t)(value >> 16);
    bytes[2] = (uint8_t)(value >> 8);
    bytes[3] = (uint8_t)value;
}

static void write_be64(uint8_t *bytes, uint64_t value) {
    write_be32(bytes, (uint32_t)(value >> 32));
    write_be32(bytes + 4, (uint32_t)value);
}

enum {
    DARWIN_CSMAGIC_EMBEDDED_SIGNATURE = 0xfade0cc0,
    DARWIN_CSMAGIC_CODEDIRECTORY = 0xfade0c02,
    DARWIN_CSMAGIC_REQUIREMENTS = 0xfade0c01,
    DARWIN_CSMAGIC_BLOBWRAPPER = 0xfade0b01,
    DARWIN_CSSLOT_REQUIREMENTS = 2,
    DARWIN_CSSLOT_SIGNATURESLOT = 0x10000,
    DARWIN_CS_ADHOC = 0x2,
};

// CoreTrust rejects the macOS platform policy of Apple-signed guest binaries, and TXM strips
// execute permission from mappings whose CodeDirectory has CS_EXECSEG_MAIN_BINARY set.
// Build an in-memory ad-hoc signature with that bit cleared so the file can be mapped executable.
static uint8_t *adhoc_signature_blob(const uint8_t *signature, size_t length, size_t *output_length) {
    if (length < 12 || read_be32(signature) != DARWIN_CSMAGIC_EMBEDDED_SIGNATURE) {
        return nullptr;
    }
    uint32_t count = read_be32(signature + 8);
    if (count > (length - 12) / 8) {
        return nullptr;
    }
    bool has_cms = false;
    size_t total = 12 + ((size_t)count + 1) * 8;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t type = read_be32(signature + 12 + i * 8);
        uint32_t offset = read_be32(signature + 16 + i * 8);
        if (offset > length || length - offset < 8) {
            return nullptr;
        }
        uint32_t blob_length = read_be32(signature + offset + 4);
        if (blob_length < 8 || blob_length > length - offset) {
            return nullptr;
        }
        if (type == DARWIN_CSSLOT_SIGNATURESLOT) {
            has_cms = true;
            total += 8;
        } else if (type == DARWIN_CSSLOT_REQUIREMENTS && blob_length > 12) {
            total += 12;
        } else {
            total += blob_length;
        }
    }
    if (has_cms) {
        total -= 8;
    } else {
        total += 8;
    }
    uint8_t *output = calloc(1, total);
    if (output == nullptr) {
        return nullptr;
    }
    uint32_t output_count = count + (has_cms ? 0 : 1);
    size_t cursor = 12 + (size_t)output_count * 8;
    write_be32(output, DARWIN_CSMAGIC_EMBEDDED_SIGNATURE);
    write_be32(output + 4, (uint32_t)cursor);
    write_be32(output + 8, output_count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t type = read_be32(signature + 12 + i * 8);
        uint32_t offset = read_be32(signature + 16 + i * 8);
        const uint8_t *blob = signature + offset;
        uint32_t blob_length = read_be32(blob + 4);
        if (type == DARWIN_CSSLOT_SIGNATURESLOT) {
            static const uint8_t empty_wrapper[8] = {0xfa, 0xde, 0x0b, 0x01, 0, 0, 0, 8};
            write_be32(output + 12 + i * 8, type);
            write_be32(output + 16 + i * 8, (uint32_t)cursor);
            memcpy(output + cursor, empty_wrapper, sizeof(empty_wrapper));
            cursor += sizeof(empty_wrapper);
            continue;
        }
        write_be32(output + 12 + i * 8, type);
        write_be32(output + 16 + i * 8, (uint32_t)cursor);
        if (type == DARWIN_CSSLOT_REQUIREMENTS && blob_length > 12) {
            write_be32(output + cursor, DARWIN_CSMAGIC_REQUIREMENTS);
            write_be32(output + cursor + 4, 12);
            write_be32(output + cursor + 8, 0);
            cursor += 12;
            continue;
        }
        memcpy(output + cursor, blob, blob_length);
        if (read_be32(blob) == DARWIN_CSMAGIC_CODEDIRECTORY && blob_length >= 52) {
            uint32_t version = read_be32(blob + 8);
            uint32_t flags = read_be32(blob + 12);
            write_be32(output + cursor + 12, flags | DARWIN_CS_ADHOC);
            if (version >= 0x20200) {
                write_be32(output + cursor + 48, 0);
            }
            if (version >= 0x20400 && blob_length >= 88) {
                uint64_t exec_flags = read_be64(output + cursor + 80);
                write_be64(output + cursor + 80, exec_flags & ~(uint64_t)0x1);
            }
        }
        cursor += blob_length;
    }
    if (!has_cms) {
        static const uint8_t empty_wrapper[8] = {0xfa, 0xde, 0x0b, 0x01, 0, 0, 0, 8};
        write_be32(output + 12 + count * 8, DARWIN_CSSLOT_SIGNATURESLOT);
        write_be32(output + 16 + count * 8, (uint32_t)cursor);
        memcpy(output + cursor, empty_wrapper, sizeof(empty_wrapper));
        cursor += sizeof(empty_wrapper);
    }
    if (cursor != total) {
        free(output);
        return nullptr;
    }
    write_be32(output + 4, (uint32_t)total);
    *output_length = total;
    return output;
}

static bool register_signature(darwin_image *image, int fd) {
    const struct linkedit_data_command *signature = image->signature;
    if (signature == nullptr || signature->datasize == 0) {
        return false;
    }
    off_t file_start = (off_t)(image->slice - image->file);
    if (image->slice_size - signature->dataoff >= signature->datasize) {
        size_t blob_length = 0;
        uint8_t *blob = adhoc_signature_blob(image->slice + signature->dataoff, signature->datasize, &blob_length);
        if (blob != nullptr) {
            fsignatures_t sig = {
                .fs_file_start = file_start,
                .fs_blob_start = (void *)(uintptr_t)blob,
                .fs_blob_size = (unsigned)blob_length,
            };
            bool registered = fcntl(fd, F_ADDSIGS, &sig) == 0;
            free(blob);
            if (registered) {
                return true;
            }
        }
    }
    fsignatures_t sig = {
        .fs_file_start = file_start,
        .fs_blob_start = (void *)(uintptr_t)signature->dataoff,
        .fs_blob_size = signature->datasize,
    };
    return fcntl(fd, F_ADDFILESIGS_RETURN, &sig) == 0;
}

int darwin_map_segments(darwin_image *image, int fd) {
    const struct linkedit_data_command *signature = image->signature;
    bool file_exec = false;
    if (signature != nullptr && signature->datasize != 0) {
        file_exec = register_signature(image, fd);
    }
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
