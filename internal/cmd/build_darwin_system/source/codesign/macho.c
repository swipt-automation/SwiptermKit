#include "codesign.h"

#include <errno.h>
#include <fcntl.h>
#include <mach-o/arch.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static uint32_t swap32(bool swap, uint32_t value) {
    return swap ? __builtin_bswap32(value) : value;
}

static uint64_t swap64(bool swap, uint64_t value) {
    return swap ? __builtin_bswap64(value) : value;
}

uint32_t slice_u32(const macho_slice *slice, uint32_t value) {
    return swap32(slice->swap, value);
}

const uint8_t *slice_data(const macho_file *file, const macho_slice *slice) {
    return file->data + slice->offset;
}

size_t slice_signing_limit(const macho_slice *slice) {
    return slice->has_signature && slice->signature_offset != 0 ? slice->signature_offset : slice->size;
}

const char *architecture_name(cpu_type_t type, cpu_subtype_t subtype, char *buffer, size_t size) {
    const NXArchInfo *info = NXGetArchInfoFromCpuType(type, subtype & ~CPU_SUBTYPE_MASK);
    if (info != nullptr) {
        return info->name;
    }
    snprintf(buffer, size, "(%d:%d)", type, subtype & ~CPU_SUBTYPE_MASK);
    return buffer;
}

// The types MachORep accepts as code.
static bool code_filetype(uint32_t type) {
    switch (type) {
    case MH_EXECUTE:
    case MH_DYLIB:
    case MH_DYLINKER:
    case MH_BUNDLE:
    case MH_KEXT_BUNDLE:
    case MH_PRELOAD:
        return true;
    default:
        return false;
    }
}

static bool slice_header(const uint8_t *data, size_t size, macho_slice *slice) {
    if (size < sizeof(struct mach_header)) {
        return false;
    }
    uint32_t magic;
    memcpy(&magic, data, sizeof(magic));
    switch (magic) {
    case MH_MAGIC:
    case MH_CIGAM:
        slice->is64 = false;
        break;
    case MH_MAGIC_64:
    case MH_CIGAM_64:
        slice->is64 = true;
        break;
    default:
        return false;
    }
    slice->swap = magic == MH_CIGAM || magic == MH_CIGAM_64;
    slice->header_size = slice->is64 ? sizeof(struct mach_header_64) : sizeof(struct mach_header);
    if (size < slice->header_size) {
        return false;
    }
    const struct mach_header *header = (const struct mach_header *)data;
    slice->cpu_type = (cpu_type_t)swap32(slice->swap, (uint32_t)header->cputype);
    slice->cpu_subtype = (cpu_subtype_t)swap32(slice->swap, (uint32_t)header->cpusubtype);
    slice->filetype = swap32(slice->swap, header->filetype);
    slice->ncmds = swap32(slice->swap, header->ncmds);
    slice->sizeofcmds = swap32(slice->swap, header->sizeofcmds);
    return true;
}

static bool slice_commands(const uint8_t *data, macho_slice *slice) {
    if (slice->header_size + slice->sizeofcmds > slice->size) {
        return false;
    }
    const uint8_t *command = data + slice->header_size;
    const uint8_t *end = command + slice->sizeofcmds;
    bool swap = slice->swap;
    for (uint32_t index = 0; index < slice->ncmds; ++index) {
        if (end - command < (ptrdiff_t)sizeof(struct load_command)) {
            return false;
        }
        struct load_command header;
        memcpy(&header, command, sizeof(header));
        uint32_t kind = swap32(swap, header.cmd);
        uint32_t size = swap32(swap, header.cmdsize);
        if (size < sizeof(header) || size > (size_t)(end - command)) {
            return false;
        }
        switch (kind) {
        case LC_SEGMENT_64: {
            if (size < sizeof(struct segment_command_64)) {
                return false;
            }
            struct segment_command_64 segment;
            memcpy(&segment, command, sizeof(segment));
            if (strncmp(segment.segname, "__TEXT", sizeof(segment.segname)) == 0 && !slice->has_text) {
                slice->has_text = true;
                slice->text_offset = swap64(swap, segment.fileoff);
                slice->text_size = swap64(swap, segment.filesize);
                uint32_t sections = swap32(swap, segment.nsects);
                if (sizeof(segment) + (uint64_t)sections * sizeof(struct section_64) > size) {
                    return false;
                }
                for (uint32_t number = 0; number < sections; ++number) {
                    struct section_64 section;
                    memcpy(&section, command + sizeof(segment) + number * sizeof(section), sizeof(section));
                    if (strncmp(section.sectname, "__info_plist", sizeof(section.sectname)) == 0 &&
                        strncmp(section.segname, "__TEXT", sizeof(section.segname)) == 0) {
                        slice->has_info_plist = true;
                        slice->info_plist_offset = swap32(swap, section.offset);
                        slice->info_plist_size = swap64(swap, section.size);
                    }
                }
            }
            break;
        }
        case LC_SEGMENT: {
            if (size < sizeof(struct segment_command)) {
                return false;
            }
            struct segment_command segment;
            memcpy(&segment, command, sizeof(segment));
            if (strncmp(segment.segname, "__TEXT", sizeof(segment.segname)) == 0 && !slice->has_text) {
                slice->has_text = true;
                slice->text_offset = swap32(swap, segment.fileoff);
                slice->text_size = swap32(swap, segment.filesize);
                uint32_t sections = swap32(swap, segment.nsects);
                if (sizeof(segment) + (uint64_t)sections * sizeof(struct section) > size) {
                    return false;
                }
                for (uint32_t number = 0; number < sections; ++number) {
                    struct section section;
                    memcpy(&section, command + sizeof(segment) + number * sizeof(section), sizeof(section));
                    if (strncmp(section.sectname, "__info_plist", sizeof(section.sectname)) == 0 &&
                        strncmp(section.segname, "__TEXT", sizeof(section.segname)) == 0) {
                        slice->has_info_plist = true;
                        slice->info_plist_offset = swap32(swap, section.offset);
                        slice->info_plist_size = swap32(swap, section.size);
                    }
                }
            }
            break;
        }
        case LC_CODE_SIGNATURE: {
            if (size < sizeof(struct linkedit_data_command)) {
                return false;
            }
            struct linkedit_data_command signature;
            memcpy(&signature, command, sizeof(signature));
            slice->has_signature = true;
            slice->signature_offset = swap32(swap, signature.dataoff);
            slice->signature_size = swap32(swap, signature.datasize);
            break;
        }
        case LC_DYLIB_CODE_SIGN_DRS:
            slice->has_library_dependencies = true;
            break;
        case LC_UUID: {
            if (size < sizeof(struct uuid_command)) {
                return false;
            }
            struct uuid_command uuid;
            memcpy(&uuid, command, sizeof(uuid));
            if (!slice->has_uuid) {
                slice->has_uuid = true;
                memcpy(slice->uuid, uuid.uuid, sizeof(uuid.uuid));
            }
            break;
        }
        case LC_BUILD_VERSION: {
            if (size < sizeof(struct build_version_command)) {
                return false;
            }
            struct build_version_command version;
            memcpy(&version, command, sizeof(version));
            if (slice->has_version) {
                break;
            }
            slice->has_version = true;
            slice->platform = swap32(swap, version.platform);
            slice->min_version = swap32(swap, version.minos);
            slice->sdk_version = swap32(swap, version.sdk);
            break;
        }
        default:
            break;
        }
        command += size;
    }
    if (!slice->has_version) {
        // Without LC_BUILD_VERSION, the first minimum version command names the platform, as MachOBase::version reads.
        command = data + slice->header_size;
        for (uint32_t index = 0; index < slice->ncmds; ++index) {
            struct version_min_command version;
            struct load_command header;
            memcpy(&header, command, sizeof(header));
            uint32_t kind = swap32(swap, header.cmd);
            uint32_t platform = 0;
            bool found = true;
            switch (kind) {
            case LC_VERSION_MIN_MACOSX:
                platform = PLATFORM_MACOS;
                break;
            case LC_VERSION_MIN_IPHONEOS:
                platform = PLATFORM_IOS;
                break;
            case LC_VERSION_MIN_WATCHOS:
                platform = PLATFORM_WATCHOS;
                break;
            case LC_VERSION_MIN_TVOS:
                platform = PLATFORM_TVOS;
                break;
            default:
                found = false;
                break;
            }
            if (found && swap32(swap, header.cmdsize) >= sizeof(version)) {
                memcpy(&version, command, sizeof(version));
                slice->has_version = true;
                slice->platform = platform;
                slice->min_version = swap32(swap, version.version);
                slice->sdk_version = swap32(swap, version.sdk);
                break;
            }
            command += swap32(swap, header.cmdsize);
        }
    }
    return true;
}

int macho_open(const char *path, macho_file *file, file_kind *kind, failure *failure) {
    *file = (macho_file){};
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return fail(failure, errno);
    }
    struct stat info;
    if (fstat(fd, &info) != 0) {
        int error = errno;
        close(fd);
        return fail(failure, error);
    }
    if (S_ISDIR(info.st_mode)) {
        close(fd);
        return fail(failure, EISDIR);
    }
    size_t size = (size_t)info.st_size;
    uint8_t *data = malloc(size == 0 ? 1 : size);
    size_t done = 0;
    while (done < size) {
        ssize_t count = read(fd, data + done, size - done);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            int error = count < 0 ? errno : EIO;
            close(fd);
            free(data);
            return fail(failure, error);
        }
        done += (size_t)count;
    }
    close(fd);
    int status = macho_parse(data, size, file, kind, failure);
    file->path = strdup(path);
    return status;
}

int macho_parse(uint8_t *data, size_t size, macho_file *file, file_kind *kind, failure *failure) {
    *file = (macho_file){.data = data, .size = size};
    *kind = FILE_OTHER;
    if (file->size < 8) {
        return 0;
    }
    uint32_t magic = read_be32(file->data);
    if (magic == FAT_MAGIC || magic == FAT_MAGIC_64) {
        bool wide = magic == FAT_MAGIC_64;
        uint32_t count = read_be32(file->data + 4);
        size_t entry = wide ? sizeof(struct fat_arch_64) : sizeof(struct fat_arch);
        // Java class files share the magic; their version numbers make implausible architecture counts.
        if (count == 0 || count > 64 || 8 + count * entry > file->size) {
            return 0;
        }
        file->universal = true;
        file->count = count;
        file->slices = calloc(count, sizeof(macho_slice));
        for (uint32_t index = 0; index < count; ++index) {
            const uint8_t *arch = file->data + 8 + index * entry;
            macho_slice *slice = &file->slices[index];
            slice->offset = wide ? read_be64(arch + 8) : read_be32(arch + 8);
            slice->size = wide ? read_be64(arch + 16) : read_be32(arch + 12);
            if (slice->offset > file->size || slice->size > file->size - slice->offset) {
                return fail(failure, errSecCSBadObjectFormat);
            }
            if (!slice_header(file->data + slice->offset, slice->size, slice) ||
                slice->cpu_type != (cpu_type_t)read_be32(arch) ||
                !slice_commands(file->data + slice->offset, slice)) {
                return fail(failure, errSecCSBadObjectFormat);
            }
            slice->cpu_subtype = (cpu_subtype_t)read_be32(arch + 4);
        }
    } else {
        file->count = 1;
        file->slices = calloc(1, sizeof(macho_slice));
        macho_slice *slice = &file->slices[0];
        slice->size = file->size;
        if (!slice_header(file->data, file->size, slice)) {
            return 0;
        }
        if (!slice_commands(file->data, slice)) {
            return fail(failure, errSecCSBadObjectFormat);
        }
    }
    uint32_t type = file->slices[0].filetype;
    for (size_t index = 0; index < file->count; ++index) {
        if (file->slices[index].filetype != type) {
            return fail(failure, errSecCSBadObjectFormat);
        }
    }
    if (code_filetype(type)) {
        *kind = FILE_MACHO;
    }
    return 0;
}

void macho_close(macho_file *file) {
    free(file->path);
    free(file->data);
    free(file->slices);
    *file = (macho_file){};
}

size_t macho_native_slice(const macho_file *file) {
    if (!file->universal) {
        return 0;
    }
#if defined(__arm64e__)
    cpu_type_t type = CPU_TYPE_ARM64;
    cpu_subtype_t subtype = CPU_SUBTYPE_ARM64E;
#elif defined(__aarch64__)
    cpu_type_t type = CPU_TYPE_ARM64;
    cpu_subtype_t subtype = CPU_SUBTYPE_ARM64_ALL;
#else
    cpu_type_t type = CPU_TYPE_X86_64;
    cpu_subtype_t subtype = CPU_SUBTYPE_X86_64_ALL;
#endif
    struct fat_arch *arches = calloc(file->count, sizeof(struct fat_arch));
    for (size_t index = 0; index < file->count; ++index) {
        arches[index].cputype = file->slices[index].cpu_type;
        arches[index].cpusubtype = file->slices[index].cpu_subtype;
        arches[index].offset = (uint32_t)file->slices[index].offset;
        arches[index].size = (uint32_t)file->slices[index].size;
    }
    struct fat_arch *best = NXFindBestFatArch(type, subtype, arches, (uint32_t)file->count);
    size_t result = best == nullptr ? 0 : (size_t)(best - arches);
    free(arches);
    return result;
}

void macho_sorted(const macho_file *file, size_t *order) {
    for (size_t index = 0; index < file->count; ++index) {
        order[index] = index;
    }
    for (size_t index = 1; index < file->count; ++index) {
        for (size_t other = index; other > 0; --other) {
            const macho_slice *a = &file->slices[order[other - 1]];
            const macho_slice *b = &file->slices[order[other]];
            if (a->cpu_type < b->cpu_type || (a->cpu_type == b->cpu_type && a->cpu_subtype <= b->cpu_subtype)) {
                break;
            }
            size_t swap = order[other];
            order[other] = order[other - 1];
            order[other - 1] = swap;
        }
    }
}

// MARK: - Allocation

static char *allocation_error(const char *format, ...) __attribute__((format(printf, 1, 2)));

static char *allocation_error(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    char *message = nullptr;
    vasprintf(&message, format, arguments);
    va_end(arguments);
    return message;
}

typedef struct {
    uint8_t *command;
    bool is64;
} linkedit_segment;

// Locates __LINKEDIT and LC_CODE_SIGNATURE in a slice copied to `slice`, checking that __LINKEDIT ends inside it.
static bool slice_layout(uint8_t *slice, uint32_t size, linkedit_segment *linkedit, uint8_t **signature,
                         uint8_t **symtab, char **error) {
    macho_slice header = {};
    slice_header(slice, size, &header);
    bool swap = header.swap;
    if (!code_filetype(header.filetype) || header.filetype == MH_PRELOAD) {
        *error = allocation_error("mach-o filetype (%d) does not support code signing", header.filetype);
        return false;
    }
    uint8_t *commands = slice + header.header_size;
    uint8_t *end = commands + header.sizeofcmds;
    uint8_t *command = commands;
    *linkedit = (linkedit_segment){};
    *signature = nullptr;
    if (symtab != nullptr) {
        *symtab = nullptr;
    }
    for (uint32_t index = 0; index < header.ncmds; ++index) {
        struct load_command load;
        memcpy(&load, command, sizeof(load));
        uint32_t kind = swap32(swap, load.cmd);
        switch (kind) {
        case LC_CODE_SIGNATURE:
            *signature = command;
            break;
        case LC_SEGMENT:
            if (strncmp(((struct segment_command *)command)->segname, "__LINKEDIT", 16) == 0) {
                *linkedit = (linkedit_segment){command, false};
            }
            break;
        case LC_SEGMENT_64:
            if (strncmp(((struct segment_command_64 *)command)->segname, "__LINKEDIT", 16) == 0) {
                *linkedit = (linkedit_segment){command, true};
            }
            break;
        case LC_SYMTAB:
            if (symtab != nullptr) {
                *symtab = command;
            }
            break;
        default:
            break;
        }
        command += swap32(swap, load.cmdsize);
        if (command > end) {
            *error = allocation_error("malformed mach-o file, load command #%d is outside size of load commands",
                                      index);
            return false;
        }
    }
    if (linkedit->command == nullptr) {
        *error = allocation_error("malformed mach-o file, no __LINKEDIT segment");
        return false;
    }
    uint64_t linkedit_end;
    if (linkedit->is64) {
        struct segment_command_64 *segment = (struct segment_command_64 *)linkedit->command;
        if (__builtin_add_overflow(swap64(swap, segment->fileoff), swap64(swap, segment->filesize), &linkedit_end) ||
            size < linkedit_end) {
            *error = allocation_error("malformed mach-o file, __LINKEDIT segment extends past end of file");
            return false;
        }
    } else {
        struct segment_command *segment = (struct segment_command *)linkedit->command;
        uint32_t end32;
        if (__builtin_add_overflow(swap32(swap, segment->fileoff), swap32(swap, segment->filesize), &end32) ||
            size < end32) {
            *error = allocation_error("malformed mach-o file, __LINKEDIT segment extends past end of file");
            return false;
        }
    }
    return true;
}

static void linkedit_resize(uint8_t *slice, const linkedit_segment *linkedit, uint32_t new_size, bool vm,
                            bool swap) {
    (void)slice;
    if (linkedit->is64) {
        struct segment_command_64 *segment = (struct segment_command_64 *)linkedit->command;
        uint64_t size = new_size - swap64(swap, segment->fileoff);
        segment->filesize = swap64(swap, size);
        if (vm) {
            segment->vmsize = swap64(swap, (size + 0x3fff) & ~(uint64_t)0x3fff);
        }
    } else {
        struct segment_command *segment = (struct segment_command *)linkedit->command;
        uint32_t size = new_size - swap32(swap, segment->fileoff);
        segment->filesize = swap32(swap, size);
        if (vm) {
            segment->vmsize = swap32(swap, (size + 0x3fff) & ~(uint32_t)0x3fff);
        }
    }
}

// codesign_allocate's assure_signature_space: makes LC_CODE_SIGNATURE name `space` bytes at the end of __LINKEDIT.
static bool assure_space(uint8_t *slice, uint32_t space, uint32_t size, uint32_t *new_size, char **error) {
    linkedit_segment linkedit;
    uint8_t *signature;
    if (!slice_layout(slice, size, &linkedit, &signature, nullptr, error)) {
        return false;
    }
    macho_slice header = {};
    slice_header(slice, size, &header);
    bool swap = header.swap;
    if (signature != nullptr) {
        struct linkedit_data_command *command = (struct linkedit_data_command *)signature;
        uint32_t end;
        if (__builtin_add_overflow(swap32(swap, command->dataoff), swap32(swap, command->datasize), &end)) {
            *error = allocation_error("malformed mach-o file, LC_CODE_SIGNATURE offset + size overflows");
            return false;
        }
        if (end < size - 7) {
            *error = allocation_error("malformed mach-o file, LC_CODE_SIGNATURE does not point to end of file");
            return false;
        }
        command->datasize = swap32(swap, space);
        uint32_t old_size = *new_size;
        if (__builtin_add_overflow(swap32(swap, command->dataoff), space, new_size)) {
            *error = allocation_error("mew sigSpace causes overflow");
            return false;
        }
        if (*new_size < old_size) {
            memset(slice + *new_size, 0, old_size - *new_size);
        }
    } else {
        uint32_t first_section = 0;
        bool found = false;
        uint8_t *command = slice + header.header_size;
        for (uint32_t index = 0; index < header.ncmds && !found; ++index) {
            struct load_command load;
            memcpy(&load, command, sizeof(load));
            uint32_t kind = swap32(swap, load.cmd);
            if (kind == LC_SEGMENT) {
                struct segment_command *segment = (struct segment_command *)command;
                if (segment->fileoff == 0 && segment->filesize != 0 && segment->nsects != 0) {
                    first_section = swap32(swap, ((struct section *)(segment + 1))->offset);
                    found = true;
                }
            } else if (kind == LC_SEGMENT_64) {
                struct segment_command_64 *segment = (struct segment_command_64 *)command;
                if (segment->fileoff == 0 && segment->filesize != 0 && segment->nsects != 0) {
                    first_section = swap32(swap, ((struct section_64 *)(segment + 1))->offset);
                    found = true;
                }
            }
            command += swap32(swap, load.cmdsize);
        }
        if (found && header.sizeofcmds + sizeof(struct linkedit_data_command) > first_section) {
            *error = allocation_error("not enough room in load commands to add LC_CODE_SIGNATURE");
            return false;
        }
        struct mach_header *mach = (struct mach_header *)slice;
        struct linkedit_data_command *added =
            (struct linkedit_data_command *)(slice + header.header_size + header.sizeofcmds);
        mach->sizeofcmds = swap32(swap, header.sizeofcmds + (uint32_t)sizeof(struct linkedit_data_command));
        mach->ncmds = swap32(swap, header.ncmds + 1);
        added->cmd = swap32(swap, LC_CODE_SIGNATURE);
        added->cmdsize = swap32(swap, sizeof(struct linkedit_data_command));
        uint32_t append = (size + 15) & ~(uint32_t)15;
        added->dataoff = swap32(swap, append);
        added->datasize = swap32(swap, space);
        if (__builtin_add_overflow(append, space, new_size)) {
            *error = allocation_error("sigSpace + appendOffset overflows");
            return false;
        }
    }
    linkedit_resize(slice, &linkedit, *new_size, true, swap);
    return true;
}

// codesign_allocate's remove_signature_space.
static bool remove_space(uint8_t *slice, uint32_t size, uint32_t *new_size, char **error) {
    linkedit_segment linkedit;
    uint8_t *signature;
    uint8_t *symtab;
    if (!slice_layout(slice, size, &linkedit, &signature, &symtab, error)) {
        return false;
    }
    if (signature == nullptr) {
        return true;
    }
    macho_slice header = {};
    slice_header(slice, size, &header);
    bool swap = header.swap;
    struct linkedit_data_command *command = (struct linkedit_data_command *)signature;
    uint32_t end;
    if (__builtin_add_overflow(swap32(swap, command->dataoff), swap32(swap, command->datasize), &end)) {
        *error = allocation_error("malformed mach-o file, LC_CODE_SIGNATURE wraps around");
        return false;
    }
    if (end < size - 7) {
        *error = allocation_error("malformed mach-o file, LC_CODE_SIGNATURE does not point to end of file");
        return false;
    }
    if (end > *new_size) {
        *error = allocation_error("malformed mach-o file, LC_CODE_SIGNATURE points past the end of the mach-o");
        return false;
    }
    uint32_t offset = swap32(swap, command->dataoff);
    memset(slice + offset, 0, swap32(swap, command->datasize));
    *new_size = offset;
    memset(command, 0, sizeof(*command));
    struct mach_header *mach = (struct mach_header *)slice;
    mach->ncmds = swap32(swap, header.ncmds - 1);
    mach->sizeofcmds = swap32(swap, header.sizeofcmds - (uint32_t)sizeof(struct linkedit_data_command));
    uint8_t *commands_end = slice + header.header_size + header.sizeofcmds;
    uint8_t *next = signature + sizeof(struct linkedit_data_command);
    if (next < commands_end) {
        memmove(signature, next, (size_t)(commands_end - next));
        memset(commands_end - sizeof(struct linkedit_data_command), 0, sizeof(struct linkedit_data_command));
        if (symtab != nullptr && symtab > signature) {
            symtab -= sizeof(struct linkedit_data_command);
        }
    }
    if (symtab != nullptr) {
        // The string pool may have been padded so the signature starts 16-byte aligned.
        struct symtab_command *table = (struct symtab_command *)symtab;
        uint32_t pool_end = swap32(swap, table->stroff) + swap32(swap, table->strsize);
        if (*new_size > pool_end && *new_size <= pool_end + 12) {
            *new_size = pool_end;
        }
    }
    linkedit_resize(slice, &linkedit, *new_size, false, swap);
    return true;
}

int macho_allocate(const macho_file *file, const allocation *allocations, buffer *output, char **error) {
    if (file->size > UINT32_MAX) {
        *error = allocation_error("input file too large: %zu bytes", file->size);
        return -1;
    }
    bool remove = allocations[0].space == 0;
    for (size_t index = 0; index < file->count; ++index) {
        if ((allocations[index].space == 0) != remove) {
            *error = allocation_error("one architecture signaled removal while another signaled signing");
            return -1;
        }
        if ((allocations[index].space & 0xf) != 0) {
            *error = allocation_error("signature size not a multiple of 16");
            return -1;
        }
    }
    *output = (buffer){};
    if (!file->universal) {
        uint32_t size = (uint32_t)file->size;
        buffer_append(output, file->data, file->size);
        buffer_zero(output, allocations[0].space + 15);
        uint32_t new_size = remove ? size : size + allocations[0].space;
        bool done = remove ? remove_space(output->data, size, &new_size, error)
                           : assure_space(output->data, allocations[0].space, size, &new_size, error);
        if (!done) {
            buffer_free(output);
            return -1;
        }
        output->size = new_size;
        return 0;
    }
    if (read_be32(file->data) != FAT_MAGIC) {
        *error = allocation_error("64-bit universal files are not supported by codesign_allocate");
        return -1;
    }
    size_t worst = file->size;
    for (size_t index = 0; index < file->count; ++index) {
        worst += allocations[index].space + 15 + 0x4000;
    }
    buffer_zero(output, worst);
    memcpy(output->data, file->data, sizeof(struct fat_header));
    size_t position = 0x4000;
    uint32_t total = 0;
    for (size_t index = 0; index < file->count; ++index) {
        const macho_slice *slice = &file->slices[index];
        uint8_t *arch = output->data + sizeof(struct fat_header) + index * sizeof(struct fat_arch);
        memcpy(arch, file->data + sizeof(struct fat_header) + index * sizeof(struct fat_arch), sizeof(struct fat_arch));
        memcpy(output->data + position, file->data + slice->offset, slice->size);
        uint32_t new_size = remove ? (uint32_t)slice->size : (uint32_t)slice->size + allocations[index].space;
        bool done = remove ? remove_space(output->data + position, (uint32_t)slice->size, &new_size, error)
                           : assure_space(output->data + position, allocations[index].space, (uint32_t)slice->size,
                                          &new_size, error);
        if (!done) {
            buffer_free(output);
            return -1;
        }
        write_be32(arch + 8, (uint32_t)position);
        write_be32(arch + 12, new_size);
        write_be32(arch + 16, 14);
        total = (uint32_t)position + new_size;
        position += ((size_t)new_size + 0x3fff) & ~(size_t)0x3fff;
    }
    output->size = total;
    return 0;
}
