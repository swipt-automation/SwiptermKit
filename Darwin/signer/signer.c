#include "signer/signer.h"

#include "shared/log.h"
#include "signer/certificate.h"

#include <Security/Security.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
    CHAIN_MAX = 8,
    CDHASH_SIZE = 20,
};

struct darwin_signer {
    SecKeyRef key;
    char *team;
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    // Holds the encodings that `chain` points to, unless they are built in.
    CFMutableArrayRef imported;
    darwin_certificate chain[CHAIN_MAX];
    size_t chain_count;
};

// MARK: - Import

static bool import_certificate(darwin_signer *signer, SecCertificateRef certificate, darwin_certificate *out) {
    CFDataRef data = SecCertificateCopyData(certificate);
    CFArrayAppendValue(signer->imported, data);
    CFRelease(data);
    return darwin_certificate_parse((der_slice){CFDataGetBytePtr(data), (size_t)CFDataGetLength(data)}, out);
}

static bool find_issuer(darwin_signer *signer, CFArrayRef certificates, der_slice subject, darwin_certificate *out) {
    if (darwin_certificate_find_apple(subject, out)) {
        return true;
    }
    for (CFIndex i = 0; certificates != nullptr && i < CFArrayGetCount(certificates); ++i) {
        if (import_certificate(signer, (SecCertificateRef)CFArrayGetValueAtIndex(certificates, i), out) &&
            der_equal(out->subject, subject)) {
            return true;
        }
    }
    return false;
}

static int build_chain(darwin_signer *signer, CFArrayRef certificates, char **error_message) {
    for (;;) {
        const darwin_certificate *last = &signer->chain[signer->chain_count - 1];
        if (der_equal(last->issuer, last->subject)) {
            return 0;
        }
        if (signer->chain_count == CHAIN_MAX ||
            !find_issuer(signer, certificates, last->issuer, &signer->chain[signer->chain_count])) {
            darwin_set_error(error_message, "the issuer of the certificate is unknown");
            return EINVAL;
        }
        ++signer->chain_count;
    }
}

static int import_identity(darwin_signer *signer, CFDictionaryRef item, const char *team_id, char **error_message) {
    SecIdentityRef identity = (SecIdentityRef)CFDictionaryGetValue(item, kSecImportItemIdentity);
    SecCertificateRef leaf = nullptr;
    if (identity == nullptr || SecIdentityCopyCertificate(identity, &leaf) != errSecSuccess) {
        darwin_set_error(error_message, "the file contains no certificate with a private key");
        return EINVAL;
    }
    bool parsed = import_certificate(signer, leaf, &signer->chain[0]);
    CFRelease(leaf);
    signer->chain_count = 1;
    signer->team = parsed ? darwin_certificate_team(&signer->chain[0]) : nullptr;
    if (signer->team == nullptr) {
        darwin_set_error(error_message, "the certificate has no team ID");
        return EINVAL;
    }
    if (strcmp(signer->team, team_id) != 0) {
        darwin_set_error(error_message, "the certificate belongs to team %s instead of %s", signer->team, team_id);
        return EPERM;
    }
    if (SecIdentityCopyPrivateKey(identity, &signer->key) != errSecSuccess ||
        !SecKeyIsAlgorithmSupported(signer->key, kSecKeyOperationTypeSign,
                                    kSecKeyAlgorithmRSASignatureMessagePKCS1v15SHA256)) {
        darwin_set_error(error_message, "the certificate has no usable RSA private key");
        return EINVAL;
    }
    CC_SHA256(signer->chain[0].encoding.bytes, (CC_LONG)signer->chain[0].encoding.size, signer->digest);
    return build_chain(signer, (CFArrayRef)CFDictionaryGetValue(item, kSecImportItemCertChain), error_message);
}

static OSStatus import_items(const void *pkcs12, size_t size, const char *password, CFArrayRef *items) {
    CFMutableDictionaryRef options =
        CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFStringRef passphrase = CFStringCreateWithCString(nullptr, password, kCFStringEncodingUTF8);
    CFDictionarySetValue(options, kSecImportExportPassphrase, passphrase);
    if (__builtin_available(macOS 15.0, iOS 18.0, *)) {
        CFDictionarySetValue(options, kSecImportToMemoryOnly, kCFBooleanTrue);
    }
    CFDataRef data = CFDataCreate(nullptr, pkcs12, (CFIndex)size);
    OSStatus status = SecPKCS12Import(data, options, items);
    CFRelease(data);
    CFRelease(passphrase);
    CFRelease(options);
    return status;
}

int darwin_signer_import(const void *pkcs12, size_t size, const char *password, const char *team_id,
                         darwin_signer **signer_out, char **error_message) {
    CFArrayRef items = nullptr;
    OSStatus status = import_items(pkcs12, size, password, &items);
    if (status != errSecSuccess) {
        bool denied = status == errSecAuthFailed || status == errSecPkcs12VerifyFailure;
        darwin_set_error(error_message, denied ? "the password is incorrect" : "cannot read the certificate file: %d",
                         (int)status);
        return denied ? EAUTH : EINVAL;
    }
    int error = EINVAL;
    if (CFArrayGetCount(items) == 0) {
        darwin_set_error(error_message, "the file contains no certificate with a private key");
    }
    for (CFIndex i = 0; error != 0 && i < CFArrayGetCount(items); ++i) {
        darwin_signer *signer = calloc(1, sizeof(*signer));
        signer->imported = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
        error = import_identity(signer, CFArrayGetValueAtIndex(items, i), team_id, error_message);
        if (error == 0) {
            *signer_out = signer;
        } else {
            darwin_signer_free(signer);
        }
    }
    CFRelease(items);
    return error;
}

void darwin_signer_free(darwin_signer *signer) {
    if (signer == nullptr) {
        return;
    }
    if (signer->key != nullptr) {
        CFRelease(signer->key);
    }
    CFRelease(signer->imported);
    free(signer->team);
    free(signer);
}

const char *darwin_signer_team(const darwin_signer *signer) {
    return signer->team;
}

const uint8_t *darwin_signer_certificate_digest(const darwin_signer *signer) {
    return signer->digest;
}

// MARK: - CMS

static const uint8_t oid_data[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 7, 1};
static const uint8_t oid_signed_data[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 7, 2};
static const uint8_t oid_content_type[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 9, 3};
static const uint8_t oid_message_digest[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 9, 4};
static const uint8_t oid_signing_time[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 9, 5};
static const uint8_t oid_cdhashes_plist[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x63, 0x64, 9, 1};
static const uint8_t oid_cdhashes[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x63, 0x64, 9, 2};
static const uint8_t oid_sha256[] = {0x60, 0x86, 0x48, 1, 0x65, 3, 4, 2, 1};
static const uint8_t oid_sha256_rsa[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 1, 11};
static const uint8_t version_1 = 1;

size_t darwin_signer_maximum_cms_size(const darwin_signer *signer) {
    // Everything but the certificates, the issuer and the signature has a fixed size below this.
    size_t size = 2048 + signer->chain[0].issuer.size + SecKeyGetBlockSize(signer->key);
    for (size_t i = 0; i < signer->chain_count; ++i) {
        size += signer->chain[i].encoding.size;
    }
    return size;
}

static void add_algorithm(der_buffer *output, const uint8_t *oid, size_t size) {
    size_t algorithm = der_begin(output, DER_SEQUENCE);
    der_add(output, DER_OID, oid, size);
    der_add(output, DER_NULL, nullptr, 0);
    der_end(output, algorithm);
}

static void add_attribute(der_buffer *output, const uint8_t oid[9], uint8_t tag, const void *value, size_t size) {
    size_t attribute = der_begin(output, DER_SEQUENCE);
    der_add(output, DER_OID, oid, 9);
    size_t values = der_begin(output, DER_SET);
    der_add(output, tag, value, size);
    der_end(output, values);
    der_end(output, attribute);
}

static CFDataRef create_cdhashes_plist(const uint8_t digest[CC_SHA256_DIGEST_LENGTH]) {
    CFDataRef hash = CFDataCreate(nullptr, digest, CDHASH_SIZE);
    CFArrayRef hashes = CFArrayCreate(nullptr, (const void **)&hash, 1, &kCFTypeArrayCallBacks);
    CFStringRef key = CFSTR("cdhashes");
    CFDictionaryRef dictionary = CFDictionaryCreate(nullptr, (const void **)&key, (const void **)&hashes, 1,
                                                    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDataRef plist = CFPropertyListCreateData(nullptr, dictionary, kCFPropertyListXMLFormat_v1_0, 0, nullptr);
    CFRelease(dictionary);
    CFRelease(hashes);
    CFRelease(hash);
    return plist;
}

static void add_signed_attributes(der_buffer *output, const uint8_t digest[CC_SHA256_DIGEST_LENGTH]) {
    size_t attributes = der_begin(output, DER_SET);
    add_attribute(output, oid_content_type, DER_OID, oid_data, sizeof(oid_data));
    time_t now = time(nullptr);
    struct tm utc;
    char signing_time[16];
    size_t length = strftime(signing_time, sizeof(signing_time), "%y%m%d%H%M%SZ", gmtime_r(&now, &utc));
    add_attribute(output, oid_signing_time, DER_UTC_TIME, signing_time, length);
    add_attribute(output, oid_message_digest, DER_OCTET_STRING, digest, CC_SHA256_DIGEST_LENGTH);
    CFDataRef plist = create_cdhashes_plist(digest);
    add_attribute(output, oid_cdhashes_plist, DER_OCTET_STRING, CFDataGetBytePtr(plist),
                  (size_t)CFDataGetLength(plist));
    CFRelease(plist);
    der_buffer hash = {};
    der_add(&hash, DER_OID, oid_sha256, sizeof(oid_sha256));
    der_add(&hash, DER_OCTET_STRING, digest, CC_SHA256_DIGEST_LENGTH);
    add_attribute(output, oid_cdhashes, DER_SEQUENCE, hash.bytes, hash.size);
    free(hash.bytes);
    der_end_set(output, attributes);
}

static CFDataRef create_signature(const darwin_signer *signer, const der_buffer *attributes, char **error_message) {
    CFDataRef message = CFDataCreate(nullptr, attributes->bytes, (CFIndex)attributes->size);
    CFErrorRef failure = nullptr;
    CFDataRef signature =
        SecKeyCreateSignature(signer->key, kSecKeyAlgorithmRSASignatureMessagePKCS1v15SHA256, message, &failure);
    CFRelease(message);
    if (signature == nullptr) {
        darwin_set_error(error_message, "cannot sign with the private key: %ld", (long)CFErrorGetCode(failure));
        CFRelease(failure);
    }
    return signature;
}

int darwin_signer_sign(const darwin_signer *signer, const void *directory, size_t size, der_buffer *cms,
                       char **error_message) {
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(directory, (CC_LONG)size, digest);
    der_buffer attributes = {};
    add_signed_attributes(&attributes, digest);
    CFDataRef signature = create_signature(signer, &attributes, error_message);
    if (signature == nullptr) {
        free(attributes.bytes);
        return EIO;
    }

    size_t content_info = der_begin(cms, DER_SEQUENCE);
    der_add(cms, DER_OID, oid_signed_data, sizeof(oid_signed_data));
    size_t content = der_begin(cms, DER_CONTEXT_0);
    size_t signed_data = der_begin(cms, DER_SEQUENCE);
    der_add(cms, DER_INTEGER, &version_1, 1);
    size_t algorithms = der_begin(cms, DER_SET);
    add_algorithm(cms, oid_sha256, sizeof(oid_sha256));
    der_end(cms, algorithms);
    size_t encapsulated = der_begin(cms, DER_SEQUENCE);
    der_add(cms, DER_OID, oid_data, sizeof(oid_data));
    der_end(cms, encapsulated);
    size_t certificates = der_begin(cms, DER_CONTEXT_0);
    for (size_t i = 0; i < signer->chain_count; ++i) {
        der_append(cms, signer->chain[i].encoding.bytes, signer->chain[i].encoding.size);
    }
    der_end_set(cms, certificates);

    size_t signer_infos = der_begin(cms, DER_SET);
    size_t signer_info = der_begin(cms, DER_SEQUENCE);
    der_add(cms, DER_INTEGER, &version_1, 1);
    size_t identifier = der_begin(cms, DER_SEQUENCE);
    der_append(cms, signer->chain[0].issuer.bytes, signer->chain[0].issuer.size);
    der_append(cms, signer->chain[0].serial.bytes, signer->chain[0].serial.size);
    der_end(cms, identifier);
    add_algorithm(cms, oid_sha256, sizeof(oid_sha256));
    // The signature covers the attributes as a SET, which the message carries as [0] IMPLICIT.
    attributes.bytes[0] = DER_CONTEXT_0;
    der_append(cms, attributes.bytes, attributes.size);
    add_algorithm(cms, oid_sha256_rsa, sizeof(oid_sha256_rsa));
    der_add(cms, DER_OCTET_STRING, CFDataGetBytePtr(signature), (size_t)CFDataGetLength(signature));
    der_end(cms, signer_info);
    der_end(cms, signer_infos);

    der_end(cms, signed_data);
    der_end(cms, content);
    der_end(cms, content_info);
    CFRelease(signature);
    free(attributes.bytes);
    return 0;
}
