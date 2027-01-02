#include "darwin_broker.h"
#include "darwin_worker.h"

#include "shared/log.h"
#include "shared/mach_vm_compat.h"
#include "shared/region.h"
#include "worker/layout.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach/mach_error.h>
#include <mach-o/dyld.h>
#include <mach-o/fixup-chains.h>
#include <mach-o/loader.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static uint64_t arena_base;
static size_t arena_size;
static kern_return_t arena_result;

static bool reserve(uint64_t base, size_t size) {
    mach_vm_address_t address = base;
    arena_result = mach_vm_allocate(mach_task_self(), &address, size, VM_FLAGS_FIXED);
    if (arena_result != KERN_SUCCESS) {
        return false;
    }
    arena_result = mach_vm_protect(mach_task_self(), address, size, false, VM_PROT_NONE);
    if (arena_result != KERN_SUCCESS) {
        mach_vm_deallocate(mach_task_self(), address, size);
        return false;
    }
    arena_base = base;
    arena_size = size;
    return true;
}

// Ahead of main(), before the heap can grow into the range. Every worker probes the same deterministic addresses in
// order so parent and forked child always land on the same arena base (including on 64 GiB VA iOS 17 iPhones).
__attribute__((constructor)) static void reserve_arena(void) {
#if TARGET_OS_IPHONE
    if (reserve(ARENA_BASE_DEFAULT, ARENA_SIZE_EXTENDED)) {
        return;
    }
#endif
    static const uint64_t candidates[] = {
        ARENA_BASE_DEFAULT,
        0x0800000000ULL,
        0x0a00000000ULL,
        0x0400000000ULL,
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(*candidates); ++i) {
        if (reserve(candidates[i], ARENA_SIZE)) {
            return;
        }
    }
}

// The kernel may map code that it does not trust without the permission to execute it.
static int check_executable(uintptr_t address, const char *name, char **error_message) {
    darwin_region region;
    kern_return_t result = darwin_region_at(address, &region);
    if (result != KERN_SUCCESS) {
        darwin_set_error(error_message, "inspect %s: %s (%d)", name, mach_error_string(result), result);
        return EFAULT;
    }
    if (!(region.info.protection & VM_PROT_EXECUTE)) {
        darwin_set_error(error_message, "map %s: not executable (protection %d of %d)", name, region.info.protection,
                         region.info.max_protection);
        return EPERM;
    }
    return 0;
}

static int map_segment(const struct segment_command_64 *segment, int fd, char **error_message) {
    char name[sizeof(segment->segname) + 1] = {};
    memcpy(name, segment->segname, sizeof(segment->segname));
    uint8_t *address = (uint8_t *)arena_base + segment->vmaddr;
    size_t file_size = DARWIN_PAGE_ROUND(segment->filesize);
    if (segment->vmaddr + segment->vmsize > ARENA_CONTROL_OFFSET - ARENA_MODULE_OFFSET) {
        return darwin_error(error_message, "place", name, ENOEXEC);
    }
    bool executable = segment->initprot & VM_PROT_EXECUTE;
    int protection = PROT_READ | (executable ? PROT_EXEC : PROT_WRITE);
    if ((file_size &&
         mmap(address, file_size, protection, MAP_PRIVATE | MAP_FIXED, fd, (off_t)segment->fileoff) == MAP_FAILED) ||
        (segment->vmsize > file_size && mmap(address + file_size, segment->vmsize - file_size, protection,
                                             MAP_PRIVATE | MAP_FIXED | MAP_ANON, -1, 0) == MAP_FAILED)) {
        return darwin_error(error_message, "map", name, errno);
    }
    return executable ? check_executable((uintptr_t)address, name, error_message) : 0;
}

static void apply_chain(uint64_t *pointer, void *const *imports) {
    for (;;) {
        struct dyld_chained_ptr_64_bind bind;
        struct dyld_chained_ptr_64_rebase rebase;
        memcpy(&bind, pointer, sizeof(bind));
        memcpy(&rebase, pointer, sizeof(rebase));
        *pointer = bind.bind ? (uint64_t)imports[bind.ordinal] + bind.addend
                             : arena_base + (rebase.target | (uint64_t)rebase.high8 << 56);
        if (!rebase.next) {
            return;
        }
        pointer = (uint64_t *)((uintptr_t)pointer + rebase.next * 4);
    }
}

static int apply_fixups(const uint8_t *data, char **error_message) {
    const struct dyld_chained_fixups_header *header = (const void *)data;
    if (header->fixups_version != 0 || header->imports_format != DYLD_CHAINED_IMPORT || header->symbols_format != 0) {
        darwin_set_error(error_message, "apply fixups: unsupported version %u, imports %u, symbols %u",
                         header->fixups_version, header->imports_format, header->symbols_format);
        return ENOEXEC;
    }
    const struct dyld_chained_import *names = (const void *)(data + header->imports_offset);
    void **imports = malloc(header->imports_count * sizeof(*imports));
    for (uint32_t index = 0; index < header->imports_count; ++index) {
        const char *name = (const char *)data + header->symbols_offset + names[index].name_offset;
        imports[index] = dlsym(RTLD_DEFAULT, name + 1);
        if (!imports[index] && !names[index].weak_import) {
            darwin_set_error(error_message, "apply fixups: %s not found", name);
            free(imports);
            return ENOENT;
        }
    }
    const struct dyld_chained_starts_in_image *starts = (const void *)(data + header->starts_offset);
    for (uint32_t segment = 0; segment < starts->seg_count; ++segment) {
        if (!starts->seg_info_offset[segment]) {
            continue;
        }
        const struct dyld_chained_starts_in_segment *info =
            (const void *)((const uint8_t *)starts + starts->seg_info_offset[segment]);
        if (info->pointer_format != DYLD_CHAINED_PTR_64_OFFSET) {
            darwin_set_error(error_message, "apply fixups: unsupported pointer format %u", info->pointer_format);
            free(imports);
            return ENOEXEC;
        }
        for (uint16_t page = 0; page < info->page_count; ++page) {
            if (info->page_start[page] != DYLD_CHAINED_PTR_START_NONE) {
                apply_chain((uint64_t *)(arena_base + info->segment_offset + (size_t)page * info->page_size +
                                         info->page_start[page]),
                            imports);
            }
        }
    }
    free(imports);
    return 0;
}

static int map_module(const uint8_t *file, int fd, const char *path, darwin_worker_entry *entry, char **error_message) {
    const struct mach_header_64 *header = (const void *)file;
    const struct linkedit_data_command *fixups = nullptr;
    const struct load_command *command = (const void *)(header + 1);
    for (uint32_t index = 0; index < header->ncmds; ++index) {
        if (command->cmd == LC_CODE_SIGNATURE) {
            const struct linkedit_data_command *signature = (const void *)command;
            fsignatures_t request = {.fs_blob_start = (void *)(uintptr_t)signature->dataoff,
                                     .fs_blob_size = signature->datasize};
            if (fcntl(fd, F_ADDFILESIGS_RETURN, &request) != 0) {
                return darwin_error(error_message, "register the signature of", path, errno);
            }
        } else if (command->cmd == LC_DYLD_CHAINED_FIXUPS) {
            fixups = (const void *)command;
        }
        command = (const void *)((const uint8_t *)command + command->cmdsize);
    }
    const struct segment_command_64 *constants = nullptr;
    command = (const void *)(header + 1);
    for (uint32_t index = 0; index < header->ncmds; ++index) {
        const struct segment_command_64 *segment = (const void *)command;
        if (command->cmd == LC_SEGMENT_64 && strcmp(segment->segname, SEG_LINKEDIT) != 0) {
            int error = map_segment(segment, fd, error_message);
            if (error) {
                return error;
            }
            if (segment->flags & SG_READ_ONLY) {
                constants = segment;
            }
        }
        command = (const void *)((const uint8_t *)command + command->cmdsize);
    }
    if (!fixups || !constants) {
        return darwin_error(error_message, "find the fixups of", path, ENOEXEC);
    }
    int error = apply_fixups(file + fixups->dataoff, error_message);
    if (error) {
        return error;
    }
    const struct section_64 *sections = (const void *)(constants + 1);
    for (uint32_t index = 0; index < constants->nsects; ++index) {
        if (strncmp(sections[index].sectname, "__darwin_entry", sizeof(sections[index].sectname)) == 0) {
            *entry = *(const darwin_worker_entry *)(arena_base + sections[index].addr);
        }
    }
    if (!*entry) {
        return darwin_error(error_message, "find the entry of", path, ENOEXEC);
    }
    return mprotect((void *)(arena_base + constants->vmaddr), constants->vmsize, PROT_READ) == 0
               ? 0
               : darwin_error(error_message, "protect the constants of", path, errno);
}

static int load_module(darwin_worker_entry *entry, char **error_message) {
    static const char module[] = "Frameworks/libdarwin_runner.dylib";
    char path[PATH_MAX];
    uint32_t size = sizeof(path);
    if (!arena_size) {
        darwin_set_error(error_message, "reserve the arena at %#llx: %s (%d)", ARENA_BASE_DEFAULT,
                         mach_error_string(arena_result), arena_result);
        return ENOMEM;
    }
    if (_NSGetExecutablePath(path, &size) != 0) {
        return darwin_error(error_message, "locate", module, ENAMETOOLONG);
    }
    strrchr(path, '/')[1] = '\0';
    if (strlcat(path, module, sizeof(path)) >= sizeof(path)) {
        return darwin_error(error_message, "locate", module, ENAMETOOLONG);
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat info;
    if (fd < 0 || fstat(fd, &info) != 0) {
        return darwin_error(error_message, "open", path, errno);
    }
    void *file = mmap(nullptr, (size_t)info.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (file == MAP_FAILED) {
        return darwin_error(error_message, "read", path, errno);
    }
    int error = map_module(file, fd, path, entry, error_message);
    munmap(file, (size_t)info.st_size);
    close(fd);
    return error;
}

void darwin_worker_run(mach_port_t bootstrap) {
    darwin_worker_entry entry = nullptr;
    char *message = nullptr;
    int error = load_module(&entry, &message);
    if (error) {
        darwin_log("darwin worker: %s\n", message);
        _exit(darwin_client_start_failed(bootstrap, error, message) ? 1 : 0);
    }
    entry(bootstrap, arena_base, arena_size);
    __builtin_unreachable();
}
