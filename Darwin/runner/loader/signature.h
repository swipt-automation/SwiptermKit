#pragma once

#include "runner/loader/image.h"

// Embedded signature fields and lengths are big-endian.
enum : uint32_t {
    DARWIN_CSMAGIC_CODEDIRECTORY = 0xfade0c02,
    DARWIN_CSMAGIC_EMBEDDED_SIGNATURE = 0xfade0cc0,
    DARWIN_CSMAGIC_ENTITLEMENTS = 0xfade7171,
    DARWIN_CSMAGIC_DER_ENTITLEMENTS = 0xfade7172,
    DARWIN_CSMAGIC_BLOBWRAPPER = 0xfade0b01,
    DARWIN_CSSLOT_REQUIREMENTS = 2,
    DARWIN_CSSLOT_ENTITLEMENTS = 5,
    DARWIN_CSSLOT_DER_ENTITLEMENTS = 7,
    DARWIN_CSSLOT_CMS = 0x10000,
};

const uint8_t *darwin_signature_blob(const darwin_image *image, uint32_t slot, uint32_t magic, size_t *size);
bool darwin_signature_register(const darwin_image *image, int fd);
