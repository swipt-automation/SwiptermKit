#ifndef DARWIN_SIGNER_H
#define DARWIN_SIGNER_H

#include "LibSwiptermDarwin.h"

#include <Security/SecIdentity.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>

typedef struct darwin_signer darwin_signer;
typedef struct darwin_signed_cache darwin_signed_cache;

// Functions return 0 or an errno value. A caller-freed description replaces `*error_message`, which may be NULL or
// point to NULL.

int darwin_signer_create(SecIdentityRef identity, CFArrayRef certificate_chain, darwin_signer **signer_out,
                         char **error_message);
// Imports the development certificate of `team_id` and its private key from a PKCS #12 file. Returns EAUTH for a wrong
// password and EPERM when no certificate in the file belongs to the team.
int darwin_signer_import(const void *pkcs12, size_t size, const char *password, const char *team_id,
                         darwin_signer **signer_out, char **error_message);
void darwin_signer_free(darwin_signer *signer);

// Keeps signed copies in `directory`, which one cache uses at a time, and removes the least recently used ones once the
// sum of their file sizes exceeds `capacity`. When `signer` is non-NULL it must outlive the cache, and the kernel of
// iOS refuses signatures whose `identifier` no installed provisioning profile of the certificate allows. A NULL
// `signer` writes ad-hoc signatures.
int darwin_signed_cache_create(const char *directory, uint64_t capacity, const darwin_signer *signer,
                               const char *identifier, darwin_signed_cache **cache_out, char **error_message);
void darwin_signed_cache_destroy(darwin_signed_cache *cache);
int darwin_signed_cache_validate(const darwin_signed_cache *cache, char **error_message);
// Opens the signed copy of a Mach-O slice for reading, with its signature registered with the kernel. The slice starts
// at offset 0 of the copy. With a `slice_size` of 0 the loader's choice of slice applies. When `digest_out` is not
// NULL, it receives 32 bytes that identify the content of the source slice. The descriptor remains valid after the copy
// is removed from the cache.
int darwin_signed_cache_open(darwin_signed_cache *cache, const darwin_code_source *source, off_t slice_offset,
                             size_t slice_size, int *fd_out, uint8_t digest_out[32], char **error_message);

#endif
