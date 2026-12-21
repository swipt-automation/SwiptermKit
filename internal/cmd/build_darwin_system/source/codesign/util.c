#include "codesign.h"

#include <CommonCrypto/CommonDigest.h>
#include <Security/Security.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void buffer_append(buffer *buffer, const void *data, size_t size) {
    if (buffer->size + size > buffer->capacity) {
        size_t capacity = buffer->capacity == 0 ? 256 : buffer->capacity;
        while (capacity < buffer->size + size) {
            capacity *= 2;
        }
        buffer->data = realloc(buffer->data, capacity);
        buffer->capacity = capacity;
    }
    if (size > 0) {
        if (data == nullptr) {
            memset(buffer->data + buffer->size, 0, size);
        } else {
            memcpy(buffer->data + buffer->size, data, size);
        }
    }
    buffer->size += size;
}

void buffer_u8(buffer *buffer, uint8_t value) {
    buffer_append(buffer, &value, 1);
}

void buffer_u32(buffer *buffer, uint32_t value) {
    uint8_t bytes[4];
    write_be32(bytes, value);
    buffer_append(buffer, bytes, sizeof(bytes));
}

void buffer_u64(buffer *buffer, uint64_t value) {
    buffer_u32(buffer, (uint32_t)(value >> 32));
    buffer_u32(buffer, (uint32_t)value);
}

void buffer_zero(buffer *buffer, size_t size) {
    buffer_append(buffer, nullptr, size);
}

void buffer_free(buffer *buffer) {
    free(buffer->data);
    *buffer = (struct buffer){};
}

uint32_t read_be32(const uint8_t *data) {
    return (uint32_t)data[0] << 24 | (uint32_t)data[1] << 16 | (uint32_t)data[2] << 8 | data[3];
}

uint64_t read_be64(const uint8_t *data) {
    return (uint64_t)read_be32(data) << 32 | read_be32(data + 4);
}

void write_be32(uint8_t *data, uint32_t value) {
    data[0] = (uint8_t)(value >> 24);
    data[1] = (uint8_t)(value >> 16);
    data[2] = (uint8_t)(value >> 8);
    data[3] = (uint8_t)value;
}

size_t digest_size(uint32_t type) {
    switch (type) {
    case CS_HASHTYPE_SHA1:
        return CC_SHA1_DIGEST_LENGTH;
    case CS_HASHTYPE_SHA256:
        return CC_SHA256_DIGEST_LENGTH;
    case CS_HASHTYPE_SHA256_TRUNCATED:
        return 20;
    case CS_HASHTYPE_SHA384:
        return CC_SHA384_DIGEST_LENGTH;
    default:
        return 0;
    }
}

const char *digest_name(uint32_t type) {
    switch (type) {
    case CS_HASHTYPE_SHA1:
        return "sha1";
    case CS_HASHTYPE_SHA256:
        return "sha256";
    case CS_HASHTYPE_SHA256_TRUNCATED:
        return "sha256-truncated";
    case CS_HASHTYPE_SHA384:
        return "sha384";
    default:
        return "unknown";
    }
}

int digest_rank(uint32_t type) {
    switch (type) {
    case CS_HASHTYPE_SHA1:
        return 1;
    case CS_HASHTYPE_SHA256_TRUNCATED:
        return 2;
    case CS_HASHTYPE_SHA256:
        return 3;
    case CS_HASHTYPE_SHA384:
        return 4;
    default:
        return 0;
    }
}

void digest(uint32_t type, const void *data, size_t size, uint8_t *out) {
    uint8_t full[CC_SHA384_DIGEST_LENGTH];
    switch (type) {
    case CS_HASHTYPE_SHA1:
        CC_SHA1(data, (CC_LONG)size, out);
        break;
    case CS_HASHTYPE_SHA256:
        CC_SHA256(data, (CC_LONG)size, out);
        break;
    case CS_HASHTYPE_SHA256_TRUNCATED:
        CC_SHA256(data, (CC_LONG)size, full);
        memcpy(out, full, 20);
        break;
    case CS_HASHTYPE_SHA384:
        CC_SHA384(data, (CC_LONG)size, out);
        break;
    default:
        break;
    }
}

char *hex_string(const uint8_t *data, size_t size) {
    char *text = malloc(size * 2 + 1);
    for (size_t index = 0; index < size; ++index) {
        snprintf(text + index * 2, 3, "%02x", data[index]);
    }
    text[size * 2] = '\0';
    return text;
}

int fail(failure *failure, int status) {
    failure->status = status;
    return status;
}

int fail_detail(failure *failure, int status, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    free(failure->detail);
    vasprintf(&failure->detail, format, arguments);
    va_end(arguments);
    failure->status = status;
    return status;
}

void failure_clear(failure *failure) {
    free(failure->detail);
    free(failure->architecture);
    *failure = (struct failure){};
}

const char *status_message(int status) {
    switch (status) {
    case errSecCSUnimplemented:
        return "unimplemented code signing feature";
    case errSecCSInvalidFlags:
        return "invalid or inappropriate API flag(s) specified";
    case errSecCSStaticCodeNotFound:
        return "cannot find code object on disk";
    case errSecCSUnsigned:
        return "code object is not signed at all";
    case errSecCSSignatureFailed:
        return "invalid signature (code or signature have been modified)";
    case errSecCSSignatureNotVerifiable:
        return "the code cannot be read by the verifier (file system permissions etc.)";
    case errSecCSSignatureUnsupported:
        return "unsupported type or version of signature";
    case errSecCSBadDictionaryFormat:
        return "a required plist file or resource is malformed";
    case errSecCSReqInvalid:
        return "invalid or corrupted code requirement(s)";
    case errSecCSReqUnsupported:
        return "unsupported type or version of code requirement(s)";
    case errSecCSReqFailed:
        return "code failed to satisfy specified code requirement(s)";
    case errSecCSBadObjectFormat:
        return "object file format unrecognized, invalid, or unsuitable";
    case errSecCSInternalError:
        return "internal error in Code Signing subsystem";
    case errSecCSSignatureInvalid:
        return "invalid or unsupported format for signature";
    case errSecCSNotSupported:
        return "operation inapplicable or not supported for this type of code";
    case errSecCSCMSTooLarge:
        return "signature too large to embed (size limitation of on-disk representation)";
    case errSecCSTooBig:
        return "code is too big for current signing format";
    case errSecCSUnsupportedDigestAlgorithm:
        return "a requested signature digest algorithm is not supported";
    case errSecCSInvalidEntitlements:
        return "invalid entitlement plist";
    case errSecCSInfoPlistFailed:
        return "invalid Info.plist (plist or signature have been modified)";
    case errSecCSResourceDirectoryFailed:
        return "invalid resource directory (directory or signature have been modified)";
    case errSecCSResourcesNotSealed:
        return "resources are present but not sealed by signature";
    case errSecCSResourcesNotFound:
        return "code has no resources but signature indicates they must be present";
    case errSecCSResourcesInvalid:
        return "the sealed resource directory is invalid";
    case errSecCSBadResource:
        return "a sealed resource is missing or invalid";
    case errSecCSBadMainExecutable:
        return "main executable failed strict validation";
    case errSecCSInvalidAssociatedFileData:
        return "resource fork, Finder information, or similar detritus not allowed";
    case CSSMERR_TP_NOT_TRUSTED:
        return "CSSMERR_TP_NOT_TRUSTED";
    default:
        if (status > 0) {
            return strerror(status);
        }
        static char unknown[32];
        snprintf(unknown, sizeof(unknown), "OSStatus %d", status);
        return unknown;
    }
}
