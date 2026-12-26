#include "runner/loader/signature.h"

#include "shared/plist.h"

#include <fcntl.h>
#include <libkern/OSByteOrder.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum : uint32_t {
    CS_ADHOC = 0x2,
    CS_RUNTIME = 0x10000,
    CS_EXECSEG_MAIN_BINARY = 0x1,
    // Offsets into a CodeDirectory, and the versions that introduced its later fields.
    CD_VERSION = 8,
    CD_FLAGS = 12,
    CD_IDENTIFIER_OFFSET = 20,
    CD_TEAM_OFFSET = 48,
    CD_EXEC_SEGMENT_FLAGS = 80,
    CD_SUPPORTS_TEAM = 0x20200,
    CD_SUPPORTS_EXEC_SEGMENT = 0x20400,
};

// A superblob starts with its magic, its length and the count of its slots, each of which has a type and an offset.
enum : size_t {
    SUPERBLOB_HEADER = 12,
    SLOT_SIZE = 8,
    BLOB_HEADER = 8,
    READ_SLOTS = 64,
    READ_ENTITLEMENTS_MAX = 1 << 20,
};

static uint32_t slot_type(const uint8_t *signature, uint32_t index) {
    return OSReadBigInt32(signature, SUPERBLOB_HEADER + index * SLOT_SIZE);
}

static const uint8_t *slot_blob(const uint8_t *signature, size_t length, uint32_t index, size_t *size) {
    size_t offset = OSReadBigInt32(signature, SUPERBLOB_HEADER + index * SLOT_SIZE + 4);
    if (offset > length || length - offset < BLOB_HEADER) {
        return nullptr;
    }
    *size = OSReadBigInt32(signature, offset + 4);
    return *size >= BLOB_HEADER && *size <= length - offset ? signature + offset : nullptr;
}

static const uint8_t *embedded_signature(const darwin_image *image, size_t *length, uint32_t *count) {
    if (image == nullptr || image->signature == nullptr || image->slice == nullptr ||
        image->signature->datasize < SUPERBLOB_HEADER) {
        return nullptr;
    }
    const uint8_t *signature = image->slice + image->signature->dataoff;
    *length = image->signature->datasize;
    *count = OSReadBigInt32(signature, 8);
    return OSReadBigInt32(signature, 0) == DARWIN_CSMAGIC_EMBEDDED_SIGNATURE &&
                   *count <= (*length - SUPERBLOB_HEADER) / SLOT_SIZE
               ? signature
               : nullptr;
}

const uint8_t *darwin_signature_blob(const darwin_image *image, uint32_t slot, uint32_t magic, size_t *size) {
    if (image != nullptr) {
        if (slot == DARWIN_CSSLOT_ENTITLEMENTS && magic == DARWIN_CSMAGIC_ENTITLEMENTS &&
            image->xml_entitlements != nullptr) {
            *size = image->xml_entitlements_size;
            return image->xml_entitlements;
        }
        if (slot == DARWIN_CSSLOT_DER_ENTITLEMENTS && magic == DARWIN_CSMAGIC_DER_ENTITLEMENTS &&
            image->der_entitlements != nullptr) {
            *size = image->der_entitlements_size;
            return image->der_entitlements;
        }
    }
    size_t length;
    uint32_t count;
    const uint8_t *signature = embedded_signature(image, &length, &count);
    for (uint32_t i = 0; signature != nullptr && i < count; ++i) {
        if (slot_type(signature, i) == slot) {
            const uint8_t *blob = slot_blob(signature, length, i, size);
            return blob != nullptr && OSReadBigInt32(blob, 0) == magic ? blob : nullptr;
        }
    }
    return nullptr;
}

static const char *directory_string(const darwin_image *image, uint32_t version, size_t field) {
    size_t size;
    const uint8_t *directory =
        darwin_signature_blob(image, DARWIN_CSSLOT_CODEDIRECTORY, DARWIN_CSMAGIC_CODEDIRECTORY, &size);
    if (directory == nullptr || size < field + 4 || OSReadBigInt32(directory, CD_VERSION) < version) {
        return nullptr;
    }
    size_t offset = OSReadBigInt32(directory, field);
    return offset != 0 && offset < size && memchr(directory + offset, '\0', size - offset) != nullptr
               ? (const char *)directory + offset
               : nullptr;
}

const char *darwin_signature_identifier(const darwin_image *image) {
    return image->identifier ?: directory_string(image, 0, CD_IDENTIFIER_OFFSET);
}

const char *darwin_signature_team_identifier(const darwin_image *image) {
    return image->team_identifier ?: directory_string(image, CD_SUPPORTS_TEAM, CD_TEAM_OFFSET);
}

static char *copy_string(const char *string) {
    return string != nullptr ? strdup(string) : nullptr;
}

static uint8_t *copy_blob(const darwin_image *image, uint32_t slot, uint32_t magic, size_t *size_out) {
    size_t size = 0;
    const uint8_t *blob = darwin_signature_blob(image, slot, magic, &size);
    if (blob == nullptr || size == 0) {
        return nullptr;
    }
    uint8_t *copy = malloc(size);
    if (copy != nullptr) {
        memcpy(copy, blob, size);
        *size_out = size;
    }
    return copy;
}

void darwin_signature_detach(darwin_image *image) {
    if (image == nullptr || image->signature == nullptr || image->slice == nullptr) {
        return;
    }
    if (image->xml_entitlements == nullptr) {
        image->xml_entitlements =
            copy_blob(image, DARWIN_CSSLOT_ENTITLEMENTS, DARWIN_CSMAGIC_ENTITLEMENTS, &image->xml_entitlements_size);
    }
    if (image->der_entitlements == nullptr) {
        image->der_entitlements = copy_blob(image, DARWIN_CSSLOT_DER_ENTITLEMENTS, DARWIN_CSMAGIC_DER_ENTITLEMENTS,
                                            &image->der_entitlements_size);
    }
    if (image->identifier == nullptr) {
        image->identifier = copy_string(darwin_signature_identifier(image));
    }
    if (image->team_identifier == nullptr) {
        image->team_identifier = copy_string(darwin_signature_team_identifier(image));
    }
}

static bool read_exactly(int fd, void *buffer, size_t size, off_t offset) {
    return pread(fd, buffer, size, offset) == (ssize_t)size;
}

static xpc_object_t read_entitlements(int fd, off_t offset, size_t available) {
    uint8_t header[BLOB_HEADER];
    if (available < sizeof(header) || !read_exactly(fd, header, sizeof(header), offset) ||
        OSReadBigInt32(header, 0) != DARWIN_CSMAGIC_ENTITLEMENTS) {
        return nullptr;
    }
    size_t size = OSReadBigInt32(header, 4);
    if (size <= sizeof(header) || size > available || size > READ_ENTITLEMENTS_MAX) {
        return nullptr;
    }
    size -= sizeof(header);
    void *plist = malloc(size);
    xpc_object_t values = plist && read_exactly(fd, plist, size, offset + (off_t)sizeof(header))
                              ? xpc_create_from_plist(plist, size)
                              : nullptr;
    free(plist);
    if (values && xpc_get_type(values) != XPC_TYPE_DICTIONARY) {
        xpc_release(values);
        return nullptr;
    }
    return values;
}

void darwin_signature_read_jit(int fd, off_t offset, size_t size, darwin_jit_traits *jit) {
    uint8_t slots[SUPERBLOB_HEADER + READ_SLOTS * SLOT_SIZE];
    ssize_t length = pread(fd, slots, size < sizeof(slots) ? size : sizeof(slots), offset);
    if (length < (ssize_t)SUPERBLOB_HEADER || OSReadBigInt32(slots, 0) != DARWIN_CSMAGIC_EMBEDDED_SIGNATURE) {
        return;
    }
    uint32_t count = OSReadBigInt32(slots, 8);
    bool hardened = false, permitted = false;
    for (uint32_t i = 0; i < count && SUPERBLOB_HEADER + ((size_t)i + 1) * SLOT_SIZE <= (size_t)length; ++i) {
        uint32_t type = slot_type(slots, i);
        size_t start = OSReadBigInt32(slots, SUPERBLOB_HEADER + i * SLOT_SIZE + 4);
        if (start > size) {
            continue;
        }
        uint8_t flags[4];
        if (type == DARWIN_CSSLOT_CODEDIRECTORY && size - start >= CD_FLAGS + sizeof(flags) &&
            read_exactly(fd, flags, sizeof(flags), offset + (off_t)start + CD_FLAGS)) {
            hardened = OSReadBigInt32(flags, 0) & CS_RUNTIME;
        } else if (type == DARWIN_CSSLOT_ENTITLEMENTS) {
            xpc_object_t values = read_entitlements(fd, offset + (off_t)start, size - start);
            if (values) {
                jit->expects_jit = xpc_dictionary_get_bool(values, "com.apple.security.cs.allow-jit");
                // macOS 27.3 grants MAP_JIT for each of these.
                permitted =
                    jit->expects_jit ||
                    xpc_dictionary_get_bool(values, "com.apple.security.cs.allow-unsigned-executable-memory") ||
                    xpc_dictionary_get_bool(values, "com.apple.security.cs.disable-executable-page-protection");
                xpc_release(values);
            }
        }
    }
    jit->denies_jit = hardened && !permitted;
}

static void write_slot(uint8_t *signature, uint32_t index, uint32_t type, size_t offset) {
    OSWriteBigInt32(signature, SUPERBLOB_HEADER + index * SLOT_SIZE, type);
    OSWriteBigInt32(signature, SUPERBLOB_HEADER + index * SLOT_SIZE + 4, (uint32_t)offset);
}

// CoreTrust rejects the macOS platform policy of Apple-signed guest binaries, and TXM strips
// execute permission from mappings whose CodeDirectory has CS_EXECSEG_MAIN_BINARY set.
// Build an in-memory ad-hoc signature with that bit cleared so the file can be mapped executable.
static uint8_t *adhoc_signature(const darwin_image *image, size_t *size) {
    size_t length;
    uint32_t count;
    const uint8_t *signature = embedded_signature(image, &length, &count);
    if (signature == nullptr) {
        return nullptr;
    }
    uint32_t kept = 0;
    for (uint32_t i = 0; i < count; ++i) {
        kept += slot_type(signature, i) != DARWIN_CSSLOT_CMS;
    }
    size_t capacity = length + SLOT_SIZE + BLOB_HEADER;
    size_t cursor = SUPERBLOB_HEADER + ((size_t)kept + 1) * SLOT_SIZE;
    uint8_t *output = calloc(1, capacity);
    for (uint32_t i = 0, slot = 0; i < count; ++i) {
        uint32_t type = slot_type(signature, i);
        if (type == DARWIN_CSSLOT_CMS) {
            continue;
        }
        size_t blob_size = 0;
        const uint8_t *blob = slot_blob(signature, length, i, &blob_size);
        if (blob == nullptr || blob_size > capacity - BLOB_HEADER - cursor) {
            free(output);
            return nullptr;
        }
        uint8_t *copy = output + cursor;
        write_slot(output, slot++, type, cursor);
        memcpy(copy, blob, blob_size);
        if (type == DARWIN_CSSLOT_REQUIREMENTS && blob_size > SUPERBLOB_HEADER) {
            blob_size = SUPERBLOB_HEADER;
            OSWriteBigInt32(copy, 4, (uint32_t)blob_size);
            OSWriteBigInt32(copy, 8, 0);
        } else if (OSReadBigInt32(blob, 0) == DARWIN_CSMAGIC_CODEDIRECTORY && blob_size >= CD_TEAM_OFFSET + 4) {
            uint32_t version = OSReadBigInt32(blob, CD_VERSION);
            OSWriteBigInt32(copy, CD_FLAGS, OSReadBigInt32(blob, CD_FLAGS) | CS_ADHOC);
            if (version >= CD_SUPPORTS_TEAM) {
                OSWriteBigInt32(copy, CD_TEAM_OFFSET, 0);
            }
            if (version >= CD_SUPPORTS_EXEC_SEGMENT && blob_size >= CD_EXEC_SEGMENT_FLAGS + 8) {
                uint64_t flags = OSReadBigInt64(blob, CD_EXEC_SEGMENT_FLAGS);
                OSWriteBigInt64(copy, CD_EXEC_SEGMENT_FLAGS, flags & ~(uint64_t)CS_EXECSEG_MAIN_BINARY);
            }
        }
        cursor += blob_size;
    }
    write_slot(output, kept, DARWIN_CSSLOT_CMS, cursor);
    OSWriteBigInt32(output, cursor, DARWIN_CSMAGIC_BLOBWRAPPER);
    OSWriteBigInt32(output, cursor + 4, BLOB_HEADER);
    *size = cursor + BLOB_HEADER;
    OSWriteBigInt32(output, 0, DARWIN_CSMAGIC_EMBEDDED_SIGNATURE);
    OSWriteBigInt32(output, 4, (uint32_t)*size);
    OSWriteBigInt32(output, 8, kept + 1);
    return output;
}

bool darwin_signature_register(const darwin_image *image, int fd) {
    if (image->signature == nullptr) {
        return false;
    }
    fsignatures_t request = {.fs_file_start = image->slice - image->file};
    uint8_t *signature = adhoc_signature(image, &request.fs_blob_size);
    if (signature != nullptr) {
        request.fs_blob_start = signature;
        bool registered = fcntl(fd, F_ADDSIGS, &request) == 0;
        free(signature);
        if (registered) {
            return true;
        }
    }
    request.fs_blob_start = (void *)(uintptr_t)image->signature->dataoff;
    request.fs_blob_size = image->signature->datasize;
    return image->signature->datasize != 0 && fcntl(fd, F_ADDFILESIGS_RETURN, &request) == 0;
}
