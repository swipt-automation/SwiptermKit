#include "shared/universal.h"

#include <errno.h>
#include <libkern/OSByteOrder.h>
#include <mach-o/fat.h>

bool darwin_is_universal(const void *bytes, size_t length) {
    uint32_t magic = length >= sizeof(magic) ? *(const uint32_t *)bytes : 0;
    return magic == FAT_CIGAM || magic == FAT_CIGAM_64;
}

static size_t arch_size(const struct fat_header *fat) {
    return fat->magic == FAT_CIGAM_64 ? sizeof(struct fat_arch_64) : sizeof(struct fat_arch);
}

size_t darwin_universal_header_size(const void *bytes, uint32_t count) {
    return sizeof(struct fat_header) + count * arch_size(bytes);
}

uint32_t darwin_slice_count(const void *bytes, size_t length) {
    const struct fat_header *fat = bytes;
    uint32_t count = length >= sizeof(*fat) ? OSSwapBigToHostInt32(fat->nfat_arch) : 0;
    return count <= (length - sizeof(*fat)) / arch_size(fat) ? count : 0;
}

darwin_slice darwin_slice_at(const void *bytes, uint32_t index) {
    const struct fat_header *fat = bytes;
    // Both start with the CPU type and subtype.
    const struct fat_arch *arch = (const void *)((const uint8_t *)(fat + 1) + index * arch_size(fat));
    darwin_slice result = {.type = (cpu_type_t)OSSwapBigToHostInt32(arch->cputype),
                           .subtype = (cpu_subtype_t)OSSwapBigToHostInt32(arch->cpusubtype)};
    if (fat->magic == FAT_CIGAM_64) {
        const struct fat_arch_64 *wide = (const void *)arch;
        result.offset = OSSwapBigToHostInt64(wide->offset);
        result.size = OSSwapBigToHostInt64(wide->size);
    } else {
        result.offset = OSSwapBigToHostInt32(arch->offset);
        result.size = OSSwapBigToHostInt32(arch->size);
    }
    return result;
}

int darwin_select_slice(const void *bytes, size_t length, size_t file_size, size_t *offset, size_t *size) {
    *offset = 0;
    *size = file_size;
    if (!darwin_is_universal(bytes, length)) {
        return 0;
    }
    uint32_t count = darwin_slice_count(bytes, length);
    if (count == 0) {
        return ENOEXEC;
    }
    bool found = false;
    for (uint32_t i = 0; i < count; ++i) {
        darwin_slice candidate = darwin_slice_at(bytes, i);
        if (candidate.type != CPU_TYPE_ARM64 || CPU_SUBTYPE_HAS_ARM64X1(candidate.subtype)) {
            continue;
        }
        if (candidate.offset > file_size || candidate.size > file_size - candidate.offset) {
            return ENOEXEC;
        }
        found = true;
        *offset = candidate.offset;
        *size = candidate.size;
        if ((candidate.subtype & ~CPU_SUBTYPE_MASK) != CPU_SUBTYPE_ARM64E) {
            break;
        }
    }
    return found ? 0 : EBADARCH;
}
