#include "codesign.h"

#include <Security/SecCode.h>
#include <Security/SecRequirement.h>
#include <Security/SecStaticCode.h>
#include <errno.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>

static int slot_failure(uint32_t slot) {
    switch (slot) {
    case CSSLOT_INFOSLOT:
        return errSecCSInfoPlistFailed;
    case CSSLOT_RESOURCEDIR:
        return errSecCSResourceDirectoryFailed;
    default:
        return errSecCSSignatureFailed;
    }
}

static bool slot_matches(const code_directory *directory, uint32_t slot, const uint8_t *data, size_t size) {
    uint8_t hash[64];
    digest(directory->hash_type, data, size, hash);
    return memcmp(hash, code_directory_slot(directory, -(int)slot), directory->hash_size) == 0;
}

// The DER entitlements SecStaticCode::component makes from the XML ones when the signature carries none.
static bool fabricate_der(const slice_signature *signature, buffer *output) {
    const blob_entry *entitlements = superblob_find(&signature->blob, CSSLOT_ENTITLEMENTS);
    if (entitlements == nullptr || entitlements->size < 8 ||
        read_be32(entitlements->data) != CSMAGIC_EMBEDDED_ENTITLEMENTS) {
        return false;
    }
    CFDictionaryRef values = entitlements_values(entitlements->data, entitlements->size);
    if (values == nullptr) {
        return false;
    }
    buffer der = {};
    bool good = entitlements_der(values, &der);
    CFRelease(values);
    if (good) {
        *output = (buffer){};
        buffer_u32(output, CSMAGIC_EMBEDDED_DER_ENTITLEMENTS);
        buffer_u32(output, (uint32_t)(der.size + 8));
        buffer_append(output, der.data, der.size);
    }
    buffer_free(&der);
    return good;
}

// SecStaticCode::validateNonResourceComponents.
static int validate_components(const macho_file *file, const macho_slice *slice, const slice_signature *signature,
                               failure *failure) {
    const code_directory *directory = signature_best(signature);
    uint32_t highest = directory->special_slots < CSSLOT_MAX ? directory->special_slots : CSSLOT_MAX;
    for (uint32_t slot = highest; slot >= 1; --slot) {
        const uint8_t *data = nullptr;
        size_t size = 0;
        buffer fabricated = {};
        if (slot == CSSLOT_RESOURCEDIR) {
            continue;
        }
        if (slot == CSSLOT_INFOSLOT) {
            if (slice->has_info_plist && slice->info_plist_offset <= slice->size &&
                slice->info_plist_size <= slice->size - slice->info_plist_offset) {
                data = slice_data(file, slice) + slice->info_plist_offset;
                size = slice->info_plist_size;
            }
        } else {
            const blob_entry *entry = superblob_find(&signature->blob, slot);
            if (entry != nullptr) {
                data = entry->data;
                size = entry->size;
            } else if (slot == CSSLOT_DER_ENTITLEMENTS && fabricate_der(signature, &fabricated)) {
                data = fabricated.data;
                size = fabricated.size;
            }
        }
        bool present = code_directory_slot_present(directory, -(int)slot);
        int status = 0;
        if (data == nullptr) {
            if (present) {
                status = slot_failure(slot);
            }
        } else if (present && !slot_matches(directory, slot, data, size)) {
            status = slot_failure(slot);
        }
        buffer_free(&fabricated);
        if (status != 0) {
            return fail(failure, status);
        }
    }
    return 0;
}

// SecStaticCode::validateExecutable: every page against every code directory.
static int validate_executable(const macho_file *file, const macho_slice *slice, const slice_signature *signature,
                               bool pre_encrypt, failure *failure) {
    const code_directory *best = signature_best(signature);
    size_t page_size = best->page_size == 0 ? 0 : (size_t)1 << best->page_size;
    uint64_t remaining = best->code_limit;
    size_t position = slice->offset;
    for (uint32_t slot = 0; slot < best->code_slots; ++slot) {
        size_t page = page_size == 0 || remaining < page_size ? (size_t)remaining : page_size;
        if (position > file->size || page > file->size - position) {
            return fail(failure, errSecCSSignatureFailed);
        }
        for (size_t index = 0; index < signature->directory_count; ++index) {
            const code_directory *directory = &signature->directories[index];
            if (slot >= directory->code_slots) {
                return fail(failure, errSecCSSignatureFailed);
            }
            if (pre_encrypt && (directory->version < CS_SUPPORTSRUNTIME || directory->pre_encrypt_offset == 0)) {
                return fail(failure, errSecCSSignatureFailed);
            }
            const uint8_t *expected = pre_encrypt ? directory->data + directory->pre_encrypt_offset +
                                                        (size_t)slot * directory->hash_size
                                                  : code_directory_slot(directory, (int)slot);
            uint8_t hash[64];
            digest(directory->hash_type, file->data + position, page, hash);
            if (memcmp(hash, expected, directory->hash_size) != 0) {
                return fail(failure, errSecCSSignatureFailed);
            }
        }
        position += page;
        remaining -= page;
    }
    return 0;
}

void slice_state_free(slice_state *state) {
    slice_signature_free(&state->signature);
    cms_info_free(&state->cms);
    if (state->info != nullptr) {
        CFRelease(state->info);
    }
    if (state->entitlements != nullptr) {
        CFRelease(state->entitlements);
    }
    *state = (slice_state){};
}

static requirement_context slice_requirement_context(const slice_state *state) {
    return (requirement_context){
        .directory = signature_best(&state->signature),
        .certificates = state->cms.certificates,
        .info = state->info,
        .entitlements = state->entitlements,
    };
}

static int validate_slice(const macho_file *file, const macho_slice *slice, bool pre_encrypt, slice_state *state,
                          failure *failure) {
    *state = (slice_state){};
    int status = slice_signature_read(file, slice, &state->signature, failure);
    if (status != 0) {
        return status;
    }
    if (!(signature_best(&state->signature)->flags & CS_ADHOC)) {
        status = cms_verify(&state->signature, &state->signature.directories[0], &state->cms, failure);
        if (status != 0) {
            return status;
        }
    }
    status = validate_components(file, slice, &state->signature, failure);
    if (status != 0) {
        return status;
    }
    status = validate_executable(file, slice, &state->signature, pre_encrypt, failure);
    if (status != 0) {
        return status;
    }
    state->info = slice_info_plist(file, slice, nullptr);
    const blob_entry *entitlements = superblob_find(&state->signature.blob, CSSLOT_ENTITLEMENTS);
    if (entitlements != nullptr) {
        state->entitlements = entitlements_values(entitlements->data, entitlements->size);
    }
    return 0;
}

// MachO::MachO's structure check: the first __LINKEDIT segment or symbol table ends the slice.
static bool slice_suspicious(const macho_file *file, const macho_slice *slice) {
    const uint8_t *data = slice_data(file, slice);
    const uint8_t *command = data + slice->header_size;
    for (uint32_t index = 0; index < slice->ncmds; ++index) {
        struct load_command header;
        memcpy(&header, command, sizeof(header));
        uint32_t kind = slice_u32(slice, header.cmd);
        if (kind == LC_SEGMENT) {
            struct segment_command segment;
            memcpy(&segment, command, sizeof(segment));
            if (strncmp(segment.segname, SEG_LINKEDIT, sizeof(segment.segname)) == 0) {
                return (uint64_t)slice_u32(slice, segment.fileoff) + slice_u32(slice, segment.filesize) != slice->size;
            }
        } else if (kind == LC_SEGMENT_64) {
            struct segment_command_64 segment;
            memcpy(&segment, command, sizeof(segment));
            uint64_t offset = slice->swap ? __builtin_bswap64(segment.fileoff) : segment.fileoff;
            uint64_t size = slice->swap ? __builtin_bswap64(segment.filesize) : segment.filesize;
            if (strncmp(segment.segname, SEG_LINKEDIT, sizeof(segment.segname)) == 0) {
                return offset + size != slice->size;
            }
        } else if (kind == LC_SYMTAB) {
            struct symtab_command table;
            memcpy(&table, command, sizeof(table));
            return (uint64_t)slice_u32(slice, table.stroff) + slice_u32(slice, table.strsize) != slice->size;
        }
        command += slice_u32(slice, header.cmdsize);
    }
    return true;
}

// Universal::Universal's layout check: zero padding between slices, each gap smaller than the alignment, and
// nothing after the last slice.
static bool universal_suspicious(const macho_file *file) {
    if (!file->universal) {
        return false;
    }
    bool wide = read_be32(file->data) == FAT_MAGIC_64;
    size_t entry = wide ? sizeof(struct fat_arch_64) : sizeof(struct fat_arch);
    size_t count = file->count;
    size_t *order = calloc(count, sizeof(size_t));
    for (size_t index = 0; index < count; ++index) {
        order[index] = index;
    }
    for (size_t index = 1; index < count; ++index) {
        for (size_t other = index; other > 0 && file->slices[order[other - 1]].offset > file->slices[order[other]].offset;
             --other) {
            size_t swap = order[other];
            order[other] = order[other - 1];
            order[other - 1] = swap;
        }
    }
    size_t end = 8 + count * entry;
    bool suspicious = false;
    for (size_t index = 0; index < count && !suspicious; ++index) {
        size_t number = order[index];
        const macho_slice *slice = &file->slices[number];
        const uint8_t *arch = file->data + 8 + number * entry;
        uint32_t align = read_be32(arch + (wide ? 24 : 16));
        if (slice->offset < end) {
            suspicious = true;
            break;
        }
        size_t gap = slice->offset - end;
        if (index > 0 && gap > 0 && (align > 15 || gap >= ((size_t)1 << align))) {
            suspicious = true;
            break;
        }
        for (size_t byte = end; byte < slice->offset; ++byte) {
            if (file->data[byte] != 0) {
                suspicious = true;
                break;
            }
        }
        end = slice->offset + slice->size;
    }
    free(order);
    return suspicious || end != file->size;
}

static char *slice_name(const macho_slice *slice) {
    char scratch[32];
    return strdup(architecture_name(slice->cpu_type, slice->cpu_subtype, scratch, sizeof(scratch)));
}

// Universal::findArch for universal files, Architecture::matches for thin ones.
static bool find_slice(const macho_file *file, cpu_type_t type, cpu_subtype_t subtype, size_t *index) {
    if (!file->universal) {
        const macho_slice *slice = &file->slices[0];
        *index = 0;
        return slice->cpu_type == type &&
               (subtype == CPU_SUBTYPE_MULTIPLE || ((slice->cpu_subtype ^ subtype) & ~CPU_SUBTYPE_MASK) == 0);
    }
    for (int pass = 0; pass < 4; ++pass) {
        for (size_t number = 0; number < file->count; ++number) {
            const macho_slice *slice = &file->slices[number];
            if (slice->cpu_type != type) {
                continue;
            }
            cpu_subtype_t model = slice->cpu_subtype & ~CPU_SUBTYPE_MASK;
            if ((pass == 0 && slice->cpu_subtype == subtype) || (pass == 1 && model == (subtype & ~CPU_SUBTYPE_MASK)) ||
                (pass == 2 && model == 0) || pass == 3) {
                *index = number;
                return true;
            }
        }
    }
    return false;
}

// The slice an architecture option picks, or the native one. An architecture option narrows the file to that
// slice, as MachORep does for a code object created with kSecCodeAttributeArchitecture.
int select_slice(macho_file *file, bool has_architecture, cpu_type_t type, cpu_subtype_t subtype, size_t *index,
                 failure *failure) {
    if (!has_architecture) {
        *index = macho_native_slice(file);
        return 0;
    }
    size_t number;
    if (!find_slice(file, type, subtype, &number)) {
        return fail(failure, errSecCSBadObjectFormat);
    }
    file->slices[0] = file->slices[number];
    file->count = 1;
    file->universal = false;
    *index = 0;
    return 0;
}

// SecStaticCode::handleOtherArchitectures: another slice's signature, whose team must match the main one.
static int other_architecture(const macho_file *file, const macho_slice *slice, const slice_signature *main,
                              slice_signature *signature, failure *failure) {
    int status = slice_signature_read(file, slice, signature, failure);
    if (status != 0) {
        return status;
    }
    const char *team = signature_best(main)->team;
    const char *other = signature_best(signature)->team;
    if ((team == nullptr) != (other == nullptr) || (team != nullptr && strcmp(team, other) != 0)) {
        slice_signature_free(signature);
        return fail(failure, errSecCSSignatureInvalid);
    }
    return 0;
}

static int open_code(const char *path, macho_file *file, failure *failure) {
    file_kind kind;
    int status = macho_open(path, file, &kind, failure);
    if (status != 0) {
        return status;
    }
    if (kind != FILE_MACHO) {
        if (getxattr(path, "com.apple.cs.CodeDirectory", nullptr, 0, 0, 0) >= 0) {
            return fail_detail(failure, errSecCSUnimplemented,
                               "signatures stored in extended attributes are not supported on this system");
        }
        return fail(failure, errSecCSUnsigned);
    }
    return 0;
}

// The designated requirement: the explicit one, or the one SecStaticCode::defaultDesignatedRequirement makes.
int designated_requirement_of(const macho_file *file, size_t native, const slice_state *state, buffer *output,
                              bool *explicit, failure *failure) {
    *explicit = false;
    *output = (buffer){};
    const blob_entry *requirements = superblob_find(&state->signature.blob, CSSLOT_REQUIREMENTS);
    if (requirements != nullptr && requirements->size >= 12 &&
        read_be32(requirements->data) == CSMAGIC_REQUIREMENTS) {
        uint32_t count = read_be32(requirements->data + 8);
        for (uint32_t index = 0; index < count && 12 + (size_t)index * 8 + 8 <= requirements->size; ++index) {
            uint32_t type = read_be32(requirements->data + 12 + index * 8);
            uint32_t offset = read_be32(requirements->data + 16 + index * 8);
            if (type == 3 && offset + 8 <= requirements->size) {
                uint32_t length = read_be32(requirements->data + offset + 4);
                if (length > requirements->size - offset) {
                    return fail(failure, errSecCSReqInvalid);
                }
                buffer_append(output, requirements->data + offset, length);
                *explicit = true;
                return 0;
            }
        }
    }
    if (signature_best(&state->signature)->flags & CS_ADHOC) {
        buffer program = {};
        size_t hashes = 0;
        for (size_t number = 0; number < file->count + 1; ++number) {
            size_t index = number == 0 ? native : number - 1;
            if (number > 0 && index == native) {
                continue;
            }
            slice_signature signature;
            if (number == 0) {
                signature = state->signature;
            } else {
                int status = other_architecture(file, &file->slices[index], &state->signature, &signature, failure);
                if (status != 0) {
                    buffer_free(&program);
                    return status;
                }
            }
            for (uint32_t type = 1; type <= CS_HASHTYPE_SHA384; ++type) {
                for (size_t directory = 0; directory < signature.directory_count; ++directory) {
                    if (signature.directories[directory].hash_type != type) {
                        continue;
                    }
                    uint8_t hash[64];
                    code_directory_hash(&signature.directories[directory], hash);
                    buffer clause = {};
                    buffer_u32(&clause, 8);
                    buffer_u32(&clause, 20);
                    buffer_append(&clause, hash, 20);
                    if (hashes > 0) {
                        buffer combined = {};
                        buffer_u32(&combined, 7);
                        buffer_append(&combined, program.data, program.size);
                        buffer_append(&combined, clause.data, clause.size);
                        buffer_free(&program);
                        program = combined;
                    } else {
                        buffer_append(&program, clause.data, clause.size);
                    }
                    buffer_free(&clause);
                    hashes++;
                }
            }
            if (number > 0) {
                slice_signature_free(&signature);
            }
        }
        buffer_u32(output, CSMAGIC_REQUIREMENT);
        buffer_u32(output, (uint32_t)(program.size + 12));
        buffer_u32(output, 1);
        buffer_append(output, program.data, program.size);
        buffer_free(&program);
        return 0;
    }
    requirement_context context = slice_requirement_context(state);
    int status = designated_requirement(&context, output);
    return status == 0 ? 0 : fail(failure, status);
}

static void report_designated(const char *path, int result, bool *requirement_failed) {
    if (result == 0) {
        fprintf(stderr, "%s: satisfies its Designated Requirement\n", path);
    } else if (result == errSecCSReqFailed) {
        fprintf(stderr, "%s: does not satisfy its designated Requirement\n", path);
        *requirement_failed = true;
    } else {
        fprintf(stderr, "%s: cannot retrieve designated requirement\n", path);
        *requirement_failed = true;
    }
}

static void report_explicit(const char *path, int verbose, int result, const char *detail, bool *requirement_failed) {
    if (result != 0) {
        fprintf(stderr, "test-requirement: %s\n", detail != nullptr ? detail : status_message(result));
        *requirement_failed = true;
    } else if (verbose > 1) {
        fprintf(stderr, "%s: explicit requirement satisfied\n", path);
    }
}

static int verify_bundle(const char *path, const verify_options *options, failure *failure, bool *requirement_failed) {
    struct stat info;
    if (stat(path, &info) != 0) {
        return fail(failure, errno);
    }
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, (const UInt8 *)path, (CFIndex)strlen(path),
                                                          S_ISDIR(info.st_mode));
    if (url == nullptr) {
        return fail(failure, errSecCSStaticCodeNotFound);
    }
    SecStaticCodeRef code;
    OSStatus status;
    if (options->has_architecture) {
        const void *keys[] = {kSecCodeAttributeArchitecture, kSecCodeAttributeSubarchitecture};
        const void *values[] = {CFNumberCreate(nullptr, kCFNumberSInt32Type, &options->cpu_type),
                                CFNumberCreate(nullptr, kCFNumberSInt32Type, &options->cpu_subtype)};
        CFDictionaryRef attributes = CFDictionaryCreate(nullptr, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                                        &kCFTypeDictionaryValueCallBacks);
        status = SecStaticCodeCreateWithPathAndAttributes(url, kSecCSDefaultFlags, attributes, &code);
        CFRelease(attributes);
        CFRelease(values[0]);
        CFRelease(values[1]);
    } else {
        status = SecStaticCodeCreateWithPath(url, kSecCSDefaultFlags, &code);
    }
    CFRelease(url);
    if (status != 0) {
        return fail(failure, status);
    }
    SecCSFlags flags = kSecCSDefaultFlags;
    if (!options->has_architecture || options->all_architectures) {
        flags |= kSecCSCheckAllArchitectures;
    }
    if (options->deep) {
        flags |= kSecCSCheckNestedCode;
    }
    if (options->strict) {
        flags |= kSecCSStrictValidate;
    }
    if (options->sideband) {
        flags |= kSecCSRestrictSidebandData;
    }
    if (options->pre_encrypt) {
        flags |= kSecCSValidatePEH;
    }
    status = SecStaticCodeCheckValidity(code, flags, nullptr);
    if (status != 0) {
        CFRelease(code);
        return fail(failure, status);
    }
    if (options->verbose > 1) {
        fprintf(stderr, "%s: valid on disk\n", path);
        SecRequirementRef designated;
        OSStatus result = SecCodeCopyDesignatedRequirement(code, kSecCSDefaultFlags, &designated);
        if (result == 0) {
            result = SecStaticCodeCheckValidity(code, flags, designated);
            CFRelease(designated);
        }
        report_designated(path, result, requirement_failed);
    }
    if (options->requirement != nullptr) {
        CFDataRef data = CFDataCreate(nullptr, options->requirement, (CFIndex)options->requirement_size);
        SecRequirementRef requirement;
        OSStatus result = SecRequirementCreateWithData(data, kSecCSDefaultFlags, &requirement);
        CFRelease(data);
        if (result == 0) {
            result = SecStaticCodeCheckValidity(code, flags, requirement);
            CFRelease(requirement);
        }
        report_explicit(path, options->verbose, result, nullptr, requirement_failed);
    }
    CFRelease(code);
    return 0;
}

int verify_path(const char *path, const verify_options *options, failure *failure, bool *requirement_failed) {
    *requirement_failed = false;
    if (path_is_bundle(path)) {
        return verify_bundle(path, options, failure, requirement_failed);
    }
    macho_file file;
    int status = open_code(path, &file, failure);
    if (status != 0) {
        macho_close(&file);
        return status;
    }
    size_t native;
    status = select_slice(&file, options->has_architecture, options->cpu_type, options->cpu_subtype, &native, failure);
    if (status != 0) {
        macho_close(&file);
        return status;
    }
    size_t *order = calloc(file.count, sizeof(size_t));
    macho_sorted(&file, order);
    slice_state main_state = {};
    for (size_t number = 0; number <= file.count && status == 0; ++number) {
        size_t index = number == 0 ? native : order[number - 1];
        if (number > 0 && index == native) {
            continue;
        }
        if (number > 0) {
            slice_signature signature;
            status = other_architecture(&file, &file.slices[index], &main_state.signature, &signature, failure);
            if (status != 0) {
                break;
            }
            slice_signature_free(&signature);
        }
        slice_state state;
        status = validate_slice(&file, &file.slices[index], options->pre_encrypt, &state, failure);
        if (status != 0) {
            failure->architecture = slice_name(&file.slices[index]);
        }
        if (number == 0) {
            main_state = state;
        } else {
            slice_state_free(&state);
        }
    }
    free(order);
    if (status == 0 && code_directory_slot_present(signature_best(&main_state.signature), -CSSLOT_RESOURCEDIR)) {
        // SecStaticCode::validateResources: a Mach-O file outside a bundle has no sealed resources to load.
        status = fail(failure, errSecCSResourceDirectoryFailed);
    }
    if (status == 0 && options->strict) {
        bool suspicious = universal_suspicious(&file);
        for (size_t index = 0; index < file.count && !suspicious; ++index) {
            suspicious = slice_suspicious(&file, &file.slices[index]);
        }
        if (suspicious) {
            status = fail(failure, errSecCSBadMainExecutable);
        }
    }
    if (status == 0 && options->sideband &&
        (getxattr(path, XATTR_RESOURCEFORK_NAME, nullptr, 0, 0, 0) >= 0 ||
         getxattr(path, XATTR_FINDERINFO_NAME, nullptr, 0, 0, 0) >= 0)) {
        status = fail(failure, errSecCSInvalidAssociatedFileData);
    }
    if (status != 0) {
        slice_state_free(&main_state);
        macho_close(&file);
        return status;
    }
    requirement_context context = slice_requirement_context(&main_state);
    if (options->verbose > 1) {
        fprintf(stderr, "%s: valid on disk\n", path);
        buffer designated;
        bool explicit;
        struct failure requirement_failure = {};
        int result = designated_requirement_of(&file, native, &main_state, &designated, &explicit,
                                               &requirement_failure);
        if (result == 0) {
            result = requirement_evaluate(designated.data, designated.size, &context, &requirement_failure);
        }
        buffer_free(&designated);
        report_designated(path, result, requirement_failed);
        failure_clear(&requirement_failure);
    }
    if (options->requirement != nullptr) {
        struct failure requirement_failure = {};
        int result =
            requirement_evaluate(options->requirement, options->requirement_size, &context, &requirement_failure);
        report_explicit(path, options->verbose, result, requirement_failure.detail, requirement_failed);
        failure_clear(&requirement_failure);
    }
    slice_state_free(&main_state);
    macho_close(&file);
    return status;
}
