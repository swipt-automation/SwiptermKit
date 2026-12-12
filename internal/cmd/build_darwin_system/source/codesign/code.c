#include "codesign.h"

#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <mach-o/loader.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static CFDictionaryRef dictionary_from_file(const char *path) {
    FILE *file = fopen(path, "rb");
    if (file == nullptr) {
        return nullptr;
    }
    buffer contents = {};
    uint8_t chunk[16384];
    size_t count;
    while ((count = fread(chunk, 1, sizeof(chunk), file)) > 0) {
        buffer_append(&contents, chunk, count);
    }
    fclose(file);
    if (contents.size == 0) {
        buffer_free(&contents);
        return nullptr;
    }
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, contents.data, (CFIndex)contents.size);
    buffer_free(&contents);
    CFPropertyListRef list =
        CFPropertyListCreateWithData(kCFAllocatorDefault, data, kCFPropertyListImmutable, nullptr, nullptr);
    CFRelease(data);
    if (list != nullptr && CFGetTypeID(list) != CFDictionaryGetTypeID()) {
        CFRelease(list);
        return nullptr;
    }
    return list;
}

static bool bundle_runs(const char *bundle, const char *plist, const char *executable) {
    CFDictionaryRef info = dictionary_from_file(plist);
    if (info == nullptr) {
        return false;
    }
    char name[PATH_MAX];
    bool matches = false;
    CFTypeRef value = CFDictionaryGetValue(info, kCFBundleExecutableKey);
    if (value != nullptr && CFGetTypeID(value) == CFStringGetTypeID()) {
        matches = CFStringGetCString(value, name, sizeof(name), kCFStringEncodingUTF8) && strcmp(name, executable) == 0;
    } else {
        char copy[PATH_MAX];
        snprintf(copy, sizeof(copy), "%s", bundle);
        snprintf(name, sizeof(name), "%s", basename(copy));
        char *dot = strrchr(name, '.');
        if (dot != nullptr && dot != name) {
            *dot = '\0';
        }
        matches = strcmp(name, executable) == 0;
    }
    CFRelease(info);
    return matches;
}

// DiskRep::bestGuess treats directories, and files that are the main executable of a bundle, as bundles.
bool path_is_bundle(const char *path) {
    struct stat info;
    if (stat(path, &info) != 0) {
        return false;
    }
    if (S_ISDIR(info.st_mode)) {
        return true;
    }
    char resolved[PATH_MAX];
    if (realpath(path, resolved) == nullptr) {
        return false;
    }
    char copy[PATH_MAX];
    snprintf(copy, sizeof(copy), "%s", resolved);
    char executable[PATH_MAX];
    snprintf(executable, sizeof(executable), "%s", basename(copy));
    snprintf(copy, sizeof(copy), "%s", resolved);
    char directory[PATH_MAX];
    snprintf(directory, sizeof(directory), "%s", dirname(copy));
    char plist[PATH_MAX + 32];
    size_t length = strlen(directory);
    const char *nested = "/Contents/MacOS";
    if (length > strlen(nested) && strcmp(directory + length - strlen(nested), nested) == 0) {
        char bundle[PATH_MAX];
        snprintf(bundle, sizeof(bundle), "%.*s", (int)(length - strlen(nested)), directory);
        snprintf(plist, sizeof(plist), "%s/Contents/Info.plist", bundle);
        if (bundle_runs(bundle, plist, executable)) {
            return true;
        }
    }
    snprintf(plist, sizeof(plist), "%s/Info.plist", directory);
    return bundle_runs(directory, plist, executable);
}

CFDictionaryRef slice_info_plist(const macho_file *file, const macho_slice *slice, CFDataRef *raw) {
    if (raw != nullptr) {
        *raw = nullptr;
    }
    if (!slice->has_info_plist || slice->info_plist_offset > slice->size ||
        slice->info_plist_size > slice->size - slice->info_plist_offset) {
        return nullptr;
    }
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, slice_data(file, slice) + slice->info_plist_offset,
                                  (CFIndex)slice->info_plist_size);
    CFPropertyListRef list =
        CFPropertyListCreateWithData(kCFAllocatorDefault, data, kCFPropertyListImmutable, nullptr, nullptr);
    if (raw != nullptr) {
        *raw = data;
    } else {
        CFRelease(data);
    }
    if (list != nullptr && CFGetTypeID(list) != CFDictionaryGetTypeID()) {
        CFRelease(list);
        return nullptr;
    }
    return list;
}

char *file_format(const macho_file *file) {
    buffer text = {};
    const char *prefix = file->universal ? "Mach-O universal (" : "Mach-O thin (";
    buffer_append(&text, prefix, strlen(prefix));
    size_t *order = calloc(file->count, sizeof(size_t));
    macho_sorted(file, order);
    for (size_t index = 0; index < file->count; ++index) {
        char scratch[32];
        const macho_slice *slice = &file->slices[order[index]];
        const char *name = architecture_name(slice->cpu_type, slice->cpu_subtype, scratch, sizeof(scratch));
        if (index > 0) {
            buffer_u8(&text, ' ');
        }
        buffer_append(&text, name, strlen(name));
    }
    free(order);
    buffer_append(&text, ")", 2);
    return (char *)text.data;
}

// MachORep::identificationFor: the UUID, or a digest of the header and load commands.
void slice_identification(const macho_file *file, const macho_slice *slice, uint8_t out[20]) {
    if (slice->has_uuid) {
        memcpy(out, "UUID", 4);
        memcpy(out + 4, slice->uuid, 16);
        return;
    }
    CC_SHA1_CTX context;
    CC_SHA1_Init(&context);
    CC_SHA1_Update(&context, slice_data(file, slice), sizeof(struct mach_header));
    CC_SHA1_Update(&context, slice_data(file, slice) + slice->header_size, slice->sizeofcmds);
    CC_SHA1_Final(out, &context);
}

// DiskRep::canonicalIdentifier.
char *canonical_identifier(const char *path) {
    const char *slash = strrchr(path, '/');
    char *name = strdup(slash == nullptr ? path : slash + 1);
    char *dot = strrchr(name, '.');
    if (dot != nullptr && strchr("0123456789", dot[1]) == nullptr) {
        *dot = '\0';
    }
    if (strchr("0123456789.", name[0]) != nullptr) {
        return name;
    }
    size_t position = strlen(name) - 1;
    while (strchr("0123456789.", name[position]) != nullptr) {
        position--;
    }
    position++;
    if (name[position] == '.') {
        position++;
    }
    while (name[position] != '\0' && strchr("0123456789", name[position]) != nullptr) {
        position++;
    }
    name[position] = '\0';
    return name;
}
