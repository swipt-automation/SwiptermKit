#include <archive.h>
#include <archive_entry.h>
#include <compression.h>
#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <Security/Security.h>
#include <xar.h>

extern CFArrayRef SecTrustGetAppleAnchors(void);
extern SecPolicyRef SecPolicyCreateAppleSWUpdateSigning(void);

static bool verifySignature(xar_t archive) {
    xar_signature_t sig = xar_signature_first(archive);
    if (!sig || !xar_signature_type(sig) || strcmp(xar_signature_type(sig), "RSA") != 0)
        return false;
    CFMutableArrayRef certificates = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    for (int i = 0; i < xar_signature_get_x509certificate_count(sig); ++i) {
        const uint8_t *bytes;
        uint32_t length;
        if (xar_signature_get_x509certificate_data(sig, i, &bytes, &length) != 0)
            return false;
        CFDataRef data = CFDataCreate(NULL, bytes, length);
        SecCertificateRef cert = SecCertificateCreateWithData(NULL, data);
        CFRelease(data);
        if (!cert) return false;
        CFArrayAppendValue(certificates, cert);
        CFRelease(cert);
    }
    SecPolicyRef policy = SecPolicyCreateAppleSWUpdateSigning();
    SecTrustRef trust = NULL;
    if (!policy || SecTrustCreateWithCertificates(certificates, policy, &trust) ||
        SecTrustSetAnchorCertificates(trust, SecTrustGetAppleAnchors()) ||
        !SecTrustEvaluateWithError(trust, NULL))
        return false;
    SecKeyRef key = SecTrustCopyKey(trust);
    CFRelease(certificates);
    CFRelease(policy);
    CFRelease(trust);
    size_t digestSize;
    void *digest = xar_get_toc_checksum(archive, &digestSize);
    uint8_t *signature = NULL;
    uint32_t signatureSize = 0;
    if (!key || !digest || xar_signature_copy_signed_data(sig, NULL, NULL, &signature, &signatureSize, NULL))
        return false;
    SecKeyAlgorithm alg;
    switch (xar_get_toc_checksum_type(archive)) {
    case XAR_CKSUM_SHA1: alg = kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA1; break;
    case XAR_CKSUM_SHA256: alg = kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA256; break;
    case XAR_CKSUM_SHA512: alg = kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA512; break;
    default: return false;
    }
    CFDataRef hash = CFDataCreateWithBytesNoCopy(NULL, digest, digestSize, kCFAllocatorMalloc);
    CFDataRef signedHash = CFDataCreateWithBytesNoCopy(NULL, signature, signatureSize, kCFAllocatorMalloc);
    bool verified = SecKeyVerifySignature(key, alg, hash, signedHash, NULL);
    CFRelease(hash);
    CFRelease(signedHash);
    CFRelease(key);
    return verified;
}

struct Payload {
    xar_stream stream;
    uint64_t length;
    size_t block;
    uint8_t *packed;
    uint8_t *decoded;
};

static void readBytes(struct Payload *payload, void *bytes, size_t size) {
    xar_stream *stream = &payload->stream;
    stream->next_out = bytes;
    stream->avail_out = (unsigned int)size;
    while (stream->avail_out)
        if (xar_extract_tostream(stream) != XAR_STREAM_OK) errx(1, "Cannot read archive payload");
}

static uint64_t readSize(struct Payload *payload) {
    uint64_t value;
    readBytes(payload, &value, sizeof(value));
    return __builtin_bswap64(value);
}

static la_ssize_t readBlock(struct archive *, void *context, const void **bytes) {
    struct Payload *payload = context;
    if (payload->stream.total_out == payload->length) return 0;
    uint64_t size = readSize(payload);
    uint64_t stored = readSize(payload);
    if (!stored || stored > size || size > payload->block) errx(1, "Invalid PBZX block size");
    readBytes(payload, payload->packed, stored);
    if (stored == size) {
        *bytes = payload->packed;
    } else {
        size_t length = compression_decode_buffer(payload->decoded, size + 1, payload->packed, stored,
                                                   NULL, COMPRESSION_LZMA);
        if (length != size) errx(1, "Cannot decompress PBZX block");
        *bytes = payload->decoded;
    }
    return (la_ssize_t)size;
}

static void expand(xar_t archive, xar_file_t content) {
    const char *checksum, *size;
    if (xar_prop_get(content, "data/archived-checksum", &checksum) || !checksum ||
        xar_prop_get(content, "data/size", &size) || !size || xar_verify(archive, content))
        errx(1, "File verification failed");
    struct Payload payload = {.length = strtoull(size, NULL, 10)};
    if (xar_extract_tostream_init(archive, content, &payload.stream) != XAR_STREAM_OK)
        errx(1, "Cannot open archive payload");
    char magic[4];
    readBytes(&payload, magic, sizeof(magic));
    if (memcmp(magic, "pbzx", 4)) errx(1, "Unsupported payload format");
    payload.block = readSize(&payload);
    if (!payload.block || payload.block > (16 << 20)) errx(1, "Invalid PBZX block size");
    payload.packed = malloc(payload.block);
    payload.decoded = malloc(payload.block + 1);
    if (!payload.packed || !payload.decoded) err(1, "malloc");

    struct archive *reader = archive_read_new();
    archive_read_support_format_cpio(reader);
    if (archive_read_open(reader, &payload, NULL, readBlock, NULL) != ARCHIVE_OK)
        errx(1, "%s", archive_error_string(reader));
    int flags = ARCHIVE_EXTRACT_TIME | ARCHIVE_EXTRACT_SECURE_SYMLINKS |
                ARCHIVE_EXTRACT_SECURE_NODOTDOT | ARCHIVE_EXTRACT_SECURE_NOABSOLUTEPATHS;
    struct archive_entry *entry;
    int status;
    while ((status = archive_read_next_header(reader, &entry)) == ARCHIVE_OK) {
        // XIP repeats the data for each hard link, including links to read-only files.
        if (archive_entry_hardlink(entry)) archive_entry_set_size(entry, 0);
        if (archive_read_extract(reader, entry, flags) != ARCHIVE_OK)
            errx(1, "%s: %s", archive_entry_pathname(entry), archive_error_string(reader));
    }
    if (status != ARCHIVE_EOF) errx(1, "%s", archive_error_string(reader));
    if (archive_read_free(reader) != ARCHIVE_OK || xar_extract_tostream_end(&payload.stream) != XAR_STREAM_OK)
        errx(1, "Archive extraction failed");
    free(payload.packed);
    free(payload.decoded);
}

int main(int argc, char **argv) {
    if (argc != 3 || strcmp(argv[1], "--expand")) errx(1, "Usage: xip --expand <input-file>");
    xar_t archive = xar_open(argv[2], READ);
    if (!archive) errx(1, "Cannot open %s", argv[2]);
    if (!verifySignature(archive)) errx(1, "Archive signature is not trusted");
    xar_iter_t iter = xar_iter_new();
    xar_file_t file;
    for (file = xar_file_first(archive, iter); file; file = xar_file_next(iter)) {
        char *path = xar_get_path(file);
        bool found = path && !strcmp(path, "Content");
        free(path);
        if (found) break;
    }
    xar_iter_free(iter);
    if (!file) errx(1, "Missing archive payload");
    expand(archive, file);
    xar_close(archive);
    return 0;
}
