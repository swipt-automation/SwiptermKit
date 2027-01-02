#pragma once

#include "runner/loader/image.h"
#include "shared/code_signature.h"
#include "shared/jit_traits.h"

const uint8_t *darwin_signature_blob(const darwin_image *image, uint32_t slot, uint32_t magic, size_t *size);
// The identifiers in the signature, or null.
const char *darwin_signature_identifier(const darwin_image *image);
const char *darwin_signature_team_identifier(const darwin_image *image);
bool darwin_signature_platform(const darwin_image *image);
bool darwin_signature_cdhash(const darwin_image *image, uint8_t *hash);
void darwin_signature_detach(darwin_image *image);
// Reads what the signature at `offset` says about JIT.
void darwin_signature_read_jit(int fd, off_t offset, size_t size, darwin_jit_traits *jit);
