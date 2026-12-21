#include "codesign.h"

#include <copyfile.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/loader.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

typedef struct {
    const uint8_t *data;
    size_t size;
} bytes;

// What a code directory of one slice and hash type is built from.
typedef struct {
    uint32_t hash_type;
    uint32_t flags;
    const char *identifier;
    const char *team;
    uint8_t platform;
    size_t page_size;
    uint64_t exec_seg_base;
    uint64_t exec_seg_limit;
    uint64_t exec_seg_flags;
    uint32_t runtime;
    bool generate_pre_encrypt;
    bytes pre_encrypt;
    bytes special[CSSLOT_MAX + 1];
} directory_spec;

static uint32_t special_slot_count(const directory_spec *spec) {
    uint32_t count = 0;
    for (uint32_t slot = 1; slot <= CSSLOT_MAX; ++slot) {
        if (spec->special[slot].data != nullptr) {
            count = slot;
        }
    }
    return count;
}

static size_t header_size(uint32_t version) {
    return version >= CS_SUPPORTSRUNTIME       ? CD_HEADER_RUNTIME
           : version >= CS_SUPPORTSEXECSEG     ? CD_HEADER_EXECSEG
           : version >= CS_SUPPORTSCODELIMIT64 ? CD_HEADER_CODELIMIT64
           : version >= CS_SUPPORTSTEAMID      ? CD_HEADER_TEAMID
                                               : CD_HEADER_SCATTER;
}

static uint64_t code_slots(const directory_spec *spec, uint64_t length) {
    if (length == 0) {
        return 0;
    }
    if (spec->page_size == 0) {
        return 1;
    }
    return (length - 1) / spec->page_size + 1;
}

// CodeDirectory::Builder::size.
static size_t directory_size(const directory_spec *spec, uint32_t version, uint64_t length) {
    size_t hash = digest_size(spec->hash_type);
    uint64_t slots = code_slots(spec, length);
    size_t size = header_size(version) + strlen(spec->identifier) + 1;
    if (spec->team != nullptr && spec->team[0] != '\0') {
        size += strlen(spec->team) + 1;
    }
    size += (slots + special_slot_count(spec)) * hash;
    if (spec->pre_encrypt.data != nullptr || spec->generate_pre_encrypt) {
        size += slots * hash;
    }
    return size;
}

// CodeDirectory::Builder::build.
static int directory_build(const directory_spec *spec, const uint8_t *code, uint64_t length, buffer *output) {
    uint32_t version;
    bool team = spec->team != nullptr && spec->team[0] != '\0';
    if (spec->pre_encrypt.data != nullptr || spec->generate_pre_encrypt || spec->runtime != 0) {
        version = CS_SUPPORTSRUNTIME;
    } else if (spec->exec_seg_limit > 0) {
        version = CS_SUPPORTSEXECSEG;
    } else if (length > UINT32_MAX) {
        version = CS_SUPPORTSCODELIMIT64;
    } else if (team) {
        version = CS_SUPPORTSTEAMID;
    } else {
        version = CS_SUPPORTSSCATTER;
    }
    uint64_t slots = code_slots(spec, length);
    if (slots > UINT32_MAX) {
        return errSecCSTooBig;
    }
    size_t hash = digest_size(spec->hash_type);
    if (spec->pre_encrypt.data != nullptr && spec->pre_encrypt.size != slots * hash) {
        return errSecCSSignatureFailed;
    }
    size_t total = directory_size(spec, version, length);
    uint32_t specials = special_slot_count(spec);
    *output = (buffer){};
    buffer_zero(output, total);
    uint8_t *data = output->data;
    write_be32(data, CSMAGIC_CODEDIRECTORY);
    write_be32(data + 4, (uint32_t)total);
    write_be32(data + 8, version);
    write_be32(data + 12, spec->flags);
    write_be32(data + 24, specials);
    write_be32(data + 28, (uint32_t)slots);
    if (length > UINT32_MAX) {
        write_be32(data + 32, UINT32_MAX);
        write_be32(data + 56, (uint32_t)(length >> 32));
        write_be32(data + 60, (uint32_t)length);
    } else {
        write_be32(data + 32, (uint32_t)length);
    }
    data[36] = (uint8_t)hash;
    data[37] = (uint8_t)spec->hash_type;
    data[38] = spec->platform;
    data[39] = spec->page_size == 0 ? 0 : (uint8_t)__builtin_ctzll(spec->page_size);
    if (version >= CS_SUPPORTSEXECSEG) {
        write_be32(data + 64, (uint32_t)(spec->exec_seg_base >> 32));
        write_be32(data + 68, (uint32_t)spec->exec_seg_base);
        write_be32(data + 72, (uint32_t)(spec->exec_seg_limit >> 32));
        write_be32(data + 76, (uint32_t)spec->exec_seg_limit);
        write_be32(data + 80, (uint32_t)(spec->exec_seg_flags >> 32));
        write_be32(data + 84, (uint32_t)spec->exec_seg_flags);
    }
    if (version >= CS_SUPPORTSRUNTIME) {
        write_be32(data + 88, spec->runtime);
    }
    size_t offset = header_size(version);
    write_be32(data + 20, (uint32_t)offset);
    memcpy(data + offset, spec->identifier, strlen(spec->identifier) + 1);
    offset += strlen(spec->identifier) + 1;
    if (team) {
        write_be32(data + 48, (uint32_t)offset);
        memcpy(data + offset, spec->team, strlen(spec->team) + 1);
        offset += strlen(spec->team) + 1;
    }
    size_t pre_encrypt = 0;
    if (spec->pre_encrypt.data != nullptr || spec->generate_pre_encrypt) {
        pre_encrypt = offset;
        write_be32(data + 92, (uint32_t)offset);
        offset += slots * hash;
    }
    size_t hashes = offset + specials * hash;
    write_be32(data + 16, (uint32_t)hashes);
    for (uint32_t slot = 1; slot <= specials; ++slot) {
        if (spec->special[slot].data != nullptr) {
            digest(spec->hash_type, spec->special[slot].data, spec->special[slot].size, data + hashes - slot * hash);
        }
    }
    uint64_t remaining = length;
    for (uint64_t slot = 0; slot < slots; ++slot) {
        uint64_t page = spec->page_size == 0 || remaining < spec->page_size ? remaining : spec->page_size;
        digest(spec->hash_type, code + slot * spec->page_size, page, data + hashes + slot * hash);
        remaining -= page;
    }
    if (spec->pre_encrypt.data != nullptr) {
        memcpy(data + pre_encrypt, spec->pre_encrypt.data, spec->pre_encrypt.size);
    } else if (spec->generate_pre_encrypt) {
        memcpy(data + pre_encrypt, data + hashes, slots * hash);
    }
    return 0;
}

// MARK: - Slices

// Everything signing decides for one slice.
typedef struct {
    bool main_binary;
    size_t page_size;
    uint32_t runtime;
    uint64_t exec_seg_base;
    uint64_t exec_seg_limit;
    uint64_t exec_seg_flags;
    bytes components[CSSLOT_MAX + 1];
    buffer der;
    // Pre-encryption hashes to keep, by hash type.
    bytes pre_encrypt[CS_HASHTYPE_SHA384 + 1];
    uint32_t preserved_runtime[CS_HASHTYPE_SHA384 + 1];
    uint32_t space;
} slice_plan;

typedef struct {
    const sign_options *options;
    uint32_t inherit;
    char *identifier;
    const char *team;
    uint32_t flags;
    uint32_t digests;
    bytes entitlements;
    CFDictionaryRef entitlement_values;
    bytes requirements;
    bytes launch_constraints[3];
    bytes library_constraints;
    CFDataRef info;
} plan;

static const uint8_t empty_requirements[] = {0xfa, 0xde, 0x0c, 0x01, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x00};
static const uint8_t empty_wrapper[] = {0xfa, 0xde, 0x0b, 0x01, 0x00, 0x00, 0x00, 0x08};

static bool boolean_entitlement(CFDictionaryRef entitlements, CFStringRef key) {
    CFTypeRef value = CFDictionaryGetValue(entitlements, key);
    return value != nullptr && CFGetTypeID(value) == CFBooleanGetTypeID() && CFBooleanGetValue(value);
}

// Signer::cookEntitlements.
static uint64_t entitlement_exec_seg_flags(CFDictionaryRef entitlements) {
    uint64_t flags = 0;
    flags |= boolean_entitlement(entitlements, CFSTR("get-task-allow")) ? CS_EXECSEG_ALLOW_UNSIGNED : 0;
    flags |= boolean_entitlement(entitlements, CFSTR("run-unsigned-code")) ? CS_EXECSEG_ALLOW_UNSIGNED : 0;
    flags |= boolean_entitlement(entitlements, CFSTR("com.apple.private.cs.debugger")) ? CS_EXECSEG_DEBUGGER : 0;
    flags |= boolean_entitlement(entitlements, CFSTR("dynamic-codesigning")) ? CS_EXECSEG_JIT : 0;
    flags |=
        boolean_entitlement(entitlements, CFSTR("com.apple.private.skip-library-validation")) ? CS_EXECSEG_SKIP_LV : 0;
    flags |= boolean_entitlement(entitlements, CFSTR("com.apple.private.amfi.can-load-cdhash"))
                 ? CS_EXECSEG_CAN_LOAD_CDHASH
                 : 0;
    flags |= boolean_entitlement(entitlements, CFSTR("com.apple.private.amfi.can-execute-cdhash"))
                 ? CS_EXECSEG_CAN_EXEC_CDHASH
                 : 0;
    return flags;
}

static bytes signature_component(const slice_signature *signature, uint32_t slot) {
    const blob_entry *entry = superblob_find(&signature->blob, slot);
    return entry == nullptr ? (bytes){} : (bytes){entry->data, entry->size};
}

static size_t default_page_size(const macho_slice *slice) {
    if ((slice->cpu_type == CPU_TYPE_ARM64 || slice->cpu_type == CPU_TYPE_ARM64_32) &&
        !(slice->has_version && slice->platform == PLATFORM_TVOS)) {
        return 16384;
    }
    return 4096;
}

// MachORep::prepareForSigning: older deployment targets need SHA-1 as well.
static uint32_t default_digests(const macho_file *file) {
    for (size_t index = 0; index < file->count; ++index) {
        const macho_slice *slice = &file->slices[index];
        if (!slice->has_version) {
            continue;
        }
        uint32_t limit;
        switch (slice->platform) {
        case PLATFORM_MACOS:
            limit = 10 << 16 | 11 << 8 | 4;
            break;
        case PLATFORM_TVOS:
        case PLATFORM_IOS:
            limit = 11 << 16;
            break;
        case PLATFORM_WATCHOS:
            limit = 12 << 16;
            break;
        default:
            continue;
        }
        if (slice->min_version < limit) {
            return 1u << CS_HASHTYPE_SHA1 | 1u << CS_HASHTYPE_SHA256;
        }
    }
    return 1u << CS_HASHTYPE_SHA256;
}

static directory_spec slice_directory(const plan *plan, const slice_plan *slice, uint32_t type) {
    directory_spec spec = {
        .hash_type = type,
        .flags = plan->flags,
        .identifier = plan->identifier,
        .team = plan->team,
        .platform = plan->options->platform,
        .page_size = slice->page_size,
        .exec_seg_base = slice->exec_seg_base,
        .exec_seg_limit = slice->exec_seg_limit,
        .exec_seg_flags = slice->exec_seg_flags,
        .runtime = slice->runtime,
        .generate_pre_encrypt = plan->options->generate_pre_encrypt,
        .pre_encrypt = slice->pre_encrypt[type],
    };
    if ((plan->flags & CS_RUNTIME) && slice->preserved_runtime[type] != 0) {
        spec.runtime = slice->preserved_runtime[type];
    }
    if (plan->info != nullptr) {
        spec.special[CSSLOT_INFOSLOT] = (bytes){CFDataGetBytePtr(plan->info), (size_t)CFDataGetLength(plan->info)};
    }
    for (uint32_t slot = CSSLOT_REQUIREMENTS; slot <= CSSLOT_MAX; ++slot) {
        if (slice->components[slot].data != nullptr) {
            spec.special[slot] = slice->components[slot];
        }
    }
    return spec;
}

static int plan_slice(plan *plan, const macho_file *file, size_t index, slice_plan *slice, failure *failure) {
    const sign_options *options = plan->options;
    const macho_slice *source = &file->slices[index];
    *slice = (slice_plan){};
    slice->main_binary = source->filetype == MH_EXECUTE;
    slice->page_size = options->page_size_given ? options->page_size : default_page_size(source);
    if (plan->flags & CS_RUNTIME) {
        slice->runtime = options->runtime_version != 0 ? options->runtime_version : source->sdk_version;
    }
    if (source->has_version && source->platform != 0 && source->has_text) {
        slice->exec_seg_base = source->text_offset;
        slice->exec_seg_limit = source->text_size;
    }
    slice->exec_seg_flags = slice->main_binary ? CS_EXECSEG_MAIN_BINARY : 0;
    if (source->has_library_dependencies) {
        return fail_detail(failure, errSecCSUnimplemented,
                           "library requirements from LC_DYLIB_CODE_SIGN_DRS are not supported on this system");
    }
    slice->components[CSSLOT_REQUIREMENTS] = plan->requirements;
    for (uint32_t slot = 0; slot < 3; ++slot) {
        slice->components[CSSLOT_LAUNCH_CONSTRAINT_SELF + slot] = plan->launch_constraints[slot];
    }
    slice->components[CSSLOT_LIBRARY_CONSTRAINT] = plan->library_constraints;
    if (plan->entitlements.data != nullptr && (slice->main_binary || options->force_library_entitlements)) {
        slice->components[CSSLOT_ENTITLEMENTS] = plan->entitlements;
        if (plan->entitlement_values == nullptr) {
            return fail(failure, errSecCSInvalidEntitlements);
        }
        buffer der = {};
        if (!entitlements_der(plan->entitlement_values, &der)) {
            buffer_free(&der);
            return fail(failure, errSecCSInvalidEntitlements);
        }
        buffer_u32(&slice->der, CSMAGIC_EMBEDDED_DER_ENTITLEMENTS);
        buffer_u32(&slice->der, (uint32_t)(der.size + 8));
        buffer_append(&slice->der, der.data, der.size);
        buffer_free(&der);
        slice->components[CSSLOT_DER_ENTITLEMENTS] = (bytes){slice->der.data, slice->der.size};
        slice->exec_seg_flags |= entitlement_exec_seg_flags(plan->entitlement_values);
    }
    if (plan->inherit & (PRESERVE_PRE_ENCRYPT_HASHES | PRESERVE_RUNTIME)) {
        slice_signature old;
        struct failure ignored = {};
        if (slice_signature_read(file, source, &old, &ignored) == 0) {
            for (size_t number = 0; number < old.directory_count; ++number) {
                const code_directory *directory = &old.directories[number];
                if (directory->hash_type > CS_HASHTYPE_SHA384) {
                    continue;
                }
                if ((plan->inherit & PRESERVE_PRE_ENCRYPT_HASHES) && directory->pre_encrypt_offset != 0) {
                    size_t size = (size_t)directory->code_slots * directory->hash_size;
                    uint8_t *copy = malloc(size == 0 ? 1 : size);
                    memcpy(copy, directory->data + directory->pre_encrypt_offset, size);
                    slice->pre_encrypt[directory->hash_type] = (bytes){copy, size};
                }
                if ((plan->inherit & PRESERVE_RUNTIME) && directory->runtime != 0) {
                    slice->preserved_runtime[directory->hash_type] = directory->runtime;
                }
            }
            slice_signature_free(&old);
        }
        failure_clear(&ignored);
    }
    // SuperBlob::Maker::size: index, components, code directories at the current version over the old extent, and
    // the CMS wrapper.
    size_t count = 1;
    size_t size = options->signature_size_given ? options->signature_size : sizeof(empty_wrapper);
    for (uint32_t slot = 1; slot <= CSSLOT_MAX; ++slot) {
        if (slice->components[slot].data != nullptr) {
            count++;
            size += slice->components[slot].size;
        }
    }
    for (uint32_t type = 1; type <= CS_HASHTYPE_SHA384; ++type) {
        if (plan->digests & (1u << type)) {
            directory_spec spec = slice_directory(plan, slice, type);
            count++;
            size += directory_size(&spec, CS_SUPPORTSRUNTIME, slice_signing_limit(source));
        }
    }
    size += 12 + 8 * count;
    size = (size + 15) & ~(size_t)15;
    if (size > UINT32_MAX) {
        return fail(failure, errSecCSTooBig);
    }
    slice->space = (uint32_t)size;
    return 0;
}

static void slice_plan_free(slice_plan *slice) {
    buffer_free(&slice->der);
    for (uint32_t type = 0; type <= CS_HASHTYPE_SHA384; ++type) {
        free((void *)slice->pre_encrypt[type].data);
    }
}

typedef struct {
    uint32_t type;
    bytes data;
} blob_part;

static int blob_part_compare(const void *a, const void *b) {
    uint32_t left = ((const blob_part *)a)->type;
    uint32_t right = ((const blob_part *)b)->type;
    return left < right ? -1 : left > right;
}

// Builds the code directories of a slice of the allocated file and writes its embedded signature.
static int write_slice(const plan *plan, const slice_plan *slice, macho_file *file, size_t index, failure *failure) {
    const macho_slice *target = &file->slices[index];
    if (!target->has_signature) {
        return fail(failure, errSecCSInternalError);
    }
    uint8_t *data = file->data + target->offset;
    blob_part parts[CSSLOT_MAX + 8];
    size_t count = 0;
    buffer directories[CS_HASHTYPE_SHA384 + 1] = {};
    bool has_sha1 = (plan->digests & (1u << CS_HASHTYPE_SHA1)) != 0;
    uint32_t alternate = CSSLOT_ALTERNATE_CODEDIRECTORIES;
    bool primary_placed = false;
    int status = 0;
    for (uint32_t type = 1; type <= CS_HASHTYPE_SHA384 && status == 0; ++type) {
        if (!(plan->digests & (1u << type))) {
            continue;
        }
        directory_spec spec = slice_directory(plan, slice, type);
        status = directory_build(&spec, data, target->signature_offset, &directories[type]);
        if (status != 0) {
            break;
        }
        bool primary = has_sha1 ? type == CS_HASHTYPE_SHA1 : !primary_placed;
        if (primary) {
            primary_placed = true;
        }
        parts[count++] = (blob_part){primary ? CSSLOT_CODEDIRECTORY : alternate++,
                                     {directories[type].data, directories[type].size}};
    }
    if (status == 0) {
        for (uint32_t slot = 1; slot <= CSSLOT_MAX; ++slot) {
            if (slice->components[slot].data != nullptr) {
                parts[count++] = (blob_part){slot, slice->components[slot]};
            }
        }
        parts[count++] = (blob_part){CSSLOT_SIGNATURESLOT, {empty_wrapper, sizeof(empty_wrapper)}};
        qsort(parts, count, sizeof(blob_part), blob_part_compare);
        buffer blob = {};
        buffer_u32(&blob, CSMAGIC_EMBEDDED_SIGNATURE);
        size_t total = 12 + 8 * count;
        for (size_t number = 0; number < count; ++number) {
            total += parts[number].data.size;
        }
        buffer_u32(&blob, (uint32_t)total);
        buffer_u32(&blob, (uint32_t)count);
        size_t offset = 12 + 8 * count;
        for (size_t number = 0; number < count; ++number) {
            buffer_u32(&blob, parts[number].type);
            buffer_u32(&blob, (uint32_t)offset);
            offset += parts[number].data.size;
        }
        for (size_t number = 0; number < count; ++number) {
            buffer_append(&blob, parts[number].data.data, parts[number].data.size);
        }
        if (blob.size > target->signature_size) {
            status = fail(failure, errSecCSCMSTooLarge);
        } else {
            memcpy(data + target->signature_offset, blob.data, blob.size);
        }
        buffer_free(&blob);
    } else {
        fail(failure, status);
    }
    for (uint32_t type = 0; type <= CS_HASHTYPE_SHA384; ++type) {
        buffer_free(&directories[type]);
    }
    return status;
}

// MARK: - Writing

static int fcopyfile_path(const char *source, int destination) {
    copyfile_state_t state = copyfile_state_alloc();
    copyfile_state_set(state, COPYFILE_STATE_DST_FD, &destination);
    int result = copyfile(source, nullptr, state, COPYFILE_SECURITY | COPYFILE_METADATA);
    copyfile_state_free(state);
    return result;
}

static int write_file(const char *path, const buffer *contents, bool strip_xattrs, failure *failure) {
    char *temporary = nullptr;
    asprintf(&temporary, "%s.cstemp", path);
    int fd = open(temporary, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        int error = errno;
        free(temporary);
        return fail(failure, error);
    }
    size_t done = 0;
    while (done < contents->size) {
        ssize_t count = write(fd, contents->data + done, contents->size - done);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0) {
            int error = errno;
            close(fd);
            unlink(temporary);
            free(temporary);
            return fail(failure, error);
        }
        done += (size_t)count;
    }
    if (fcopyfile_path(path, fd) != 0) {
        int error = errno;
        close(fd);
        unlink(temporary);
        free(temporary);
        return fail(failure, error);
    }
    if (strip_xattrs) {
        fremovexattr(fd, XATTR_FINDERINFO_NAME, 0);
        fremovexattr(fd, XATTR_RESOURCEFORK_NAME, 0);
    }
    close(fd);
    if (rename(temporary, path) != 0) {
        int error = errno;
        unlink(temporary);
        free(temporary);
        return fail(failure, error);
    }
    free(temporary);
    return 0;
}

// MARK: - Signing

static int resolve_identifier(plan *plan, const char *path, const macho_file *file, size_t native,
                              const slice_signature *old, bool signed_before, failure *failure) {
    const sign_options *options = plan->options;
    if (options->identifier != nullptr) {
        plan->identifier = strdup(options->identifier);
        return 0;
    }
    if ((plan->inherit & PRESERVE_IDENTIFIER) && signed_before) {
        plan->identifier = strdup(signature_best(old)->identifier);
        return 0;
    }
    bool explicit = false;
    if (file->slices[native].has_info_plist) {
        CFDictionaryRef info = slice_info_plist(file, &file->slices[native], nullptr);
        if (info == nullptr) {
            return fail(failure, errSecCSBadDictionaryFormat);
        }
        CFTypeRef value = CFDictionaryGetValue(info, kCFBundleIdentifierKey);
        if (value != nullptr && CFGetTypeID(value) != CFStringGetTypeID()) {
            CFRelease(info);
            return fail(failure, errSecCSBadDictionaryFormat);
        }
        if (value != nullptr) {
            CFIndex length = CFStringGetMaximumSizeForEncoding(CFStringGetLength(value), kCFStringEncodingUTF8) + 1;
            plan->identifier = malloc((size_t)length);
            CFStringGetCString(value, plan->identifier, length, kCFStringEncodingUTF8);
            explicit = plan->identifier[0] != '\0';
        }
        CFRelease(info);
    }
    if (plan->identifier == nullptr || plan->identifier[0] == '\0') {
        free(plan->identifier);
        plan->identifier = canonical_identifier(path);
    }
    if (strchr(plan->identifier, '.') == nullptr && options->prefix != nullptr) {
        char *prefixed = nullptr;
        asprintf(&prefixed, "%s%s", options->prefix, plan->identifier);
        free(plan->identifier);
        plan->identifier = prefixed;
    }
    if (strchr(plan->identifier, '.') == nullptr && !explicit) {
        uint8_t identification[20];
        slice_identification(file, &file->slices[native], identification);
        char *unique = hex_string(identification, sizeof(identification));
        char *suffixed = nullptr;
        asprintf(&suffixed, "%s-%s", plan->identifier, unique);
        free(unique);
        free(plan->identifier);
        plan->identifier = suffixed;
    }
    return 0;
}

static uint32_t info_flags(CFDictionaryRef info, bool *found, int *status) {
    *found = false;
    *status = 0;
    if (info == nullptr) {
        return 0;
    }
    CFTypeRef value = CFDictionaryGetValue(info, CFSTR("CSFlags"));
    if (value == nullptr) {
        return 0;
    }
    *found = true;
    if (CFGetTypeID(value) == CFNumberGetTypeID()) {
        uint32_t flags = 0;
        CFNumberGetValue(value, kCFNumberSInt32Type, &flags);
        return flags;
    }
    if (CFGetTypeID(value) != CFStringGetTypeID()) {
        *status = errSecCSBadDictionaryFormat;
        return 0;
    }
    char text[1024];
    CFStringGetCString(value, text, sizeof(text), kCFStringEncodingUTF8);
    uint32_t flags = 0;
    for (char *word = strtok(text, ","); word != nullptr; word = strtok(nullptr, ",")) {
        bool known = false;
        for (const flag_name *item = flag_names; item->name != nullptr; ++item) {
            if (item->signable && strcmp(item->name, word) == 0) {
                flags |= item->value;
                known = true;
                break;
            }
        }
        if (!known) {
            *status = errSecCSInvalidFlags;
            return 0;
        }
    }
    return flags;
}

static int prepare(plan *plan, const char *path, const macho_file *file, size_t native, const slice_signature *old,
                   bool signed_before, failure *failure) {
    const sign_options *options = plan->options;
    if (signed_before && !(signature_best(old)->flags & CS_LINKER_SIGNED)) {
        plan->inherit = options->preserve;
    }
    int status = resolve_identifier(plan, path, file, native, old, signed_before, failure);
    if (status != 0) {
        return status;
    }
    plan->team = options->team;
    if ((plan->team == nullptr || plan->team[0] == '\0') && (plan->inherit & PRESERVE_TEAM_IDENTIFIER)) {
        plan->team = signature_best(old)->team;
    }
    if (options->entitlements != nullptr) {
        plan->entitlements = (bytes){options->entitlements, options->entitlements_size};
    } else if (plan->inherit & PRESERVE_ENTITLEMENTS) {
        plan->entitlements = signature_component(old, CSSLOT_ENTITLEMENTS);
    }
    if (plan->entitlements.data != nullptr && plan->entitlements.size >= 8 &&
        read_be32(plan->entitlements.data) == CSMAGIC_EMBEDDED_ENTITLEMENTS &&
        read_be32(plan->entitlements.data + 4) == plan->entitlements.size) {
        CFDataRef data = CFDataCreate(kCFAllocatorDefault, plan->entitlements.data + 8,
                                      (CFIndex)plan->entitlements.size - 8);
        CFPropertyListRef list =
            CFPropertyListCreateWithData(kCFAllocatorDefault, data, kCFPropertyListImmutable, nullptr, nullptr);
        CFRelease(data);
        if (list != nullptr && CFGetTypeID(list) == CFDictionaryGetTypeID()) {
            plan->entitlement_values = list;
        } else if (list != nullptr) {
            CFRelease(list);
        }
    }
    if (plan->inherit & PRESERVE_LAUNCH_CONSTRAINTS) {
        for (uint32_t slot = 0; slot < 3; ++slot) {
            plan->launch_constraints[slot] = signature_component(old, CSSLOT_LAUNCH_CONSTRAINT_SELF + slot);
        }
    }
    if (plan->inherit & PRESERVE_LIBRARY_CONSTRAINTS) {
        plan->library_constraints = signature_component(old, CSSLOT_LIBRARY_CONSTRAINT);
    }
    CFDictionaryRef info = slice_info_plist(file, &file->slices[native], &plan->info);
    bool have_flags = false;
    if (options->flags_given) {
        plan->flags = options->flags;
        have_flags = true;
    }
    if (!have_flags) {
        plan->flags = info_flags(info, &have_flags, &status);
    }
    if (info != nullptr) {
        CFRelease(info);
    }
    if (status != 0) {
        return fail(failure, status);
    }
    if (!have_flags && (plan->inherit & PRESERVE_RUNTIME)) {
        plan->flags |= signature_best(old)->flags & CS_RUNTIME;
    }
    if (!have_flags && (plan->inherit & PRESERVE_FLAGS)) {
        plan->flags = signature_best(old)->flags & ~(uint32_t)CS_ADHOC;
    }
    if (!options->omit_adhoc_flag) {
        plan->flags |= CS_ADHOC;
    }
    if (options->requirements != nullptr) {
        plan->requirements = (bytes){options->requirements, options->requirements_size};
    } else if ((plan->inherit & PRESERVE_REQUIREMENTS) &&
               superblob_find(&old->blob, CSSLOT_REQUIREMENTS) != nullptr) {
        plan->requirements = signature_component(old, CSSLOT_REQUIREMENTS);
    } else {
        plan->requirements = (bytes){empty_requirements, sizeof(empty_requirements)};
    }
    plan->digests = options->digests != 0 ? options->digests : default_digests(file);
    return 0;
}

static void plan_free(plan *plan) {
    free(plan->identifier);
    if (plan->entitlement_values != nullptr) {
        CFRelease(plan->entitlement_values);
    }
    if (plan->info != nullptr) {
        CFRelease(plan->info);
    }
}

static void report_signed(const char *path) {
    macho_file file;
    file_kind kind;
    struct failure ignored = {};
    char *format = strdup("");
    char *identifier = strdup("");
    if (macho_open(path, &file, &kind, &ignored) == 0 && kind == FILE_MACHO) {
        slice_signature signature;
        if (slice_signature_read(&file, &file.slices[macho_native_slice(&file)], &signature, &ignored) == 0) {
            free(format);
            free(identifier);
            format = file_format(&file);
            identifier = strdup(signature_best(&signature)->identifier);
            slice_signature_free(&signature);
        }
    }
    macho_close(&file);
    failure_clear(&ignored);
    fprintf(stderr, "%s: signed %s [%s]\n", path, format, identifier);
    free(format);
    free(identifier);
}

static int sign_resource_bundle(const char *path, const sign_options *options, failure *failure) {
    if (options->remove || options->force_library_entitlements || options->omit_adhoc_flag ||
        options->generate_pre_encrypt || options->preserve != 0 || options->runtime_version != 0 ||
        options->team != nullptr || options->platform != 0 || options->requirements != nullptr ||
        options->signature_size_given || options->page_size_given || options->flags_given || options->prefix != nullptr ||
        (options->digests != 0 && options->digests != (1u << CS_HASHTYPE_SHA256))) {
        return fail_detail(failure, errSecCSUnimplemented, "unsupported signing options for a resource bundle");
    }
    resource_bundle bundle = {.contents = -1};
    int status = resource_bundle_open(&bundle, path, options, failure);
    if (status != 0) {
        resource_bundle_close(&bundle);
        return status;
    }
    directory_spec spec = {
        .hash_type = CS_HASHTYPE_SHA256,
        .flags = CS_ADHOC,
        .identifier = options->identifier != nullptr ? options->identifier : bundle.identifier,
        .special = {
            [CSSLOT_INFOSLOT] = {CFDataGetBytePtr(bundle.info), (size_t)CFDataGetLength(bundle.info)},
            [CSSLOT_REQUIREMENTS] = {empty_requirements, sizeof(empty_requirements)},
            [CSSLOT_RESOURCEDIR] = {CFDataGetBytePtr(bundle.resources), (size_t)CFDataGetLength(bundle.resources)},
        },
    };
    buffer directory = {};
    bytes info = spec.special[CSSLOT_INFOSLOT];
    status = directory_build(&spec, info.data, info.size, &directory);
    if (status != 0) {
        fail(failure, status);
    } else if (!options->dryrun) {
        status = resource_bundle_write(&bundle, &directory, empty_requirements, sizeof(empty_requirements), failure);
    }
    if (status == 0 && options->verbose > 0) {
        fprintf(stderr, "%s: signed bundle [%s]\n", path, spec.identifier);
    }
    buffer_free(&directory);
    resource_bundle_close(&bundle);
    return status;
}

int sign_path(const char *path, const sign_options *options, failure *failure) {
    if (path_is_bundle(path)) {
        return sign_resource_bundle(path, options, failure);
    }
    macho_file file;
    file_kind kind;
    int status = macho_open(path, &file, &kind, failure);
    if (status != 0) {
        macho_close(&file);
        return status;
    }
    if (kind != FILE_MACHO) {
        macho_close(&file);
        return fail_detail(failure, errSecCSUnimplemented,
                           "signing files other than Mach-O executables and libraries is not supported on this system");
    }
    size_t native = macho_native_slice(&file);
    slice_signature old = {};
    bool signed_before = false;
    if (!options->remove) {
        status = slice_signature_read(&file, &file.slices[native], &old, failure);
        if (status == 0) {
            signed_before = true;
        } else if (status == errSecCSUnsigned) {
            status = 0;
            failure_clear(failure);
        } else {
            macho_close(&file);
            return status;
        }
        if (signed_before && !(signature_best(&old)->flags & CS_LINKER_SIGNED) && !options->force) {
            slice_signature_free(&old);
            macho_close(&file);
            return fail_detail(failure, errSecCSSignatureFailed, "is already signed");
        }
        if (signed_before && options->force) {
            fprintf(stderr, "%s: replacing existing signature\n", path);
        }
    }
    plan plan = {.options = options};
    slice_plan *slices = calloc(file.count, sizeof(slice_plan));
    allocation *allocations = calloc(file.count, sizeof(allocation));
    if (!options->remove) {
        status = prepare(&plan, path, &file, native, &old, signed_before, failure);
        for (size_t index = 0; index < file.count && status == 0; ++index) {
            status = plan_slice(&plan, &file, index, &slices[index], failure);
            allocations[index].space = slices[index].space;
        }
    }
    buffer output = {};
    if (status == 0) {
        char *error = nullptr;
        if (macho_allocate(&file, allocations, &output, &error) != 0) {
            status = fail(failure, errSecCSInternalError);
            free(error);
        }
    }
    if (status == 0 && !options->remove) {
        macho_file allocated;
        file_kind allocated_kind;
        uint8_t *copy = output.data;
        status = macho_parse(copy, output.size, &allocated, &allocated_kind, failure);
        if (status == 0 && allocated.count != file.count) {
            status = fail(failure, errSecCSInternalError);
        }
        for (size_t index = 0; index < file.count && status == 0; ++index) {
            status = write_slice(&plan, &slices[index], &allocated, index, failure);
        }
        allocated.data = nullptr;
        macho_close(&allocated);
    }
    if (status == 0 && !options->dryrun) {
        status = write_file(path, &output, options->strip_xattrs, failure);
    }
    buffer_free(&output);
    for (size_t index = 0; index < file.count; ++index) {
        slice_plan_free(&slices[index]);
    }
    free(slices);
    free(allocations);
    plan_free(&plan);
    slice_signature_free(&old);
    macho_close(&file);
    if (status == 0 && options->verbose > 0) {
        report_signed(path);
    }
    return status;
}
