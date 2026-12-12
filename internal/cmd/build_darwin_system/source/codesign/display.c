#include "codesign.h"

#include <Security/Security.h>
#include <errno.h>
#include <math.h>
#include <sys/xattr.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const flag_name flag_names[] = {
    {"host", 0x1, true},
    {"adhoc", 0x2, false},
    {"hard", 0x100, true},
    {"kill", 0x200, true},
    {"expires", 0x400, true},
    {"restrict", 0x800, true},
    {"enforcement", 0x1000, true},
    {"library-validation", 0x2000, true},
    {"runtime", 0x10000, true},
    {"linker-signed", 0x20000, true},
    {nullptr, 0, false},
};

char *flags_text(uint32_t flags) {
    buffer text = {};
    char head[16];
    snprintf(head, sizeof(head), "0x%x", flags);
    buffer_append(&text, head, strlen(head));
    if (flags == 0) {
        buffer_append(&text, "(none)", 7);
        return (char *)text.data;
    }
    buffer_u8(&text, '(');
    uint32_t rest = flags;
    for (const flag_name *item = flag_names; item->name != nullptr; ++item) {
        if (flags & item->value) {
            if (text.data[text.size - 1] != '(') {
                buffer_u8(&text, ',');
            }
            buffer_append(&text, item->name, strlen(item->name));
            rest &= ~item->value;
        }
    }
    if (rest != 0) {
        if (text.data[text.size - 1] != '(') {
            buffer_u8(&text, ',');
        }
        buffer_append(&text, "???", 3);
    }
    buffer_append(&text, ")", 2);
    return (char *)text.data;
}

static void print_hex_line(FILE *output, const char *format, const uint8_t *data, size_t size) {
    char *hex = hex_string(data, size);
    fprintf(output, format, hex);
    fputc('\n', output);
    free(hex);
}

static const char *const launch_constraint_names[] = {"Self", "Parent", "Responsible"};

static CFDictionaryRef constraint_values(const blob_entry *entry) {
    return entry == nullptr || entry->size <= 8 ? nullptr : entitlements_from_der(entry->data + 8, entry->size - 8);
}

static void time_text(CFAbsoluteTime time, char *text, size_t size) {
    CFLocaleRef locale = CFLocaleCopyCurrent();
    CFDateFormatterRef formatter =
        CFDateFormatterCreate(kCFAllocatorDefault, locale, kCFDateFormatterMediumStyle, kCFDateFormatterMediumStyle);
    CFStringRef string = CFDateFormatterCreateStringWithAbsoluteTime(kCFAllocatorDefault, formatter, time);
    CFStringGetCString(string, text, (CFIndex)size, kCFStringEncodingUTF8);
    CFRelease(string);
    CFRelease(formatter);
    CFRelease(locale);
}

static void print_time(const char *label, CFAbsoluteTime time) {
    char text[256];
    time_text(time, text, sizeof(text));
    fprintf(stderr, "%s=%s\n", label, text);
}

static void print_authorities(CFArrayRef certificates) {
    if (certificates == nullptr) {
        fputs("Authority=(unavailable)\n", stderr);
        return;
    }
    for (CFIndex index = 0, count = CFArrayGetCount(certificates); index < count; ++index) {
        CFStringRef name = nullptr;
        SecCertificateCopyCommonName((SecCertificateRef)CFArrayGetValueAtIndex(certificates, index), &name);
        char text[1024] = "";
        if (name != nullptr) {
            CFStringGetCString(name, text, sizeof(text), kCFStringEncodingUTF8);
            CFRelease(name);
        }
        fprintf(stderr, "Authority=%s\n", text);
    }
}

static int print_details(const char *path, const macho_file *file, const macho_slice *slice,
                         const slice_signature *signature, const cms_info *cms, const display_options *options,
                         failure *failure) {
    int verbose = options->verbose;
    const code_directory *best = signature_best(signature);
    const code_directory *primary = &signature->directories[0];
    (void)path;
    fprintf(stderr, "Identifier=%s\n", best->identifier);
    char *format = file_format(file);
    fprintf(stderr, "Format=%s\n", format);
    free(format);
    char *flags = flags_text(best->flags);
    fprintf(stderr, "CodeDirectory v=%x size=%d flags=%s hashes=%d+%d location=%s\n", best->version, (int)best->size,
            flags, best->code_slots, best->special_slots, "embedded");
    free(flags);
    if (best->platform != 0) {
        fprintf(stderr, "Platform identifier=%d\n", best->platform);
    }
    if (verbose >= 4 && slice->has_version) {
        fprintf(stderr, "VersionPlatform=%d\nVersionMin=%d\nVersionSDK=%d\n", slice->platform, slice->min_version,
                slice->sdk_version);
    }
    if (verbose >= 3) {
        fprintf(stderr, "Hash type=%s size=%d\n", digest_name(best->hash_type), best->hash_size);
        buffer choices = {};
        for (uint32_t type = 1; type <= CS_HASHTYPE_SHA384; ++type) {
            for (size_t index = 0; index < signature->directory_count; ++index) {
                const code_directory *directory = &signature->directories[index];
                if (directory->hash_type != type) {
                    continue;
                }
                uint8_t hash[64];
                code_directory_hash(directory, hash);
                char *truncated = hex_string(hash, 20);
                char *full = hex_string(hash, digest_size(type));
                fprintf(stderr, "CandidateCDHash %s=%s\n", digest_name(type), truncated);
                fprintf(stderr, "CandidateCDHashFull %s=%s\n", digest_name(type), full);
                free(truncated);
                free(full);
                if (choices.size > 0) {
                    buffer_u8(&choices, ',');
                }
                buffer_append(&choices, digest_name(type), strlen(digest_name(type)));
            }
        }
        buffer_u8(&choices, 0);
        fprintf(stderr, "Hash choices=%s\n", (char *)choices.data);
        buffer_free(&choices);
        uint8_t cms_digest[64];
        digest(best->hash_type, primary->data, primary->size, cms_digest);
        print_hex_line(stderr, "CMSDigest=%s", cms_digest, digest_size(best->hash_type));
        fprintf(stderr, "CMSDigestType=%d\n", best->hash_type);
        if (verbose >= 4) {
            if (best->version >= CS_SUPPORTSEXECSEG) {
                fprintf(stderr, "Executable Segment base=%llu\n", (unsigned long long)best->exec_seg_base);
                fprintf(stderr, "Executable Segment limit=%llu\n", (unsigned long long)best->exec_seg_limit);
                fprintf(stderr, "Executable Segment flags=0x%llx\n", (unsigned long long)best->exec_seg_flags);
            }
            if (best->page_size == 0) {
                fputs("Page size=none\n", stderr);
            } else {
                fprintf(stderr, "Page size=%u\n", 1u << best->page_size);
            }
        }
        if (verbose >= 5) {
            // codesign stops one short of slot -1 at -dvvvvv.
            int end = verbose == 5 ? -1 : (int)best->code_slots;
            for (int slot = -(int)best->special_slots; slot < end; ++slot) {
                char *hex = hex_string(code_directory_slot(best, slot), best->hash_size);
                fprintf(stderr, "%6d=%s\n", slot, hex);
                free(hex);
            }
            if (best->version >= CS_SUPPORTSRUNTIME && best->pre_encrypt_offset != 0) {
                for (int slot = 0; slot < end; ++slot) {
                    char *hex = hex_string(best->data + best->pre_encrypt_offset + (size_t)slot * best->hash_size,
                                           best->hash_size);
                    fprintf(stderr, "~%6d=%s\n", slot, hex);
                    free(hex);
                }
            }
        }
        bool launch = false;
        for (uint32_t index = 0; index < 3; ++index) {
            const blob_entry *entry = superblob_find(&signature->blob, CSSLOT_LAUNCH_CONSTRAINT_SELF + index);
            if (entry == nullptr) {
                continue;
            }
            if (!launch) {
                fputs("Launch Constraints:\n", stderr);
                launch = true;
            }
            fprintf(stderr, "\tHas %s Launch Constraints\n", launch_constraint_names[index]);
            if (verbose >= 4) {
                CFDictionaryRef values = constraint_values(entry);
                if (values != nullptr) {
                    entitlements_print_brackets(values, 1, stdout);
                    CFRelease(values);
                }
            }
        }
        const blob_entry *library = superblob_find(&signature->blob, CSSLOT_LIBRARY_CONSTRAINT);
        if (library != nullptr) {
            fputs("Library Load Constraints:\n\tHas Library Load Constraints\n", stderr);
            if (verbose >= 4) {
                CFDictionaryRef values = constraint_values(library);
                if (values != nullptr) {
                    entitlements_print_brackets(values, 1, stdout);
                    CFRelease(values);
                }
            }
        }
        uint8_t hash[64];
        code_directory_hash(best, hash);
        print_hex_line(stderr, "CDHash=%s", hash, 20);
    }
    if (signature->cms == nullptr || signature->cms->size <= 8) {
        fputs("Signature=adhoc\n", stderr);
    } else {
        fprintf(stderr, "Signature size=%d\n", (int)(signature->cms->size - 8));
        if (verbose >= 2) {
            print_authorities(cms->certificates);
        }
        CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
        if (cms->has_timestamp) {
            print_time("Timestamp", cms->timestamp);
            if (now < cms->timestamp - 180) {
                return fail_detail(failure, 1, "postdated timestamp or bad system clock");
            }
            if (cms->has_signing_time && fabs(cms->signing_time - cms->timestamp) > 180) {
                char text[256];
                time_text(cms->signing_time, text, sizeof(text));
                fprintf(stderr, "%s: timestamp mismatch: internal time %s (%g seconds apart)\n", path, text,
                        fabs(cms->signing_time - cms->timestamp));
            }
        } else if (cms->has_signing_time) {
            print_time("Signed Time", cms->signing_time);
            if (now < cms->signing_time - 180) {
                fprintf(stderr, "%s: postdated signing date or bad system clock\n", path);
            }
        }
    }
    CFDictionaryRef info = slice_info_plist(file, slice, nullptr);
    if (info != nullptr && code_directory_slot_present(best, -CSSLOT_INFOSLOT)) {
        fprintf(stderr, "Info.plist entries=%d\n", (int)CFDictionaryGetCount(info));
    } else {
        fputs("Info.plist=not bound\n", stderr);
    }
    if (info != nullptr) {
        CFRelease(info);
    }
    if (best->team != nullptr) {
        fprintf(stderr, "TeamIdentifier=%s\n", best->team);
    } else {
        fputs("TeamIdentifier=not set\n", stderr);
    }
    if ((best->flags & CS_RUNTIME) && best->version >= CS_SUPPORTSRUNTIME) {
        fprintf(stderr, "Runtime Version=%d.%d.%d\n", best->runtime >> 16, (best->runtime >> 8) & 0xff,
                best->runtime & 0xff);
    }
    fputs("Sealed Resources=none\n", stderr);
    if (options->requirements == nullptr) {
        const blob_entry *requirements = superblob_find(&signature->blob, CSSLOT_REQUIREMENTS);
        if (requirements != nullptr && requirements->size >= 12) {
            fprintf(stderr, "Internal requirements count=%d size=%d\n", (int)read_be32(requirements->data + 8),
                    (int)requirements->size);
        } else {
            fputs("Internal requirements=none\n", stderr);
        }
    }
    if (verbose >= 2 && signature->cms != nullptr) {
        fputs("Total signatures=1\nChosen signature=1\n", stderr);
    }
    return 0;
}

static FILE *open_output(const char *target, bool *close) {
    *close = false;
    if (strcmp(target, "-") == 0) {
        return stdout;
    }
    FILE *file = fopen(target, "w");
    *close = file != nullptr;
    return file;
}

static int print_requirements(const macho_file *file, size_t native, const slice_state *state, const char *target,
                              failure *failure) {
    const blob_entry *requirements = superblob_find(&state->signature.blob, CSSLOT_REQUIREMENTS);
    char *text = nullptr;
    if (requirements != nullptr) {
        text = requirements_text(requirements->data, requirements->size);
        if (text == nullptr) {
            return fail(failure, errSecCSReqInvalid);
        }
    }
    buffer designated;
    bool explicit;
    int status = designated_requirement_of(file, native, state, &designated, &explicit, failure);
    if (status != 0) {
        free(text);
        return status;
    }
    char *implicit = nullptr;
    if (!explicit) {
        implicit = requirement_text(designated.data, designated.size);
        if (implicit == nullptr) {
            buffer_free(&designated);
            free(text);
            return fail(failure, errSecCSReqInvalid);
        }
    }
    buffer_free(&designated);
    bool close;
    FILE *output = open_output(target, &close);
    if (output == nullptr) {
        free(text);
        free(implicit);
        return fail(failure, errno);
    }
    if (text != nullptr) {
        fputs(text, output);
    }
    if (implicit != nullptr) {
        fprintf(output, "# designated => %s\n", implicit);
    }
    if (close) {
        fclose(output);
    }
    free(text);
    free(implicit);
    return 0;
}

static int print_entitlements(const slice_signature *signature, const display_options *options, failure *failure) {
    const char *target = options->entitlements;
    bool legacy = target[0] == ':';
    if (legacy) {
        target++;
        fputs("warning: Specifying ':' in the path is deprecated and will not work in a future release\n", stderr);
    }
    const blob_entry *xml = superblob_find(&signature->blob, CSSLOT_ENTITLEMENTS);
    const blob_entry *der = superblob_find(&signature->blob, CSSLOT_DER_ENTITLEMENTS);
    CFDictionaryRef values = nullptr;
    buffer encoded = {};
    if (der != nullptr && der->size > 8) {
        values = entitlements_from_der(der->data + 8, der->size - 8);
        buffer_append(&encoded, der->data + 8, der->size - 8);
    } else if (xml != nullptr) {
        values = entitlements_values(xml->data, xml->size);
        if (values != nullptr && !entitlements_der(values, &encoded)) {
            buffer_free(&encoded);
        }
    }
    if (xml == nullptr && der == nullptr) {
        return 0;
    }
    if (values == nullptr) {
        fputs("warning: binary contains an invalid entitlements blob. The OS will ignore these entitlements.\n",
              stderr);
        buffer_free(&encoded);
        return 0;
    }
    bool close;
    FILE *output = open_output(target, &close);
    if (output == nullptr) {
        CFRelease(values);
        buffer_free(&encoded);
        return fail(failure, errno);
    }
    if (options->entitlements_der) {
        fwrite(encoded.data, 1, encoded.size, output);
    } else if (options->entitlements_xml || legacy) {
        entitlements_print_xml(values, output);
    } else {
        entitlements_print_brackets(values, 0, output);
    }
    if (close) {
        fclose(output);
    }
    CFRelease(values);
    buffer_free(&encoded);
    return 0;
}

static int extract_certificates(const cms_info *cms, const char *prefix, failure *failure) {
    for (CFIndex index = 0, count = cms->certificates == nullptr ? 0 : CFArrayGetCount(cms->certificates);
         index < count; ++index) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s%ld", prefix, (long)index);
        CFDataRef data = SecCertificateCopyData((SecCertificateRef)CFArrayGetValueAtIndex(cms->certificates, index));
        FILE *file = fopen(path, "wb");
        if (file == nullptr) {
            CFRelease(data);
            return fail(failure, errno);
        }
        fwrite(CFDataGetBytePtr(data), 1, (size_t)CFDataGetLength(data), file);
        fclose(file);
        CFRelease(data);
    }
    return 0;
}

int display_path(const char *path, const display_options *options, failure *failure) {
    if (path_is_bundle(path)) {
        return fail_detail(failure, errSecCSUnimplemented,
                           "bundles (sealed resources, CodeResources) are not supported on this system");
    }
    macho_file file;
    file_kind kind;
    int status = macho_open(path, &file, &kind, failure);
    if (status == 0 && kind != FILE_MACHO) {
        status = getxattr(path, "com.apple.cs.CodeDirectory", nullptr, 0, 0, 0) >= 0
                     ? fail_detail(failure, errSecCSUnimplemented,
                                   "signatures stored in extended attributes are not supported on this system")
                     : fail(failure, errSecCSUnsigned);
    }
    size_t native = 0;
    if (status == 0) {
        status = select_slice(&file, options->has_architecture, options->cpu_type, options->cpu_subtype, &native,
                              failure);
    }
    slice_state state = {};
    if (status == 0) {
        status = slice_signature_read(&file, &file.slices[native], &state.signature, failure);
    }
    if (status != 0) {
        macho_close(&file);
        return status;
    }
    const macho_slice *slice = &file.slices[native];
    if (state.signature.cms != nullptr && state.signature.cms->size > 8) {
        struct failure ignored = {};
        if (cms_verify(&state.signature, &state.signature.directories[0], &state.cms, &ignored) != 0) {
            cms_info_free(&state.cms);
        }
        failure_clear(&ignored);
    }
    state.info = slice_info_plist(&file, slice, nullptr);
    const blob_entry *entitlements = superblob_find(&state.signature.blob, CSSLOT_ENTITLEMENTS);
    if (entitlements != nullptr) {
        state.entitlements = entitlements_values(entitlements->data, entitlements->size);
    }
    char resolved[PATH_MAX];
    fprintf(stderr, "Executable=%s\n", realpath(path, resolved) != nullptr ? resolved : path);
    if (options->verbose >= 1) {
        status = print_details(path, &file, slice, &state.signature, &state.cms, options, failure);
    }
    if (status == 0 && options->requirements != nullptr) {
        status = print_requirements(&file, native, &state, options->requirements, failure);
    }
    if (status == 0 && options->entitlements != nullptr) {
        status = print_entitlements(&state.signature, options, failure);
    }
    if (status == 0 && options->certificates != nullptr) {
        status = extract_certificates(&state.cms, options->certificates, failure);
    }
    slice_state_free(&state);
    macho_close(&file);
    return status;
}
