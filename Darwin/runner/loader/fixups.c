#include "runner/loader/fixups.h"

#include "runner/loader/classes.h"
#include "runner/loader/macho.h"
#include "runner/loader/missing.h"
#include "runner/loader/symbols.h"
#include "shared/allocation.h"
#include "shared/log.h"

#include <errno.h>
#include <mach-o/fixup-chains.h>
#include <stdlib.h>
#include <string.h>

struct darwin_class_fixup {
    darwin_class_fixup *next;
    const char *library;
    const char *name;
    uint64_t *slot;
    uint64_t addend;
    bool authenticated;
};

typedef struct {
    uintptr_t address;
    const char *library;
    const char *name;
    int64_t addend;
} bind_target;

// MARK: - Interposing

typedef struct {
    uintptr_t replacement;
    uintptr_t replacee;
} interposition;

static interposition *interpositions;
static size_t interposition_count;

static uintptr_t strip_pointer(uintptr_t pointer) {
    register uintptr_t link __asm__("x30") = pointer;
    __asm__("hint #7" : "+r"(link));
    return link;
}

uintptr_t darwin_interposed(uintptr_t address) {
    for (size_t index = 0; index < interposition_count; ++index) {
        if (interpositions[index].replacee == address) {
            return interpositions[index].replacement;
        }
    }
    return address;
}

static const struct section_64 *interpose_section(const darwin_image *image) {
    for (uint32_t index = 0; index < image->section_count; ++index) {
        const struct section_64 *section = &image->sections[index];
        if ((section->flags & SECTION_TYPE) == S_INTERPOSING || strncmp(section->sectname, "__interpose", 16) == 0) {
            return section;
        }
    }
    return nullptr;
}

// A library that interposes binds before there is anything to interpose, so its replacements reach the originals.
bool darwin_interpose(char **error_message) {
    interposition *collected = nullptr;
    size_t count = 0;
    for (size_t index = 0; index < darwin_images.count; ++index) {
        darwin_image *image = darwin_images.items[index];
        const struct section_64 *section = interpose_section(image);
        if (section == nullptr || image == darwin_main_image) {
            continue;
        }
        if (!darwin_fixups_apply(image, error_message)) {
            runtime_free(collected);
            return false;
        }
        const interposition *entries = (const void *)darwin_section_address(image, section);
        size_t added = section->size / sizeof(*entries);
        collected = runtime_realloc(collected, (count + added) * sizeof(*collected));
        for (size_t entry = 0; entry < added; ++entry) {
            if (entries[entry].replacee != 0) {
                collected[count++] =
                    (interposition){strip_pointer(entries[entry].replacement), strip_pointer(entries[entry].replacee)};
            }
        }
    }
    interpositions = collected;
    interposition_count = count;
    return true;
}

// MARK: - Binding

static void resolve_bind(darwin_image *image, int64_t ordinal, const char *name, bool weak_import,
                         bind_target *target) {
    uintptr_t address = 0;
    bool found = false;
    const char *library = "flat namespace";
    if (ordinal > 0 && (uint64_t)ordinal <= image->dep_count) {
        darwin_dep *dep = &image->deps[ordinal - 1];
        library = dep->name;
        found = darwin_dep_lookup(dep, name, &address, nullptr);
        // As with dyld, every symbol of a weakly linked library that is missing binds to 0.
        weak_import = weak_import || (dep->weak && dep->kind == DARWIN_DEP_MISSING);
    } else if (ordinal == BIND_SPECIAL_DYLIB_SELF) {
        found = darwin_image_lookup(image, name, &address, nullptr);
    } else if (ordinal == BIND_SPECIAL_DYLIB_MAIN_EXECUTABLE) {
        found = darwin_image_lookup(darwin_main_image, name, &address, nullptr);
    } else if (ordinal == BIND_SPECIAL_DYLIB_WEAK_LOOKUP) {
        found = darwin_weak_lookup(image, name, &address);
    } else {
        found = darwin_flat_lookup(image, name, &address);
    }
    target->address = found ? darwin_interposed(address) : address;
    if (found || weak_import) {
        return;
    }
    // Some host frameworks register classes that they do not export. Only strong imports may use them, and only from
    // the framework that owns the class.
    target->address = darwin_host_class(library, name);
    if (target->address != 0) {
        return;
    }
    if (darwin_is_class_symbol(name)) {
        target->library = library;
        target->name = name;
    } else {
        target->address = darwin_missing_symbol(library, name, image->minimum_version);
    }
}

// MARK: - Fixups

static uint64_t sign_fixup(uint64_t value, const struct dyld_chained_ptr_arm64e_auth_rebase *auth, uint64_t location) {
    if (value == 0) {
        return 0;
    }
    uint64_t discriminator =
        auth->addrDiv != 0 ? (location & 0x0000FFFFFFFFFFFF) | ((uint64_t)auth->diversity << 48) : auth->diversity;
    switch (auth->key) {
    case 0:
        __asm__(".arch_extension pauth\n\tpacia %0, %1" : "+r"(value) : "r"(discriminator));
        break;
    case 1:
        __asm__(".arch_extension pauth\n\tpacib %0, %1" : "+r"(value) : "r"(discriminator));
        break;
    case 2:
        __asm__(".arch_extension pauth\n\tpacda %0, %1" : "+r"(value) : "r"(discriminator));
        break;
    case 3:
        __asm__(".arch_extension pauth\n\tpacdb %0, %1" : "+r"(value) : "r"(discriminator));
        break;
    }
    return value;
}

static void bind_slot(darwin_image *image, uint64_t *slot, const bind_target *target, int64_t addend,
                      const struct dyld_chained_ptr_arm64e_auth_rebase *signing) {
    uint64_t offset = (uint64_t)target->addend + (uint64_t)addend;
    if (target->library) {
        darwin_class_fixup *fixup = runtime_malloc(sizeof(*fixup));
        *fixup =
            (darwin_class_fixup){image->class_fixups, target->library, target->name, slot, offset, signing != nullptr};
        image->class_fixups = fixup;
        return;
    }
    uint64_t value = target->address ? target->address + offset : 0;
    *slot = signing ? sign_fixup(value, signing, (uintptr_t)slot) : value;
}

static const char *chained_import(const struct dyld_chained_fixups_header *header, uint32_t index, int64_t *ordinal,
                                  bool *weak, int64_t *addend) {
    const char *symbols = (const char *)header + header->symbols_offset;
    const uint8_t *imports = (const uint8_t *)header + header->imports_offset;
    switch (header->imports_format) {
    case DYLD_CHAINED_IMPORT: {
        const struct dyld_chained_import *import = (const void *)(imports + index * sizeof(*import));
        *ordinal = import->lib_ordinal > 0xF0 ? (int8_t)import->lib_ordinal : import->lib_ordinal;
        *weak = import->weak_import;
        *addend = 0;
        return symbols + import->name_offset;
    }
    case DYLD_CHAINED_IMPORT_ADDEND: {
        const struct dyld_chained_import_addend *import = (const void *)(imports + index * sizeof(*import));
        *ordinal = import->lib_ordinal > 0xF0 ? (int8_t)import->lib_ordinal : import->lib_ordinal;
        *weak = import->weak_import;
        *addend = import->addend;
        return symbols + import->name_offset;
    }
    case DYLD_CHAINED_IMPORT_ADDEND64: {
        const struct dyld_chained_import_addend64 *import = (const void *)(imports + index * sizeof(*import));
        *ordinal = import->lib_ordinal > 0xFFF0 ? (int16_t)import->lib_ordinal : import->lib_ordinal;
        *weak = import->weak_import;
        *addend = (int64_t)import->addend;
        return symbols + import->name_offset;
    }
    default:
        return nullptr;
    }
}

static bool apply_chain(darwin_image *image, uint64_t offset, uint16_t format, const bind_target *targets,
                        uint32_t target_count, char **error_message) {
    bool arm64e = format == DYLD_CHAINED_PTR_ARM64E || format == DYLD_CHAINED_PTR_ARM64E_USERLAND ||
                  format == DYLD_CHAINED_PTR_ARM64E_USERLAND24;
    if (format != DYLD_CHAINED_PTR_64 && format != DYLD_CHAINED_PTR_64_OFFSET && !arm64e) {
        darwin_set_error(error_message, "%s: unsupported chained pointer format %u", image->path, format);
        return false;
    }
    for (;;) {
        if (offset + 8 > image->size) {
            darwin_set_error(error_message, "%s: chained fixup outside the image", image->path);
            return false;
        }
        uint64_t raw = *(uint64_t *)(image->base + offset);
        uint64_t next, ordinal = UINT64_MAX;
        int64_t addend = 0;
        uint64_t rebase_target = 0, high8 = 0;
        bool vmaddr_target = false;
        const struct dyld_chained_ptr_arm64e_auth_rebase *signing = nullptr;
        if (arm64e) {
            const struct dyld_chained_ptr_arm64e_rebase *rebase = (const void *)&raw;
            bool auth = rebase->auth != 0;
            if (auth) {
                signing = (const void *)&raw;
            }
            next = rebase->next;
            if (rebase->bind != 0) {
                if (format == DYLD_CHAINED_PTR_ARM64E_USERLAND24) {
                    const struct dyld_chained_ptr_arm64e_bind24 *bind = (const void *)&raw;
                    ordinal = bind->ordinal;
                    addend = auth ? 0 : (int64_t)((int32_t)(bind->addend << 13) >> 13);
                } else {
                    const struct dyld_chained_ptr_arm64e_bind *bind = (const void *)&raw;
                    ordinal = bind->ordinal;
                    addend = auth ? 0 : (int64_t)((int32_t)(bind->addend << 13) >> 13);
                }
            } else if (auth) {
                rebase_target = signing->target;
            } else {
                rebase_target = rebase->target;
                high8 = rebase->high8;
                vmaddr_target = format == DYLD_CHAINED_PTR_ARM64E;
            }
        } else if ((raw >> 63) != 0) {
            const struct dyld_chained_ptr_64_bind *bind = (const void *)&raw;
            next = bind->next;
            ordinal = bind->ordinal;
            addend = bind->addend;
        } else {
            const struct dyld_chained_ptr_64_rebase *rebase = (const void *)&raw;
            next = rebase->next;
            rebase_target = rebase->target;
            high8 = rebase->high8;
            vmaddr_target = format == DYLD_CHAINED_PTR_64;
        }
        if (ordinal != UINT64_MAX) {
            if (ordinal >= target_count) {
                darwin_set_error(error_message, "%s: bind ordinal out of range", image->path);
                return false;
            }
            bind_slot(image, (uint64_t *)(image->base + offset), &targets[ordinal], addend, signing);
        } else {
            if (vmaddr_target) {
                rebase_target -= image->vm_base;
            }
            uint64_t value = (image->base + rebase_target) | (high8 << 56);
            *(uint64_t *)(image->base + offset) =
                signing != nullptr ? sign_fixup(value, signing, image->base + offset) : value;
        }
        if (next == 0) {
            return true;
        }
        offset += next * (arm64e ? 8 : 4);
    }
}

static bool apply_chained_fixups(darwin_image *image, char **error_message) {
    const uint8_t *data = image->slice + image->chained_fixups->dataoff;
    const struct dyld_chained_fixups_header *header = (const void *)data;
    if (header->fixups_version != 0) {
        darwin_set_error(error_message, "%s: unsupported chained fixups version %u", image->path,
                         header->fixups_version);
        return false;
    }
    uint32_t import_count = header->imports_count;
    bind_target *targets = runtime_calloc(import_count, sizeof(*targets));
    for (uint32_t index = 0; index < import_count; ++index) {
        int64_t ordinal;
        bool weak;
        const char *name = chained_import(header, index, &ordinal, &weak, &targets[index].addend);
        if (name == nullptr) {
            darwin_set_error(error_message, "%s: unsupported chained import format %u", image->path,
                             header->imports_format);
            runtime_free(targets);
            return false;
        }
        resolve_bind(image, ordinal, name, weak, &targets[index]);
    }
    const struct dyld_chained_starts_in_image *starts = (const void *)(data + header->starts_offset);
    bool ok = true;
    for (uint32_t segment = 0; segment < starts->seg_count && ok; ++segment) {
        if (starts->seg_info_offset[segment] == 0) {
            continue;
        }
        const struct dyld_chained_starts_in_segment *info =
            (const void *)((const uint8_t *)starts + starts->seg_info_offset[segment]);
        for (uint32_t page = 0; page < info->page_count && ok; ++page) {
            uint16_t start = info->page_start[page];
            if (start != DYLD_CHAINED_PTR_START_NONE) {
                ok = apply_chain(image, info->segment_offset + (uint64_t)page * info->page_size + start,
                                 info->pointer_format, targets, import_count, error_message);
            }
        }
    }
    runtime_free(targets);
    return ok;
}

static bool segment_offset(darwin_image *image, uint32_t index, uint64_t offset, uint64_t *out) {
    for (darwin_commands commands = darwin_image_commands(image->header); darwin_next_command(&commands);) {
        const struct segment_command_64 *segment = (const void *)commands.command;
        if (segment->cmd == LC_SEGMENT_64 && index-- == 0) {
            *out = segment->vmaddr - image->vm_base + offset;
            return *out + 8 <= image->size;
        }
    }
    return false;
}

static bool run_rebase_opcodes(darwin_image *image, char **error_message) {
    const struct dyld_info_command *info = image->dyld_info;
    const uint8_t *cursor = image->slice + info->rebase_off;
    const uint8_t *end = cursor + info->rebase_size;
    uint32_t segment = 0;
    uint64_t offset = 0;
    intptr_t slide = darwin_image_slide(image);
    while (cursor < end) {
        uint8_t byte = *cursor++;
        uint8_t immediate = byte & REBASE_IMMEDIATE_MASK;
        uint64_t count = 0, skip = 0;
        switch (byte & REBASE_OPCODE_MASK) {
        case REBASE_OPCODE_DONE:
            return true;
        case REBASE_OPCODE_SET_TYPE_IMM:
            break;
        case REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
            segment = immediate;
            offset = darwin_read_uleb(&cursor, end);
            break;
        case REBASE_OPCODE_ADD_ADDR_ULEB:
            offset += darwin_read_uleb(&cursor, end);
            break;
        case REBASE_OPCODE_ADD_ADDR_IMM_SCALED:
            offset += (uint64_t)immediate * 8;
            break;
        case REBASE_OPCODE_DO_REBASE_IMM_TIMES:
            count = immediate;
            break;
        case REBASE_OPCODE_DO_REBASE_ULEB_TIMES:
            count = darwin_read_uleb(&cursor, end);
            break;
        case REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB:
            count = 1;
            skip = darwin_read_uleb(&cursor, end);
            break;
        case REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB:
            count = darwin_read_uleb(&cursor, end);
            skip = darwin_read_uleb(&cursor, end);
            break;
        default:
            darwin_set_error(error_message, "%s: bad rebase opcode 0x%x", image->path, byte);
            return false;
        }
        for (uint64_t index = 0; index < count; ++index) {
            uint64_t location;
            if (!segment_offset(image, segment, offset, &location)) {
                darwin_set_error(error_message, "%s: rebase outside the image", image->path);
                return false;
            }
            *(uint64_t *)(image->base + location) += (uint64_t)slide;
            offset += 8 + skip;
        }
    }
    return true;
}

typedef enum {
    BIND_REGULAR,
    BIND_LAZY,
    BIND_WEAK,
} bind_kind;

// The targets that the chains of a threaded image refer to.
typedef struct {
    bind_target *items;
    uint32_t count;
    uint32_t capacity;
} bind_table;

static int run_bind_opcodes(darwin_image *image, uint32_t off, uint32_t size, bind_kind kind, bind_table *table,
                            char **error_message) {
    const uint8_t *cursor = image->slice + off;
    const uint8_t *end = cursor + size;
    uint32_t segment = 0;
    uint64_t offset = 0;
    int64_t ordinal = 0, addend = 0;
    const char *name = nullptr;
    bool weak_import = false;
    bool strong_definition = false;
    while (cursor < end) {
        uint8_t byte = *cursor++;
        uint8_t immediate = byte & BIND_IMMEDIATE_MASK;
        uint64_t count = 0, skip = 0;
        switch (byte & BIND_OPCODE_MASK) {
        case BIND_OPCODE_DONE:
            if (kind != BIND_LAZY) {
                return 0;
            }
            break;
        case BIND_OPCODE_SET_DYLIB_ORDINAL_IMM:
            ordinal = immediate;
            break;
        case BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB:
            ordinal = (int64_t)darwin_read_uleb(&cursor, end);
            break;
        case BIND_OPCODE_SET_DYLIB_SPECIAL_IMM:
            ordinal = immediate == 0 ? 0 : (int8_t)(BIND_OPCODE_MASK | immediate);
            break;
        case BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM:
            name = (const char *)cursor;
            cursor += strnlen(name, (size_t)(end - cursor)) + 1;
            weak_import = (immediate & BIND_SYMBOL_FLAGS_WEAK_IMPORT) != 0;
            strong_definition = (immediate & BIND_SYMBOL_FLAGS_NON_WEAK_DEFINITION) != 0;
            break;
        case BIND_OPCODE_SET_TYPE_IMM:
            break;
        case BIND_OPCODE_SET_ADDEND_SLEB:
            addend = darwin_read_sleb(&cursor, end);
            break;
        case BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
            segment = immediate;
            offset = darwin_read_uleb(&cursor, end);
            break;
        case BIND_OPCODE_ADD_ADDR_ULEB:
            offset += darwin_read_uleb(&cursor, end);
            break;
        case BIND_OPCODE_DO_BIND:
            count = 1;
            break;
        case BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB:
            count = 1;
            skip = darwin_read_uleb(&cursor, end);
            break;
        case BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED:
            count = 1;
            skip = (uint64_t)immediate * 8;
            break;
        case BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB:
            count = darwin_read_uleb(&cursor, end);
            skip = darwin_read_uleb(&cursor, end);
            break;
        case BIND_OPCODE_THREADED:
            if (immediate == BIND_SUBOPCODE_THREADED_SET_BIND_ORDINAL_TABLE_SIZE_ULEB && table->items == nullptr) {
                uint64_t capacity = darwin_read_uleb(&cursor, end);
                if (capacity <= UINT16_MAX) {
                    table->capacity = (uint32_t)capacity;
                    table->items = runtime_calloc(capacity + 1, sizeof(*table->items));
                    break;
                }
            } else if (immediate == BIND_SUBOPCODE_THREADED_APPLY && table->items != nullptr) {
                uint64_t location;
                if (!segment_offset(image, segment, offset, &location)) {
                    darwin_set_error(error_message, "%s: bind outside the image", image->path);
                    return ENOEXEC;
                }
                if (!apply_chain(image, location, DYLD_CHAINED_PTR_ARM64E, table->items, table->count, error_message)) {
                    return ENOEXEC;
                }
                break;
            }
            darwin_set_error(error_message, "%s: bad threaded bind opcode 0x%x", image->path, byte);
            return ENOEXEC;
        default:
            darwin_set_error(error_message, "%s: bad bind opcode 0x%x", image->path, byte);
            return ENOEXEC;
        }
        if (table->items != nullptr && count != 0) {
            if (name == nullptr || table->count == table->capacity) {
                darwin_set_error(error_message, "%s: bad threaded bind", image->path);
                return ENOEXEC;
            }
            bind_target *target = &table->items[table->count++];
            target->addend = addend;
            resolve_bind(image, ordinal, name, weak_import, target);
            continue;
        }
        for (uint64_t index = 0; index < count; ++index) {
            uint64_t location;
            if (name == nullptr || !segment_offset(image, segment, offset, &location)) {
                darwin_set_error(error_message, "%s: bind outside the image", image->path);
                return ENOEXEC;
            }

            if (kind == BIND_WEAK) {
                uintptr_t target;
                if (!strong_definition && darwin_weak_lookup(image, name, &target)) {
                    *(uint64_t *)(image->base + location) = darwin_interposed(target) + (uint64_t)addend;
                }
            } else {
                bind_target target = {};
                resolve_bind(image, ordinal, name, weak_import, &target);
                bind_slot(image, (uint64_t *)(image->base + location), &target, addend, nullptr);
            }
            offset += 8 + skip;
        }
    }
    return 0;
}

static int run_binds(darwin_image *image, char **error_message) {
    const struct dyld_info_command *info = image->dyld_info;
    bind_table table = {};
    int error = run_bind_opcodes(image, info->bind_off, info->bind_size, BIND_REGULAR, &table, error_message);
    // The chains of a threaded image cover its weak binds, and dyld ignores the other opcodes.
    bool threaded = table.items != nullptr;
    runtime_free(table.items);
    if (threaded) {
        return error;
    }
    if (error == 0) {
        error = run_bind_opcodes(image, info->lazy_bind_off, info->lazy_bind_size, BIND_LAZY, &table, error_message);
    }
    if (error == 0) {
        error = run_bind_opcodes(image, info->weak_bind_off, info->weak_bind_size, BIND_WEAK, &table, error_message);
    }
    return error;
}

bool darwin_fixups_apply(darwin_image *image, char **error_message) {
    if (image->fixed) {
        return true;
    }
    image->fixed = true;
    if (image->chained_fixups != nullptr) {
        return apply_chained_fixups(image, error_message);
    }
    if (image->dyld_info != nullptr) {
        return run_rebase_opcodes(image, error_message) && run_binds(image, error_message) == 0;
    }
    return true;
}

static void free_class_fixup(darwin_image *image) {
    darwin_class_fixup *fixup = image->class_fixups;
    image->class_fixups = fixup->next;
    runtime_free(fixup);
}

void darwin_class_fixups_apply(darwin_image *image) {
    for (; image->class_fixups != nullptr; free_class_fixup(image)) {
        const darwin_class_fixup *fixup = image->class_fixups;
        uint64_t value = darwin_missing_symbol(fixup->library, fixup->name, image->minimum_version) + fixup->addend;
        if (fixup->authenticated) {
            value = sign_fixup(value, (const void *)fixup->slot, (uintptr_t)fixup->slot);
        }
        *fixup->slot = value;
    }
}

void darwin_class_fixups_discard(darwin_image *image) {
    while (image->class_fixups != nullptr) {
        free_class_fixup(image);
    }
}
