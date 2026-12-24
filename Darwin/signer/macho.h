#pragma once

#include "signer/signer.h"

int darwin_hash_range(int fd, off_t offset, size_t size, uint8_t digest[CC_SHA256_DIGEST_LENGTH]);
int darwin_hash_slice(int fd, off_t offset, size_t size, uint8_t digest[CC_SHA256_DIGEST_LENGTH],
                      uint8_t **page_hashes_out, size_t *page_count_out, uint8_t **buffer_out, size_t buffer_limit);
// Turns a file with a single Mach-O into a bundle signed by `signer`.
int darwin_macho_sign(int fd, const darwin_signer *signer, const char *identifier, const uint8_t *page_hashes,
                      size_t page_hash_count, char **error_message);
// Registers the signature of a file with the kernel and checks that this process may map its code.
int darwin_macho_register(int fd, char **error_message);
