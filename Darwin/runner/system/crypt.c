#include "runner/shim.h"
#include "runner/state.h"
#include "shared/directory.h"

#include <CommonCrypto/CommonCryptoError.h>
#include <CommonCrypto/CommonKeyDerivation.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum : size_t { CRYPT_RESULT_SIZE = 512 };

static bool hex_decode(const char *text, size_t length, uint8_t *out) {
    for (size_t index = 0; index < length; ++index) {
        unsigned value;
        if (sscanf(text + 2 * index, "%2x", &value) != 1) {
            return false;
        }
        out[index] = (uint8_t)value;
    }
    return true;
}

static bool pbkdf2_crypt(const char *key, const char *setting, char *out, size_t size) {
    char *end;
    unsigned long rounds = strtoul(setting + sizeof(PBKDF2_PREFIX) - 1, &end, 10);
    const char *salt_text = end + 1;
    const char *dollar = *end == '$' ? strchr(salt_text, '$') : nullptr;
    if (rounds == 0 || rounds > UINT32_MAX || dollar == nullptr || (size_t)(dollar - salt_text) % 2 != 0 ||
        (size_t)(dollar - salt_text) / 2 > PBKDF2_SALT_SIZE * 4) {
        return false;
    }
    size_t salt_size = (size_t)(dollar - salt_text) / 2;
    uint8_t salt[PBKDF2_SALT_SIZE * 4];
    uint8_t entropy[PBKDF2_ENTROPY_SIZE];
    if (!hex_decode(salt_text, salt_size, salt) ||
        CCKeyDerivationPBKDF(kCCPBKDF2, key, strlen(key), salt, salt_size, kCCPRFHmacAlgSHA512, (unsigned)rounds,
                             entropy, sizeof(entropy)) != kCCSuccess) {
        return false;
    }
    size_t prefix = (size_t)(dollar - setting) + 1;
    if (prefix + 2 * sizeof(entropy) + 1 > size) {
        return false;
    }
    memcpy(out, setting, prefix);
    darwin_hex_append(out + prefix, entropy, sizeof(entropy));
    return true;
}

static char *shim_crypt(const char *key, const char *setting) {
    DARWIN_THREAD_BUFFER(crypt_result, CRYPT_RESULT_SIZE, crypt_result);
    if (strncmp(setting, PBKDF2_PREFIX, sizeof(PBKDF2_PREFIX) - 1) == 0) {
        if (!pbkdf2_crypt(key, setting, crypt_result, CRYPT_RESULT_SIZE)) {
            errno = EINVAL;
            return nullptr;
        }
        return crypt_result;
    }
    const char *result = crypt(key, setting);
    if (result == nullptr) {
        return nullptr;
    }
    strlcpy(crypt_result, result, CRYPT_RESULT_SIZE);
    return crypt_result;
}
DARWIN_SHIM(crypt)
