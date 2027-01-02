#include "runner/loader/macho.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/signature.h"
#include "runner/shim.h"
#include "runner/state.h"
#include "shared/allocation.h"
#include "shared/log.h"
#include "shared/universal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <unistd.h>

uint64_t darwin_read_uleb(const uint8_t **cursor, const uint8_t *end) {
    uint64_t result = 0;
    int shift = 0;
    while (*cursor < end) {
        uint8_t byte = *(*cursor)++;
        result |= (uint64_t)(byte & 0x7F) << shift;
        shift += 7;
        if ((byte & 0x80) == 0) {
            break;
        }
    }
    return result;
}

int64_t darwin_read_sleb(const uint8_t **cursor, const uint8_t *end) {
    int64_t result = 0;
    int shift = 0;
    uint8_t byte = 0;
    while (*cursor < end) {
        byte = *(*cursor)++;
        result |= (int64_t)(byte & 0x7F) << shift;
        shift += 7;
        if ((byte & 0x80) == 0) {
            break;
        }
    }
    if (shift < 64 && (byte & 0x40) != 0) {
        result |= -((int64_t)1 << shift);
    }
    return result;
}

static const struct dylib_command *identification(const struct mach_header_64 *header) {
    for (darwin_commands commands = darwin_image_commands(header); darwin_next_command(&commands);) {
        const struct dylib_command *dylib = (const void *)commands.command;
        if (dylib->cmd == LC_ID_DYLIB && dylib->cmdsize >= sizeof(*dylib)) {
            return dylib;
        }
    }
    return nullptr;
}

const char *darwin_install_name(const struct mach_header_64 *header) {
    const struct dylib_command *dylib = identification(header);
    return dylib != nullptr && dylib->dylib.name.offset < dylib->cmdsize
               ? (const char *)dylib + dylib->dylib.name.offset
               : nullptr;
}

uint32_t darwin_library_version(const struct mach_header_64 *header) {
    const struct dylib_command *dylib = identification(header);
    return dylib != nullptr ? dylib->dylib.current_version : 0;
}

// The DYLIB_USE_ flags of a command that loads a library.
static uint32_t library_use(const struct load_command *command) {
    const struct dylib_use_command *use = (const void *)command;
    if (use->cmdsize >= sizeof(*use) && use->marker == DYLIB_USE_MARKER && use->nameoff == sizeof(*use)) {
        return use->flags;
    }
    switch (command->cmd) {
    case LC_LOAD_WEAK_DYLIB:
        return DYLIB_USE_WEAK_LINK;
    case LC_REEXPORT_DYLIB:
        return DYLIB_USE_REEXPORT;
    case LC_LOAD_UPWARD_DYLIB:
        return DYLIB_USE_UPWARD;
    default:
        return 0;
    }
}

// MARK: - Universal files

typedef void (^slice_callback)(const struct mach_header *, uint64_t offset, size_t size, bool *stop);

static int visit_slices(const uint8_t *data, size_t length, slice_callback callback) {
    bool stop = false;
    if (darwin_is_universal(data, length)) {
        uint32_t count = darwin_slice_count(data, length);
        if (count == 0) {
            return EBADMACHO;
        }
        size_t headers = darwin_universal_header_size(data, count);
        for (uint32_t i = 0; i < count; ++i) {
            darwin_slice item = darwin_slice_at(data, i);
            if (item.offset < headers || item.size < sizeof(struct mach_header) || item.offset > length ||
                item.size > length - item.offset) {
                return EBADMACHO;
            }
        }
        for (uint32_t i = 0; callback != nullptr && !stop && i < count; ++i) {
            darwin_slice item = darwin_slice_at(data, i);
            callback((const void *)(data + item.offset), item.offset, (size_t)item.size, &stop);
        }
        return 0;
    }
    uint32_t magic = length >= sizeof(magic) ? *(const uint32_t *)data : 0;
    bool wide = magic == MH_MAGIC_64 || magic == MH_CIGAM_64;
    if (!wide && magic != MH_MAGIC && magic != MH_CIGAM) {
        return EFTYPE;
    }
    if (length < (wide ? sizeof(struct mach_header_64) : sizeof(struct mach_header))) {
        return EBADMACHO;
    }
    if (callback != nullptr) {
        callback((const struct mach_header *)data, 0, length, &stop);
    }
    return 0;
}

static int shim_macho_for_each_slice_in_fd(int fd, slice_callback callback) {
    if (!darwin_fd_visible(fd)) {
        return EBADF;
    }
    struct stat info;
    if (shim_fstat(fd, &info) != 0) {
        return errno;
    }
    size_t size = (size_t)info.st_size;
    void *data = darwin_fd_map(fd, size);
    if (data == MAP_FAILED) {
        return errno;
    }
    int error = visit_slices(data, size, callback);
    darwin_fd_unmap(data, size);
    return error;
}
DARWIN_SHIM(macho_for_each_slice_in_fd)

static int shim_macho_for_each_slice(const char *path, slice_callback callback) {
    int fd = shim_open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return errno;
    }
    int error = shim_macho_for_each_slice_in_fd(fd, callback);
    shim_close(fd);
    return error;
}
DARWIN_SHIM(macho_for_each_slice)

// MARK: - Images

DARWIN_PROCESS_LOCAL static _Atomic int cached_cpusubtype = -1;

static int host_cpusubtype(void) {
    int subtype = atomic_load_explicit(&cached_cpusubtype, memory_order_relaxed);
    if (subtype == -1) {
        int value = 0;
        size_t size = sizeof(value);
        subtype = sysctlbyname("hw.cpusubtype", &value, &size, nullptr, 0) == 0 ? value : -2;
        atomic_store_explicit(&cached_cpusubtype, subtype, memory_order_relaxed);
    }
    return subtype;
}

static int parse_header(darwin_image *image, size_t available) {
    const struct mach_header_64 *header = (const void *)image->slice;
    if (available < sizeof(*header) || header->magic != MH_MAGIC_64 ||
        header->sizeofcmds > image->slice_size - sizeof(*header)) {
        return ENOEXEC;
    }
    if (header->cputype != CPU_TYPE_ARM64 || CPU_SUBTYPE_HAS_ARM64X1(header->cpusubtype)) {
        return EBADARCH;
    }
    if ((header->cpusubtype & ~CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64E && !CPU_SUBTYPE_HAS_ARM64E(host_cpusubtype())) {
        return EBADARCH;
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

int darwin_check_executable(int fd, void *page, size_t length, size_t file_size, darwin_jit_traits *jit) {
    darwin_image image = {.slice = page};
    size_t offset;
    int error = darwin_select_slice(page, length, file_size, &offset, &image.slice_size);
    if (error) {
        return error;
    }
    if (offset) {
        ssize_t n = darwin_fd_pread(fd, page, DARWIN_PAGE_SIZE, (off_t)offset);
        if (n < 0) {
            return errno;
        }
        length = (size_t)n;
    }
    size_t available = length < image.slice_size ? length : image.slice_size;
    error = parse_header(&image, available);
    if (error || image.header->filetype != MH_EXECUTE) {
        return error ?: ENOEXEC;
    }
    *jit = (darwin_jit_traits){};
#ifdef DARWIN_WORKER
    if (image.header->sizeofcmds <= available - sizeof(*image.header)) {
        for (darwin_commands commands = darwin_image_commands(image.header); darwin_next_command(&commands);) {
            const struct uuid_command *uuid = (const void *)commands.command;
            if (uuid->cmd == LC_UUID && uuid->cmdsize >= sizeof(*uuid)) {
                uuid_copy(jit->build, uuid->uuid);
            }
        }
        if (image.signature != nullptr) {
            darwin_signature_read_jit(fd, (off_t)(offset + image.signature->dataoff), image.signature->datasize, jit);
        }
    }
#endif
    return 0;
}

int darwin_image_read(darwin_image *image, int fd) {
    struct stat st;
    if (shim_fstat(fd, &st) < 0) {
        return errno;
    }
    if (st.st_size < (off_t)sizeof(*image->header)) {
        return ENOEXEC;
    }
    image->dev = st.st_dev;
    image->ino = st.st_ino;
    image->mtime = st.st_mtimespec;
    image->ctime = st.st_ctimespec;
    image->file_size = (size_t)st.st_size;
    image->file = darwin_fd_map(fd, image->file_size);
    if (image->file == MAP_FAILED) {
        image->file = nullptr;
        return errno;
    }
    size_t offset;
    int error = darwin_select_slice(image->file, image->file_size, image->file_size, &offset, &image->slice_size);
    if (error != 0) {
        return error;
    }
    image->slice = image->file + offset;
    return parse_header(image, image->slice_size);
}

bool darwin_image_parse(darwin_image *image, char **error_message) {
    const struct mach_header_64 *header = image->header;
    if (header->filetype != MH_EXECUTE && header->filetype != MH_DYLIB && header->filetype != MH_BUNDLE) {
        darwin_set_error(error_message, "%s: unsupported Mach-O file type %u", image->path, header->filetype);
        return false;
    }
    image->sections = runtime_calloc(image->section_count, sizeof(*image->sections));
    uint32_t section_count = 0;
    image->deps = runtime_calloc(header->ncmds, sizeof(darwin_dep));
    image->rpaths = runtime_calloc(header->ncmds, sizeof(char *));
    for (darwin_commands commands = darwin_image_commands(header); darwin_next_command(&commands);) {
        const struct load_command *command = commands.command;
        switch (command->cmd) {
        case LC_SEGMENT_64: {
            const struct segment_command_64 *segment = (const void *)command;
            memcpy(&image->sections[section_count], segment + 1, segment->nsects * sizeof(struct section_64));
            section_count += segment->nsects;
            break;
        }
        case LC_LOAD_DYLIB:
        case LC_LOAD_WEAK_DYLIB:
        case LC_REEXPORT_DYLIB:
        case LC_LOAD_UPWARD_DYLIB:
        case LC_LAZY_LOAD_DYLIB: {
            const struct dylib_command *dylib = (const void *)command;
            darwin_dep *dep = &image->deps[image->dep_count++];
            dep->name = (const char *)command + dylib->dylib.name.offset;
            uint32_t use = library_use(command);
            dep->weak = use & DYLIB_USE_WEAK_LINK;
            dep->reexport = use & DYLIB_USE_REEXPORT;
            dep->upward = use & DYLIB_USE_UPWARD;
            break;
        }
        case LC_ID_DYLIB: {
            const struct dylib_command *dylib = (const void *)command;
            image->install_name = (const char *)command + dylib->dylib.name.offset;
            break;
        }
        case LC_RPATH: {
            const struct rpath_command *rpath = (const void *)command;
            image->rpaths[image->rpath_count++] = (char *)command + rpath->path.offset;
            break;
        }
        case LC_DYLD_CHAINED_FIXUPS:
            image->chained_fixups = (const void *)command;
            break;
        case LC_DYLD_EXPORTS_TRIE: {
            const struct linkedit_data_command *trie = (const void *)command;
            image->exports = image->slice + trie->dataoff;
            image->exports_size = trie->datasize;
            break;
        }
        case LC_DYLD_INFO:
        case LC_DYLD_INFO_ONLY: {
            image->has_opcode_fixups = true;
            image->dyld_info = (const void *)command;
            if (image->dyld_info->export_size != 0) {
                image->exports = image->slice + image->dyld_info->export_off;
                image->exports_size = image->dyld_info->export_size;
            }
            break;
        }
        default:
            break;
        }
    }

    uint64_t low = image->vm_base;
    uint64_t tlv_low = UINT64_MAX, tlv_high = 0, tlv_init_end = 0;
    for (uint32_t index = 0; index < section_count; ++index) {
        const struct section_64 *section = &image->sections[index];
        uint32_t type = section->flags & SECTION_TYPE;
        if (type == S_THREAD_LOCAL_REGULAR || type == S_THREAD_LOCAL_ZEROFILL) {
            tlv_low = section->addr < tlv_low ? section->addr : tlv_low;
            tlv_high = section->addr + section->size > tlv_high ? section->addr + section->size : tlv_high;
            if (type == S_THREAD_LOCAL_REGULAR && section->addr + section->size > tlv_init_end) {
                tlv_init_end = section->addr + section->size;
            }
        }
        if (strncmp(section->sectname, "__eh_frame", 16) == 0) {
            image->eh_frame = section->addr - low;
            image->eh_frame_size = section->size;
        } else if (strncmp(section->sectname, "__unwind_info", 16) == 0) {
            image->unwind_info = section->addr - low;
            image->unwind_info_size = section->size;
        } else if (strncmp(section->sectname, "__swift5_", 9) == 0) {
            image->has_objc = true;
        } else {
            static const char *const definitions[] = {"__objc_classlist", "__objc_nlclslist", "__objc_catlist",
                                                      "__objc_catlist2",  "__objc_nlcatlist", "__objc_protolist"};
            for (size_t name = 0; name < sizeof(definitions) / sizeof(definitions[0]); ++name) {
                image->has_objc |= strncmp(section->sectname, definitions[name], 16) == 0;
            }
        }
    }
    if (tlv_high != 0) {
        image->tlv_start = tlv_low - low;
        image->tlv_size = tlv_high - tlv_low;
        image->tlv_init_size = tlv_init_end > tlv_low ? tlv_init_end - tlv_low : 0;
    }
    return true;
}
