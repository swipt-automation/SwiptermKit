#pragma once

#include "signer/signer.h"

int darwin_write_exactly(int fd, const void *bytes, size_t size, off_t offset);
int darwin_source_stat(const darwin_code_source *source, struct stat *status);
// Returns ENOEXEC when the file ends before.
int darwin_source_read(const darwin_code_source *source, void *bytes, size_t size, off_t offset);
int darwin_hash_slice(const darwin_code_source *source, off_t offset, size_t size,
                      uint8_t digest[CC_SHA256_DIGEST_LENGTH], uint8_t **page_hashes_out, size_t *page_count_out,
                      uint8_t **buffer_out, size_t buffer_limit);
int darwin_macho_write_sample(int fd);
// Turns a file with a single Mach-O into a bundle signed by `signer`, or ad-hoc signed when `signer` is NULL.
int darwin_macho_sign(int fd, const darwin_signer *signer, const char *identifier, const uint8_t *page_hashes,
                      size_t page_hash_count, char **error_message);
// Registers the signature of a file with the kernel and, when not ad-hoc, checks that this process may map its code.
int darwin_macho_register(int fd, bool adhoc, char **error_message);
