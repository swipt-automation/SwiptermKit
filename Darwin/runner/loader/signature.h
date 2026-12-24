#pragma once

#include "runner/loader/image.h"
#include "shared/code_signature.h"

const uint8_t *darwin_signature_blob(const darwin_image *image, uint32_t slot, uint32_t magic, size_t *size);
void darwin_signature_detach(darwin_image *image);
bool darwin_signature_register(const darwin_image *image, int fd);
