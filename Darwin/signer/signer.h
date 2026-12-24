#pragma once

#include "include/darwin_signer.h"
#include "signer/der.h"

#include <CommonCrypto/CommonDigest.h>

const char *darwin_signer_team(const darwin_signer *signer);
const uint8_t *darwin_signer_certificate_digest(const darwin_signer *signer);
size_t darwin_signer_maximum_cms_size(const darwin_signer *signer);
// Appends a detached CMS signature of a code directory.
int darwin_signer_sign(const darwin_signer *signer, const void *directory, size_t size, der_buffer *cms,
                       char **error_message);
