#include "codesign.h"

#include <CommonCrypto/CommonDigest.h>
#include <Security/Security.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// Interfaces of the Security framework that its public headers leave out (SecCMS.h, SecCertificatePriv.h).
extern const void *kSecCMSSignDate;
extern const void *kSecCMSHashAgility;
extern const void *kSecCMSHashAgilityV2;
OSStatus SecCMSVerifyCopyDataAndAttributes(CFDataRef message, CFDataRef detached_contents, CFTypeRef policy,
                                           SecTrustRef *trustref, CFDataRef *attached_contents,
                                           CFDictionaryRef *signed_attributes);
CFStringRef SecCertificateCopySubjectAttributeValue(SecCertificateRef certificate, DERItem *oid);
CFDataRef SecCertificateCopyExtensionValue(SecCertificateRef certificate, CFTypeRef oid, bool *critical);
OSStatus SecCertificateIsSelfSigned(SecCertificateRef certificate, Boolean *self_signed);
CFAbsoluteTime SecCertificateNotValidBefore(SecCertificateRef certificate);
CFAbsoluteTime SecCertificateNotValidAfter(SecCertificateRef certificate);
CFArrayRef SecCertificateCopyRFC822Names(SecCertificateRef certificate);
CFArrayRef SecCertificateCopyOrganizationalUnit(SecCertificateRef certificate);

typedef struct {
    const uint8_t *data;
    size_t size;
} bytes_view;

// SECOidTag values of the hash algorithms in the hash agility attribute.
enum {
    SEC_OID_SHA1 = 4,
    SEC_OID_SHA256 = 192,
    SEC_OID_SHA384 = 193,
};

void cms_info_free(cms_info *info) {
    if (info->certificates != nullptr) {
        CFRelease(info->certificates);
    }
    *info = (cms_info){};
}

static CFArrayRef truncated_hashes(const slice_signature *signature) {
    CFMutableArrayRef hashes = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
    for (uint32_t type = 1; type <= CS_HASHTYPE_SHA384; ++type) {
        for (size_t index = 0; index < signature->directory_count; ++index) {
            if (signature->directories[index].hash_type == type) {
                uint8_t hash[CC_SHA384_DIGEST_LENGTH];
                code_directory_hash(&signature->directories[index], hash);
                CFDataRef data = CFDataCreate(kCFAllocatorDefault, hash, 20);
                CFArrayAppendValue(hashes, data);
                CFRelease(data);
            }
        }
    }
    return hashes;
}

static int oid_tag(uint32_t type) {
    switch (type) {
    case CS_HASHTYPE_SHA1:
        return SEC_OID_SHA1;
    case CS_HASHTYPE_SHA256:
        return SEC_OID_SHA256;
    case CS_HASHTYPE_SHA384:
        return SEC_OID_SHA384;
    default:
        return 0;
    }
}

static bool agility_matches(const slice_signature *signature, CFDictionaryRef attributes) {
    CFTypeRef v1 = CFDictionaryGetValue(attributes, kSecCMSHashAgility);
    if (v1 != nullptr) {
        if (CFGetTypeID(v1) != CFDataGetTypeID()) {
            return false;
        }
        CFPropertyListRef list =
            CFPropertyListCreateWithData(kCFAllocatorDefault, v1, kCFPropertyListImmutable, nullptr, nullptr);
        bool good = false;
        if (list != nullptr && CFGetTypeID(list) == CFDictionaryGetTypeID()) {
            CFTypeRef listed = CFDictionaryGetValue(list, CFSTR("cdhashes"));
            CFArrayRef ours = truncated_hashes(signature);
            good = listed != nullptr && CFEqual(listed, ours);
            CFRelease(ours);
        }
        if (list != nullptr) {
            CFRelease(list);
        }
        if (!good) {
            return false;
        }
    }
    CFTypeRef v2 = CFDictionaryGetValue(attributes, kSecCMSHashAgilityV2);
    if (v2 != nullptr) {
        if (CFGetTypeID(v2) != CFDictionaryGetTypeID() ||
            (size_t)CFDictionaryGetCount(v2) != signature->directory_count) {
            return false;
        }
        bool found = false;
        for (size_t index = 0; index < signature->directory_count; ++index) {
            const code_directory *directory = &signature->directories[index];
            int tag = oid_tag(directory->hash_type);
            if (tag == 0) {
                continue;
            }
            CFNumberRef key = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &tag);
            CFTypeRef listed = CFDictionaryGetValue(v2, key);
            CFRelease(key);
            uint8_t hash[CC_SHA384_DIGEST_LENGTH];
            code_directory_hash(directory, hash);
            CFDataRef full = CFDataCreate(kCFAllocatorDefault, hash, (CFIndex)digest_size(directory->hash_type));
            bool equal = listed != nullptr && CFEqual(listed, full);
            CFRelease(full);
            if (!equal) {
                return false;
            }
            found |= directory == signature_best(signature);
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

static bool self_signed(SecCertificateRef certificate) {
    Boolean result = false;
    return SecCertificateIsSelfSigned(certificate, &result) == errSecSuccess && result;
}

static bool evaluate(SecTrustRef trust) {
    CFErrorRef error = nullptr;
    bool good = SecTrustEvaluateWithError(trust, &error);
    if (error != nullptr) {
        CFRelease(error);
    }
    return good;
}


static bool apple_root(SecCertificateRef certificate);
static bool apple_developer(CFArrayRef chain);

// MARK: - Timestamps

static bool der_element(bytes_view *input, uint8_t *tag, bytes_view *contents) {
    if (input->size < 2 || (input->data[0] & 0x1f) == 0x1f) {
        return false;
    }
    const uint8_t *start = input->data;
    uint8_t first = start[1];
    size_t offset = 2;
    size_t length = 0;
    if (first == 0x80) {
        if (!(start[0] & 0x20)) {
            return false;
        }
        bytes_view rest = {start + 2, input->size - 2};
        while (!(rest.size >= 2 && rest.data[0] == 0 && rest.data[1] == 0)) {
            uint8_t inner;
            bytes_view ignored;
            if (!der_element(&rest, &inner, &ignored)) {
                return false;
            }
        }
        *tag = start[0];
        *contents = (bytes_view){start + 2, (size_t)(rest.data - (start + 2))};
        input->data = rest.data + 2;
        input->size = rest.size - 2;
        return true;
    }
    if (first < 0x80) {
        length = first;
    } else {
        size_t count = first & 0x7f;
        if (count > sizeof(size_t) || count > input->size - 2) {
            return false;
        }
        for (size_t index = 0; index < count; ++index) {
            length = length << 8 | start[2 + index];
        }
        offset += count;
    }
    if (length > input->size - offset) {
        return false;
    }
    *tag = start[0];
    *contents = (bytes_view){start + offset, length};
    input->data = start + offset + length;
    input->size -= offset + length;
    return true;
}

static bool der_expect(bytes_view *input, uint8_t tag, bytes_view *contents) {
    uint8_t found;
    return der_element(input, &found, contents) && found == tag;
}

static bool der_peek(const bytes_view *input, uint8_t tag) {
    return input->size > 0 && input->data[0] == tag;
}

static bool der_skip_optional(bytes_view *input, uint8_t tag) {
    bytes_view ignored;
    return !der_peek(input, tag) || der_expect(input, tag, &ignored);
}

static const uint8_t timestamp_token_oid[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x09, 0x10, 0x02, 0x0e};

// The first signer's signature value and its RFC 3161 timestamp token, if it has one.
static bool signer_timestamp(bytes_view message, bytes_view *signature, bytes_view *token, bool *found) {
    *found = false;
    bytes_view info;
    bytes_view oid;
    bytes_view explicit;
    bytes_view data;
    bytes_view ignored;
    bytes_view signers;
    bytes_view signer;
    if (!der_expect(&message, 0x30, &info) || !der_expect(&info, 0x06, &oid) || !der_expect(&info, 0xa0, &explicit) ||
        !der_expect(&explicit, 0x30, &data) || !der_expect(&data, 0x02, &ignored) ||
        !der_expect(&data, 0x31, &ignored) || !der_expect(&data, 0x30, &ignored) || !der_skip_optional(&data, 0xa0) ||
        !der_skip_optional(&data, 0xa1) || !der_expect(&data, 0x31, &signers) ||
        !der_expect(&signers, 0x30, &signer)) {
        return false;
    }
    uint8_t tag;
    if (!der_expect(&signer, 0x02, &ignored) || !der_element(&signer, &tag, &ignored) ||
        !der_expect(&signer, 0x30, &ignored) || !der_skip_optional(&signer, 0xa0) ||
        !der_expect(&signer, 0x30, &ignored) || !der_expect(&signer, 0x04, signature)) {
        return false;
    }
    bytes_view attributes;
    if (!der_peek(&signer, 0xa1)) {
        return true;
    }
    if (!der_expect(&signer, 0xa1, &attributes)) {
        return false;
    }
    while (attributes.size > 0) {
        bytes_view attribute;
        bytes_view type;
        bytes_view values;
        if (!der_expect(&attributes, 0x30, &attribute) || !der_expect(&attribute, 0x06, &type) ||
            !der_expect(&attribute, 0x31, &values)) {
            return false;
        }
        if (type.size == sizeof(timestamp_token_oid) && memcmp(type.data, timestamp_token_oid, type.size) == 0) {
            const uint8_t *start = values.data;
            if (!der_expect(&values, 0x30, &ignored)) {
                return false;
            }
            *token = (bytes_view){start, (size_t)(values.data - start)};
            *found = true;
            return true;
        }
    }
    return true;
}

static bool generalized_time(bytes_view text, CFAbsoluteTime *time) {
    if (text.size < 15 || text.data[text.size - 1] != 'Z') {
        return false;
    }
    int fields[6];
    const int widths[6] = {4, 2, 2, 2, 2, 2};
    size_t offset = 0;
    for (size_t field = 0; field < 6; ++field) {
        fields[field] = 0;
        for (int digit = 0; digit < widths[field]; ++digit, ++offset) {
            if (text.data[offset] < '0' || text.data[offset] > '9') {
                return false;
            }
            fields[field] = fields[field] * 10 + (text.data[offset] - '0');
        }
    }
    double fraction = 0;
    if (offset < text.size - 1) {
        if (text.data[offset] != '.') {
            return false;
        }
        double scale = 0.1;
        for (++offset; offset < text.size - 1; ++offset, scale /= 10) {
            if (text.data[offset] < '0' || text.data[offset] > '9') {
                return false;
            }
            fraction += (text.data[offset] - '0') * scale;
        }
    }
    struct tm parts = {
        .tm_year = fields[0] - 1900,
        .tm_mon = fields[1] - 1,
        .tm_mday = fields[2],
        .tm_hour = fields[3],
        .tm_min = fields[4],
        .tm_sec = fields[5],
    };
    *time = (CFAbsoluteTime)timegm(&parts) - kCFAbsoluteTimeIntervalSince1970 + fraction;
    return true;
}

typedef struct {
    uint8_t oid[9];
    size_t size;
    size_t length;
} imprint_algorithm;

static const imprint_algorithm imprint_algorithms[] = {
    {{0x2b, 0x0e, 0x03, 0x02, 0x1a}, 5, CC_SHA1_DIGEST_LENGTH},
    {{0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01}, 9, CC_SHA256_DIGEST_LENGTH},
    {{0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x02}, 9, CC_SHA384_DIGEST_LENGTH},
    {{0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x03}, 9, CC_SHA512_DIGEST_LENGTH},
};

static bool imprint_matches(bytes_view algorithm, bytes_view hashed, bytes_view signature) {
    uint8_t hash[CC_SHA512_DIGEST_LENGTH];
    for (size_t index = 0; index < sizeof(imprint_algorithms) / sizeof(imprint_algorithms[0]); ++index) {
        const imprint_algorithm *candidate = &imprint_algorithms[index];
        if (algorithm.size != candidate->size || memcmp(algorithm.data, candidate->oid, candidate->size) != 0) {
            continue;
        }
        switch (candidate->length) {
        case CC_SHA1_DIGEST_LENGTH:
            CC_SHA1(signature.data, (CC_LONG)signature.size, hash);
            break;
        case CC_SHA256_DIGEST_LENGTH:
            CC_SHA256(signature.data, (CC_LONG)signature.size, hash);
            break;
        case CC_SHA384_DIGEST_LENGTH:
            CC_SHA384(signature.data, (CC_LONG)signature.size, hash);
            break;
        default:
            CC_SHA512(signature.data, (CC_LONG)signature.size, hash);
            break;
        }
        return hashed.size == candidate->length && memcmp(hashed.data, hash, hashed.size) == 0;
    }
    return false;
}

// Evaluates a chain against its own root, at a given time.
static bool evaluate_anchored(SecTrustRef trust, CFAbsoluteTime time) {
    SecTrustSetNetworkFetchAllowed(trust, false);
    CFDateRef moment = CFDateCreate(kCFAllocatorDefault, time);
    SecTrustSetVerifyDate(trust, moment);
    CFRelease(moment);
    evaluate(trust);
    CFArrayRef chain = SecTrustCopyCertificateChain(trust);
    CFIndex count = chain == nullptr ? 0 : CFArrayGetCount(chain);
    SecCertificateRef root = count == 0 ? nullptr : (SecCertificateRef)CFArrayGetValueAtIndex(chain, count - 1);
    bool good = false;
    if (root != nullptr && self_signed(root)) {
        CFArrayRef anchors = CFArrayCreate(kCFAllocatorDefault, (const void **)&root, 1, &kCFTypeArrayCallBacks);
        SecTrustSetAnchorCertificates(trust, anchors);
        SecTrustSetAnchorCertificatesOnly(trust, true);
        CFRelease(anchors);
        good = evaluate(trust);
    }
    if (chain != nullptr) {
        CFRelease(chain);
    }
    return good;
}

// CMSDecoderCopySignerTimestampWithPolicy: the time a timestamp authority certified for the signature, after checking
// the token's signature, its chain at that time, and that it covers this signature value.
static int signer_timestamp_time(bytes_view message, cms_info *info, CFArrayRef *authorities) {
    bytes_view signature;
    bytes_view token;
    bool found;
    if (!signer_timestamp(message, &signature, &token, &found)) {
        return errSecCSSignatureFailed;
    }
    if (!found) {
        return 0;
    }
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, token.data, (CFIndex)token.size);
    SecPolicyRef policy = SecPolicyCreateWithProperties(kSecPolicyAppleTimeStamping, nullptr);
    SecTrustRef trust = nullptr;
    CFDataRef content = nullptr;
    OSStatus status = SecCMSVerifyCopyDataAndAttributes(data, nullptr, policy, &trust, &content, nullptr);
    CFRelease(data);
    CFRelease(policy);
    int result = errSecTimestampInvalid;
    CFAbsoluteTime time = 0;
    if (status == errSecSuccess && trust != nullptr && content != nullptr) {
        bytes_view tst = {CFDataGetBytePtr(content), (size_t)CFDataGetLength(content)};
        bytes_view fields;
        bytes_view ignored;
        bytes_view imprint;
        bytes_view algorithm;
        bytes_view algorithm_oid;
        bytes_view hashed;
        bytes_view generated;
        if (der_expect(&tst, 0x30, &fields) && der_expect(&fields, 0x02, &ignored) &&
            der_expect(&fields, 0x06, &ignored) && der_expect(&fields, 0x30, &imprint) &&
            der_expect(&imprint, 0x30, &algorithm) && der_expect(&algorithm, 0x06, &algorithm_oid) &&
            der_expect(&imprint, 0x04, &hashed) && der_expect(&fields, 0x02, &ignored) &&
            der_expect(&fields, 0x18, &generated) && generalized_time(generated, &time) &&
            imprint_matches(algorithm_oid, hashed, signature)) {
            result = evaluate_anchored(trust, time) ? 0 : errSecTimestampNotTrusted;
        }
    }
    if (result == 0) {
        info->timestamp = time;
        info->has_timestamp = true;
        *authorities = SecTrustCopyCertificateChain(trust);
    }
    if (trust != nullptr) {
        CFRelease(trust);
    }
    if (content != nullptr) {
        CFRelease(content);
    }
    return result;
}

// SecStaticCode::verifySignature: the chain need not lead to a trusted root, only to its own (implicit) anchor, and
// expired certificates are tolerated.
int cms_verify(const slice_signature *signature, const code_directory *primary, cms_info *info, failure *failure) {
    *info = (cms_info){};
    if (signature->cms == nullptr || signature->cms->size <= 8) {
        return fail(failure, errSecCSSignatureFailed);
    }
    CFDataRef message = CFDataCreate(kCFAllocatorDefault, signature->cms->data + 8, (CFIndex)signature->cms->size - 8);
    CFDataRef detached = CFDataCreate(kCFAllocatorDefault, primary->data, (CFIndex)primary->size);
    SecPolicyRef policy = SecPolicyCreateWithProperties(kSecPolicyAppleCodeSigning, nullptr);
    SecTrustRef trust = nullptr;
    CFDictionaryRef attributes = nullptr;
    OSStatus status = SecCMSVerifyCopyDataAndAttributes(message, detached, policy, &trust, nullptr, &attributes);
    CFRelease(message);
    CFRelease(detached);
    CFRelease(policy);
    int result = 0;
    if (status != errSecSuccess || trust == nullptr) {
        result = fail(failure, errSecCSSignatureFailed);
    } else if (attributes != nullptr && !agility_matches(signature, attributes)) {
        result = fail(failure, errSecCSSignatureFailed);
    }
    if (result == 0 && attributes != nullptr) {
        CFTypeRef date = CFDictionaryGetValue(attributes, kSecCMSSignDate);
        if (date != nullptr && CFGetTypeID(date) == CFDateGetTypeID()) {
            info->signing_time = CFDateGetAbsoluteTime(date);
            info->has_signing_time = true;
        }
    }
    CFArrayRef authorities = nullptr;
    if (result == 0) {
        bytes_view whole = {signature->cms->data + 8, signature->cms->size - 8};
        int status = signer_timestamp_time(whole, info, &authorities);
        if (status != 0) {
            result = fail(failure, status);
        }
    }
    if (result == 0) {
        CFAbsoluteTime now = info->has_timestamp ? info->timestamp : CFAbsoluteTimeGetCurrent();
        bool good = evaluate_anchored(trust, now);
        CFArrayRef chain = SecTrustCopyCertificateChain(trust);
        CFIndex count = chain == nullptr ? 0 : CFArrayGetCount(chain);
        if (!good && !info->has_timestamp && count > 0) {
            CFAbsoluteTime earliest = 0;
            CFAbsoluteTime latest = 0;
            for (CFIndex index = 0; index < count; ++index) {
                SecCertificateRef certificate = (SecCertificateRef)CFArrayGetValueAtIndex(chain, index);
                CFAbsoluteTime before = SecCertificateNotValidBefore(certificate);
                CFAbsoluteTime after = SecCertificateNotValidAfter(certificate);
                if (index == 0 || before > earliest) {
                    earliest = before;
                }
                if (index == 0 || after < latest) {
                    latest = after;
                }
            }
            if (earliest <= latest && (now < earliest || now > latest)) {
                good = evaluate_anchored(trust, info->has_signing_time && info->signing_time >= earliest &&
                                                        info->signing_time <= latest
                                                    ? info->signing_time
                                                    : earliest);
            }
        }
        if (chain != nullptr) {
            CFRelease(chain);
        }
        info->certificates = SecTrustCopyCertificateChain(trust);
        if (signature_best(signature)->team != nullptr && apple_developer(info->certificates)) {
            CFArrayRef units = SecCertificateCopyOrganizationalUnit(
                (SecCertificateRef)CFArrayGetValueAtIndex(info->certificates, 0));
            if (units != nullptr) {
                CFStringRef unit = CFArrayGetCount(units) > 0 ? CFArrayGetValueAtIndex(units, 0) : nullptr;
                CFStringRef team =
                    CFStringCreateWithCString(kCFAllocatorDefault, signature_best(signature)->team, kCFStringEncodingUTF8);
                if (team == nullptr) {
                    result = fail(failure, errSecCSInvalidTeamIdentifier);
                } else if (unit != nullptr && CFGetTypeID(unit) == CFStringGetTypeID() && !CFEqual(unit, team)) {
                    result = fail(failure, errSecCSBadTeamIdentifier);
                }
                if (team != nullptr) {
                    CFRelease(team);
                }
                CFRelease(units);
            }
        }
        if (result == 0 && !good) {
            result = fail(failure, CSSMERR_TP_NOT_TRUSTED);
        }
        CFIndex roots = info->certificates == nullptr ? 0 : CFArrayGetCount(info->certificates);
        if (result == 0 && info->has_timestamp && roots > 0 &&
            apple_root((SecCertificateRef)CFArrayGetValueAtIndex(info->certificates, roots - 1))) {
            CFIndex stamps = authorities == nullptr ? 0 : CFArrayGetCount(authorities);
            if (stamps == 0 || !apple_root((SecCertificateRef)CFArrayGetValueAtIndex(authorities, stamps - 1))) {
                result = fail(failure, CSSMERR_TP_NOT_TRUSTED);
            }
        }
    }
    if (authorities != nullptr) {
        CFRelease(authorities);
    }
    if (trust != nullptr) {
        CFRelease(trust);
    }
    if (attributes != nullptr) {
        CFRelease(attributes);
    }
    return result;
}

// MARK: - Requirements

enum : uint32_t {
    OP_FALSE,
    OP_TRUE,
    OP_IDENT,
    OP_APPLE_ANCHOR,
    OP_ANCHOR_HASH,
    OP_INFO_KEY_VALUE,
    OP_AND,
    OP_OR,
    OP_CDHASH,
    OP_NOT,
    OP_INFO_KEY_FIELD,
    OP_CERT_FIELD,
    OP_TRUSTED_CERT,
    OP_TRUSTED_CERTS,
    OP_CERT_GENERIC,
    OP_APPLE_GENERIC_ANCHOR,
    OP_ENTITLEMENT_FIELD,
    OP_CERT_POLICY,
    OP_NAMED_ANCHOR,
    OP_NAMED_CODE,
    OP_PLATFORM,
    OP_NOTARIZED,
    OP_CERT_FIELD_DATE,
    OP_LEGACY_DEVELOPER_ID,

    OP_FLAG_MASK = 0xff000000,
    OP_GENERIC_FALSE = 0x80000000,
    OP_GENERIC_SKIP = 0x40000000,

    MATCH_EXISTS = 0,
    MATCH_EQUAL,
    MATCH_CONTAINS,
    MATCH_BEGINS_WITH,
    MATCH_ENDS_WITH,
    MATCH_LESS_THAN,
    MATCH_GREATER_THAN,
    MATCH_LESS_EQUAL,
    MATCH_GREATER_EQUAL,
    MATCH_ON,
    MATCH_BEFORE,
    MATCH_AFTER,
    MATCH_ON_OR_BEFORE,
    MATCH_ON_OR_AFTER,
    MATCH_ABSENT,
};

// SHA-256 fingerprints of Apple's production root certificates (Apple Root CA, - G2, - G3).
static const uint8_t apple_roots[][CC_SHA256_DIGEST_LENGTH] = {
    {0xb0, 0xb1, 0x73, 0x0e, 0xcb, 0xc7, 0xff, 0x45, 0x05, 0x14, 0x2c, 0x49, 0xf1, 0x29, 0x5e, 0x6e,
     0xda, 0x6b, 0xca, 0xed, 0x7e, 0x2c, 0x68, 0xc5, 0xbe, 0x91, 0xb5, 0xa1, 0x10, 0x01, 0xf0, 0x24},
    {0xc2, 0xb9, 0xb0, 0x42, 0xdd, 0x57, 0x83, 0x0e, 0x7d, 0x11, 0x7d, 0xac, 0x55, 0xac, 0x8a, 0xe1,
     0x94, 0x07, 0xd3, 0x8e, 0x41, 0xd8, 0x8f, 0x32, 0x15, 0xbc, 0x3a, 0x89, 0x04, 0x44, 0xa0, 0x50},
    {0x63, 0x34, 0x3a, 0xbf, 0xb8, 0x9a, 0x6a, 0x03, 0xeb, 0xb5, 0x7e, 0x9b, 0x3f, 0x5f, 0xa7, 0xbe,
     0x7c, 0x4f, 0x5c, 0x75, 0x6f, 0x30, 0x17, 0xb3, 0xa8, 0xc4, 0x88, 0xc3, 0x65, 0x3e, 0x91, 0x79},
};

// Marker extensions of Apple's certificates (reqinterp.cpp, drmaker.cpp).
static const uint8_t software_signing_marker[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x63, 0x64, 0x06, 22};
static const uint8_t ios_intermediate_marker[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x63, 0x64, 0x06, 2, 1};
static const uint8_t developer_id_intermediate_marker[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x63, 0x64, 0x06, 2, 6};
static const uint8_t developer_id_leaf_marker[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x63, 0x64, 0x06, 1, 13};

static void certificate_digest(SecCertificateRef certificate, uint32_t type, uint8_t *out) {
    CFDataRef data = SecCertificateCopyData(certificate);
    digest(type, CFDataGetBytePtr(data), (size_t)CFDataGetLength(data), out);
    CFRelease(data);
}

static bool apple_root(SecCertificateRef certificate) {
    if (certificate == nullptr) {
        return false;
    }
    uint8_t hash[CC_SHA256_DIGEST_LENGTH];
    certificate_digest(certificate, CS_HASHTYPE_SHA256, hash);
    for (size_t index = 0; index < sizeof(apple_roots) / sizeof(apple_roots[0]); ++index) {
        if (memcmp(hash, apple_roots[index], sizeof(hash)) == 0) {
            return true;
        }
    }
    return false;
}

static bool has_extension(SecCertificateRef certificate, const uint8_t *oid, size_t size) {
    if (certificate == nullptr) {
        return false;
    }
    CFDataRef key = CFDataCreate(kCFAllocatorDefault, oid, (CFIndex)size);
    bool critical = false;
    CFDataRef value = SecCertificateCopyExtensionValue(certificate, key, &critical);
    CFRelease(key);
    if (value == nullptr) {
        return false;
    }
    CFRelease(value);
    return true;
}

static const uint8_t developer_leaf_markers[][10] = {
    {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x63, 0x64, 0x06, 1, 2},
    {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x63, 0x64, 0x06, 1, 12},
    {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x63, 0x64, 0x06, 1, 7},
    {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x63, 0x64, 0x06, 1, 4},
};

// SecStaticCode::isAppleDeveloperCert: an Apple-anchored development, Mac App Store, Developer ID or distribution
// signing certificate.
static bool apple_developer(CFArrayRef chain) {
    CFIndex count = chain == nullptr ? 0 : CFArrayGetCount(chain);
    if (count == 0 || !apple_root((SecCertificateRef)CFArrayGetValueAtIndex(chain, count - 1))) {
        return false;
    }
    SecCertificateRef leaf = (SecCertificateRef)CFArrayGetValueAtIndex(chain, 0);
    for (size_t index = 0; index < sizeof(developer_leaf_markers) / sizeof(developer_leaf_markers[0]); ++index) {
        if (has_extension(leaf, developer_leaf_markers[index], sizeof(developer_leaf_markers[index]))) {
            return true;
        }
    }
    return count > 1 &&
           has_extension((SecCertificateRef)CFArrayGetValueAtIndex(chain, 1), developer_id_intermediate_marker,
                         sizeof(developer_id_intermediate_marker)) &&
           has_extension(leaf, developer_id_leaf_marker, sizeof(developer_id_leaf_marker));
}

typedef struct {
    const char *name;
    uint8_t oid[10];
    size_t size;
} subject_field;

static const subject_field subject_fields[] = {
    {"subject.C", {0x55, 0x04, 0x06}, 3},
    {"subject.CN", {0x55, 0x04, 0x03}, 3},
    {"subject.D", {0x55, 0x04, 0x0d}, 3},
    {"subject.L", {0x55, 0x04, 0x07}, 3},
    {"subject.O", {0x55, 0x04, 0x0a}, 3},
    {"subject.C-O", {0x55, 0x04, 0x0a, 0x01}, 4},
    {"subject.OU", {0x55, 0x04, 0x0b}, 3},
    {"subject.C-OU", {0x55, 0x04, 0x0b, 0x01}, 4},
    {"subject.ST", {0x55, 0x04, 0x08}, 3},
    {"subject.C-ST", {0x55, 0x04, 0x08, 0x01}, 4},
    {"subject.STREET", {0x55, 0x04, 0x09}, 3},
    {"subject.C-STREET", {0x55, 0x04, 0x09, 0x01}, 4},
    {"subject.UID", {0x09, 0x92, 0x26, 0x89, 0x93, 0xf2, 0x2c, 0x64, 0x01, 0x01}, 10},
};

static CFStringRef subject_value(SecCertificateRef certificate, const char *name) {
    for (size_t index = 0; index < sizeof(subject_fields) / sizeof(subject_fields[0]); ++index) {
        if (strcmp(subject_fields[index].name, name) == 0) {
            DERItem oid = {(DERByte *)subject_fields[index].oid, subject_fields[index].size};
            return SecCertificateCopySubjectAttributeValue(certificate, &oid);
        }
    }
    return nullptr;
}

typedef struct {
    const uint8_t *data;
    size_t size;
    size_t pc;
    const requirement_context *context;
    failure *failure;
    int status;
} interpreter;

static bool check(interpreter *interpreter, size_t length) {
    if (interpreter->status != 0 || interpreter->pc + length < interpreter->pc ||
        interpreter->pc + length > interpreter->size) {
        if (interpreter->status == 0) {
            interpreter->status = fail(interpreter->failure, errSecCSReqInvalid);
        }
        return false;
    }
    return true;
}

static uint32_t get32(interpreter *interpreter) {
    if (!check(interpreter, 4)) {
        return 0;
    }
    uint32_t value = read_be32(interpreter->data + interpreter->pc);
    interpreter->pc += 4;
    return value;
}

static bytes_view get_data(interpreter *interpreter) {
    uint32_t length = get32(interpreter);
    if (!check(interpreter, length)) {
        return (bytes_view){};
    }
    bytes_view view = {interpreter->data + interpreter->pc, length};
    interpreter->pc += ((size_t)length + 3) & ~(size_t)3;
    return view;
}

static CFStringRef get_string(interpreter *interpreter) {
    bytes_view view = get_data(interpreter);
    if (interpreter->status != 0) {
        return nullptr;
    }
    CFStringRef string =
        CFStringCreateWithBytes(kCFAllocatorDefault, view.data, (CFIndex)view.size, kCFStringEncodingUTF8, false);
    return string != nullptr ? string : CFSTR("");
}

static SecCertificateRef certificate(interpreter *interpreter, int32_t slot) {
    CFArrayRef chain = interpreter->context->certificates;
    CFIndex count = chain == nullptr ? 0 : CFArrayGetCount(chain);
    if (slot < 0) {
        slot += (int32_t)count;
    }
    if (slot < 0 || slot >= count) {
        return nullptr;
    }
    return (SecCertificateRef)CFArrayGetValueAtIndex(chain, slot);
}

typedef struct {
    uint32_t operation;
    CFTypeRef value;
} match;

static void unsupported(interpreter *interpreter, const char *what) {
    if (interpreter->status == 0) {
        interpreter->status = fail_detail(interpreter->failure, errSecCSUnimplemented,
                                          "requirements using %s are not supported on this system", what);
    }
}

static match read_match(interpreter *interpreter) {
    match result = {.operation = get32(interpreter)};
    switch (result.operation) {
    case MATCH_EXISTS:
    case MATCH_ABSENT:
        break;
    case MATCH_EQUAL:
    case MATCH_CONTAINS:
    case MATCH_BEGINS_WITH:
    case MATCH_ENDS_WITH:
    case MATCH_LESS_THAN:
    case MATCH_GREATER_THAN:
    case MATCH_LESS_EQUAL:
    case MATCH_GREATER_EQUAL:
        result.value = get_string(interpreter);
        break;
    case MATCH_ON:
    case MATCH_BEFORE:
    case MATCH_AFTER:
    case MATCH_ON_OR_BEFORE:
    case MATCH_ON_OR_AFTER:
        unsupported(interpreter, "date comparisons");
        break;
    default:
        if (interpreter->status == 0) {
            interpreter->status = fail(interpreter->failure, errSecCSUnimplemented);
        }
        break;
    }
    return result;
}

static bool match_value(const match *match, CFTypeRef candidate) {
    if (candidate == nullptr) {
        return false;
    }
    if (candidate == kCFNull) {
        return match->operation == MATCH_ABSENT;
    }
    if (CFGetTypeID(candidate) == CFArrayGetTypeID()) {
        for (CFIndex index = 0, count = CFArrayGetCount(candidate); index < count; ++index) {
            if (match_value(match, CFArrayGetValueAtIndex(candidate, index))) {
                return true;
            }
        }
    }
    bool string = CFGetTypeID(candidate) == CFStringGetTypeID() && match->value != nullptr;
    switch (match->operation) {
    case MATCH_ABSENT:
        return false;
    case MATCH_EXISTS:
        return !CFEqual(candidate, kCFBooleanFalse);
    case MATCH_EQUAL:
        return CFEqual(candidate, match->value);
    case MATCH_CONTAINS:
        return string && CFStringFind(candidate, match->value, 0).location != kCFNotFound;
    case MATCH_BEGINS_WITH:
        return string && CFStringHasPrefix(candidate, match->value);
    case MATCH_ENDS_WITH:
        return string && CFStringHasSuffix(candidate, match->value);
    case MATCH_LESS_THAN:
    case MATCH_GREATER_THAN:
    case MATCH_LESS_EQUAL:
    case MATCH_GREATER_EQUAL: {
        if (!string) {
            return false;
        }
        CFComparisonResult order = CFStringCompare(candidate, match->value, kCFCompareNumerically);
        switch (match->operation) {
        case MATCH_LESS_THAN:
            return order == kCFCompareLessThan;
        case MATCH_GREATER_THAN:
            return order == kCFCompareGreaterThan;
        case MATCH_LESS_EQUAL:
            return order != kCFCompareGreaterThan;
        default:
            return order != kCFCompareLessThan;
        }
    }
    default:
        return false;
    }
}

static void match_free(match *match) {
    if (match->value != nullptr) {
        CFRelease(match->value);
    }
}

static bool dictionary_match(CFDictionaryRef dictionary, CFStringRef key, const match *match) {
    CFTypeRef value = dictionary == nullptr ? nullptr : CFDictionaryGetValue(dictionary, key);
    return match_value(match, value != nullptr ? value : kCFNull);
}

static bool apple_signed(interpreter *interpreter) {
    if (!apple_root(certificate(interpreter, -1))) {
        return false;
    }
    SecCertificateRef leaf = certificate(interpreter, 0);
    SecCertificateRef intermediate = certificate(interpreter, -2);
    if (leaf == nullptr || intermediate == nullptr) {
        return false;
    }
    CFStringRef name = subject_value(intermediate, "subject.CN");
    CFStringRef organization = subject_value(intermediate, "subject.O");
    bool good = name != nullptr && organization != nullptr &&
                CFEqual(name, CFSTR("Apple Code Signing Certification Authority")) &&
                CFEqual(organization, CFSTR("Apple Inc.")) &&
                has_extension(leaf, software_signing_marker, sizeof(software_signing_marker));
    if (name != nullptr) {
        CFRelease(name);
    }
    if (organization != nullptr) {
        CFRelease(organization);
    }
    return good;
}

static bool cdhash_matches(const requirement_context *context, bytes_view required) {
    uint8_t hash[CC_SHA384_DIGEST_LENGTH];
    code_directory_hash(context->directory, hash);
    return required.size == 20 && memcmp(hash, required.data, 20) == 0;
}

static bool eval(interpreter *interpreter, int depth) {
    if (--depth <= 0) {
        if (interpreter->status == 0) {
            interpreter->status = fail(interpreter->failure, errSecCSReqInvalid);
        }
        return false;
    }
    uint32_t operation = get32(interpreter);
    if (interpreter->status != 0) {
        return false;
    }
    const requirement_context *context = interpreter->context;
    switch (operation & ~OP_FLAG_MASK) {
    case OP_FALSE:
        return false;
    case OP_TRUE:
        return true;
    case OP_IDENT: {
        bytes_view identifier = get_data(interpreter);
        return context->directory != nullptr && strlen(context->directory->identifier) == identifier.size &&
               memcmp(context->directory->identifier, identifier.data, identifier.size) == 0;
    }
    case OP_APPLE_ANCHOR:
        return apple_signed(interpreter);
    case OP_APPLE_GENERIC_ANCHOR:
        return apple_root(certificate(interpreter, -1));
    case OP_ANCHOR_HASH: {
        SecCertificateRef target = certificate(interpreter, (int32_t)get32(interpreter));
        bytes_view hash = get_data(interpreter);
        if (target == nullptr || hash.size != CC_SHA1_DIGEST_LENGTH) {
            return false;
        }
        uint8_t ours[CC_SHA1_DIGEST_LENGTH];
        certificate_digest(target, CS_HASHTYPE_SHA1, ours);
        return memcmp(ours, hash.data, sizeof(ours)) == 0;
    }
    case OP_INFO_KEY_VALUE: {
        CFStringRef key = get_string(interpreter);
        match match = {MATCH_EQUAL, get_string(interpreter)};
        bool result = interpreter->status == 0 && dictionary_match(context->info, key, &match);
        if (key != nullptr) {
            CFRelease(key);
        }
        match_free(&match);
        return result;
    }
    case OP_AND: {
        bool left = eval(interpreter, depth);
        bool right = eval(interpreter, depth);
        return left && right;
    }
    case OP_OR: {
        bool left = eval(interpreter, depth);
        bool right = eval(interpreter, depth);
        return left || right;
    }
    case OP_CDHASH: {
        bytes_view hash = get_data(interpreter);
        return context->directory != nullptr && cdhash_matches(context, hash);
    }
    case OP_NOT:
        return !eval(interpreter, depth);
    case OP_INFO_KEY_FIELD:
    case OP_ENTITLEMENT_FIELD: {
        CFStringRef key = get_string(interpreter);
        match match = read_match(interpreter);
        CFDictionaryRef dictionary =
            (operation & ~OP_FLAG_MASK) == OP_INFO_KEY_FIELD ? context->info : context->entitlements;
        bool result = interpreter->status == 0 && dictionary_match(dictionary, key, &match);
        if (key != nullptr) {
            CFRelease(key);
        }
        match_free(&match);
        return result;
    }
    case OP_CERT_FIELD: {
        SecCertificateRef target = certificate(interpreter, (int32_t)get32(interpreter));
        bytes_view key = get_data(interpreter);
        match match = read_match(interpreter);
        bool result = false;
        if (interpreter->status == 0 && target != nullptr) {
            char name[64];
            snprintf(name, sizeof(name), "%.*s", (int)(key.size < 63 ? key.size : 63), (const char *)key.data);
            if (strcmp(name, "email") == 0) {
                CFArrayRef addresses = SecCertificateCopyRFC822Names(target);
                result = addresses != nullptr && match_value(&match, addresses);
                if (addresses != nullptr) {
                    CFRelease(addresses);
                }
            } else {
                CFStringRef value = subject_value(target, name);
                result = value != nullptr && match_value(&match, value);
                if (value != nullptr) {
                    CFRelease(value);
                }
            }
        }
        match_free(&match);
        return result;
    }
    case OP_CERT_GENERIC: {
        SecCertificateRef target = certificate(interpreter, (int32_t)get32(interpreter));
        bytes_view oid = get_data(interpreter);
        match match = read_match(interpreter);
        bool result = interpreter->status == 0 && target != nullptr &&
                      match_value(&match, has_extension(target, oid.data, oid.size) ? (CFTypeRef)kCFBooleanTrue
                                                                                    : (CFTypeRef)kCFNull);
        match_free(&match);
        return result;
    }
    case OP_PLATFORM: {
        int32_t platform = (int32_t)get32(interpreter);
        return context->directory != nullptr && context->directory->platform == platform;
    }
    case OP_CERT_POLICY:
        unsupported(interpreter, "certificate policies");
        return false;
    case OP_CERT_FIELD_DATE:
        unsupported(interpreter, "certificate dates");
        return false;
    case OP_TRUSTED_CERT:
    case OP_TRUSTED_CERTS:
        unsupported(interpreter, "trust settings");
        return false;
    case OP_NAMED_ANCHOR:
    case OP_NAMED_CODE:
        unsupported(interpreter, "named requirement fragments");
        return false;
    case OP_NOTARIZED:
    case OP_LEGACY_DEVELOPER_ID:
        unsupported(interpreter, "notarization");
        return false;
    default:
        if (operation & (OP_GENERIC_FALSE | OP_GENERIC_SKIP)) {
            uint32_t skip = get32(interpreter);
            if (!check(interpreter, skip)) {
                return false;
            }
            interpreter->pc += skip;
            return (operation & OP_GENERIC_FALSE) ? false : eval(interpreter, depth);
        }
        interpreter->status = fail(interpreter->failure, errSecCSUnimplemented);
        return false;
    }
}

int requirement_evaluate(const uint8_t *data, size_t size, const requirement_context *context, failure *failure) {
    if (size < 12 || read_be32(data) != CSMAGIC_REQUIREMENT || read_be32(data + 4) > size ||
        read_be32(data + 8) != 1) {
        return fail(failure, errSecCSReqInvalid);
    }
    interpreter interpreter = {.data = data, .size = read_be32(data + 4), .pc = 12, .context = context,
                               .failure = failure};
    bool satisfied = eval(&interpreter, 1000);
    if (interpreter.status != 0) {
        return interpreter.status;
    }
    return satisfied ? 0 : fail(failure, errSecCSReqFailed);
}

// MARK: - Designated requirements

typedef struct {
    buffer program;
} maker;

static void put32(buffer *program, uint32_t value) {
    buffer_u32(program, value);
}

static void put_data(buffer *program, const void *data, size_t size) {
    buffer_u32(program, (uint32_t)size);
    buffer_append(program, data, size);
    buffer_zero(program, ((size + 3) & ~(size_t)3) - size);
}

static void put_string(buffer *program, CFStringRef string) {
    char text[1024] = "";
    if (string != nullptr) {
        CFStringGetCString(string, text, sizeof(text), kCFStringEncodingUTF8);
    }
    put_data(program, text, strlen(text));
}

// DRMaker::make, for signatures with certificates.
int designated_requirement(const requirement_context *context, buffer *output) {
    CFIndex count = context->certificates == nullptr ? 0 : CFArrayGetCount(context->certificates);
    if (count == 0) {
        return errSecCSUnsigned;
    }
    buffer program = {};
    put32(&program, OP_AND);
    put32(&program, OP_IDENT);
    put_data(&program, context->directory->identifier, strlen(context->directory->identifier));
    SecCertificateRef leaf = (SecCertificateRef)CFArrayGetValueAtIndex(context->certificates, 0);
    SecCertificateRef anchor = (SecCertificateRef)CFArrayGetValueAtIndex(context->certificates, count - 1);
    SecCertificateRef intermediate =
        count == 3 ? (SecCertificateRef)CFArrayGetValueAtIndex(context->certificates, 1) : nullptr;
    if (apple_root(anchor)) {
        if (intermediate != nullptr && has_extension(intermediate, ios_intermediate_marker,
                                                     sizeof(ios_intermediate_marker))) {
            CFStringRef name = subject_value(leaf, "subject.CN");
            put32(&program, OP_AND);
            put32(&program, OP_APPLE_GENERIC_ANCHOR);
            put32(&program, OP_AND);
            put32(&program, OP_CERT_FIELD);
            put32(&program, 0);
            put_data(&program, "subject.CN", 10);
            put32(&program, MATCH_EQUAL);
            put_string(&program, name);
            put32(&program, OP_CERT_GENERIC);
            put32(&program, 1);
            put_data(&program, ios_intermediate_marker, sizeof(ios_intermediate_marker));
            put32(&program, MATCH_EXISTS);
            if (name != nullptr) {
                CFRelease(name);
            }
        } else if (intermediate != nullptr && has_extension(intermediate, developer_id_intermediate_marker,
                                                            sizeof(developer_id_intermediate_marker))) {
            CFStringRef team = subject_value(leaf, "subject.OU");
            put32(&program, OP_AND);
            put32(&program, OP_APPLE_GENERIC_ANCHOR);
            put32(&program, OP_AND);
            put32(&program, OP_CERT_GENERIC);
            put32(&program, 1);
            put_data(&program, developer_id_intermediate_marker, sizeof(developer_id_intermediate_marker));
            put32(&program, MATCH_EXISTS);
            put32(&program, OP_AND);
            put32(&program, OP_CERT_GENERIC);
            put32(&program, 0);
            put_data(&program, developer_id_leaf_marker, sizeof(developer_id_leaf_marker));
            put32(&program, MATCH_EXISTS);
            put32(&program, OP_CERT_FIELD);
            put32(&program, 0);
            put_data(&program, "subject.OU", 10);
            put32(&program, MATCH_EQUAL);
            put_string(&program, team);
            if (team != nullptr) {
                CFRelease(team);
            }
        } else {
            put32(&program, OP_APPLE_ANCHOR);
        }
    } else {
        CFStringRef organization = subject_value(leaf, "subject.O");
        int32_t slot = 0;
        if (organization != nullptr) {
            while (slot + 1 < count) {
                CFStringRef above = subject_value(
                    (SecCertificateRef)CFArrayGetValueAtIndex(context->certificates, slot + 1), "subject.O");
                bool same = above != nullptr && CFEqual(above, organization);
                if (above != nullptr) {
                    CFRelease(above);
                }
                if (!same) {
                    break;
                }
                slot++;
            }
            if (slot == count - 1) {
                slot = -1;
            }
            CFRelease(organization);
        }
        uint8_t hash[CC_SHA1_DIGEST_LENGTH];
        certificate_digest((SecCertificateRef)CFArrayGetValueAtIndex(context->certificates,
                                                                      slot < 0 ? count - 1 : slot),
                           CS_HASHTYPE_SHA1, hash);
        put32(&program, OP_ANCHOR_HASH);
        put32(&program, (uint32_t)slot);
        put_data(&program, hash, sizeof(hash));
    }
    *output = (buffer){};
    buffer_u32(output, CSMAGIC_REQUIREMENT);
    buffer_u32(output, (uint32_t)(program.size + 12));
    buffer_u32(output, 1);
    buffer_append(output, program.data, program.size);
    buffer_free(&program);
    return 0;
}
