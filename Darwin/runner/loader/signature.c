#include "runner/loader/signature.h"

#include "runner/filesystem/vfd.h"
#include "shared/allocation.h"
#include "shared/plist.h"

#include <CommonCrypto/CommonDigest.h>
#include <libkern/OSByteOrder.h>
#include <string.h>
#include <unistd.h>

enum : uint32_t {
    CS_ADHOC = 0x2,
    CS_RUNTIME = 0x10000,
    // Offsets into a CodeDirectory, and the versions that introduced its later fields.
    CD_VERSION = 8,
    CD_FLAGS = 12,
    CD_IDENTIFIER_OFFSET = 20,
    CD_PLATFORM = 38,
    CD_TEAM_OFFSET = 48,
    CD_SUPPORTS_TEAM = 0x20200,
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

bool darwin_signature_cdhash(const darwin_image *image, uint8_t *hash) {
    // XNU prefers SHA-256 (hashType 2) over SHA-1 (hashType 1) for CS_OPS_CDHASH.
    enum : uint32_t { CD_HASH_TYPE = 37, CD_SHA256 = 2, ALTERNATE_DIRECTORIES = 0x1000 };

    if (image != nullptr && image->has_cdhash) {
        memcpy(hash, image->cdhash, sizeof(image->cdhash));
        return true;
    }
    static const uint32_t slots[] = {DARWIN_CSSLOT_CODEDIRECTORY, ALTERNATE_DIRECTORIES, ALTERNATE_DIRECTORIES + 1,
                                     ALTERNATE_DIRECTORIES + 2};
    for (size_t i = 0; i < sizeof(slots) / sizeof(*slots); ++i) {
        size_t size;
        const uint8_t *directory = darwin_signature_blob(image, slots[i], DARWIN_CSMAGIC_CODEDIRECTORY, &size);
        if (directory != nullptr && size > CD_HASH_TYPE && directory[CD_HASH_TYPE] == CD_SHA256) {
            uint8_t digest[CC_SHA256_DIGEST_LENGTH];
            CC_SHA256(directory, (CC_LONG)size, digest);
            memcpy(hash, digest, 20);
            return true;
        }
    }
    return false;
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

bool darwin_signature_platform(const darwin_image *image) {
    size_t size;
    const uint8_t *directory =
        darwin_signature_blob(image, DARWIN_CSSLOT_CODEDIRECTORY, DARWIN_CSMAGIC_CODEDIRECTORY, &size);
    return image->platform || (directory != nullptr && size > CD_PLATFORM && directory[CD_PLATFORM] != 0 &&
                               (OSReadBigInt32(directory, CD_FLAGS) & CS_ADHOC) == 0);
}

static char *copy_string(const char *string) {
    return string != nullptr ? runtime_strdup(string) : nullptr;
}

static uint8_t *copy_blob(const darwin_image *image, uint32_t slot, uint32_t magic, size_t *size_out) {
    size_t size = 0;
    const uint8_t *blob = darwin_signature_blob(image, slot, magic, &size);
    if (blob == nullptr || size == 0) {
        return nullptr;
    }
    uint8_t *copy = runtime_malloc(size);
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
    image->platform = darwin_signature_platform(image);
    if (!image->has_cdhash) {
        image->has_cdhash = darwin_signature_cdhash(image, image->cdhash);
    }
}

static bool read_exactly(int fd, void *buffer, size_t size, off_t offset) {
    ssize_t n = darwin_fd_pread(fd, buffer, size, offset);
    return n == (ssize_t)size;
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
    void *plist = runtime_malloc(size);
    xpc_object_t values = plist && read_exactly(fd, plist, size, offset + (off_t)sizeof(header))
                              ? xpc_create_from_plist(plist, size)
                              : nullptr;
    runtime_free(plist);
    if (values && xpc_get_type(values) != XPC_TYPE_DICTIONARY) {
        xpc_release(values);
        return nullptr;
    }
    return values;
}

void darwin_signature_read_jit(int fd, off_t offset, size_t size, darwin_jit_traits *jit) {
    uint8_t slots[SUPERBLOB_HEADER + READ_SLOTS * SLOT_SIZE];
    size_t want = size < sizeof(slots) ? size : sizeof(slots);
    ssize_t length = darwin_fd_pread(fd, slots, want, offset);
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
                permitted = jit->expects_jit ||
                            xpc_dictionary_get_bool(values, "com.apple.security.cs.allow-unsigned-executable-memory") ||
                            xpc_dictionary_get_bool(values, "com.apple.security.cs.disable-executable-page-protection");
                xpc_release(values);
            }
        }
    }
    jit->denies_jit = hardened && !permitted;
}
