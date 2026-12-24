#include "signer/certificate.h"

#include <string.h>

static const uint8_t apple_root[] = {
#embed "certificates/AppleRootCA.cer"
};
static const uint8_t apple_root_g3[] = {
#embed "certificates/AppleRootCA-G3.cer"
};
static const uint8_t wwdr_g2[] = {
#embed "certificates/AppleWWDRCAG2.cer"
};
static const uint8_t wwdr_g3[] = {
#embed "certificates/AppleWWDRCAG3.cer"
};
static const uint8_t wwdr_g4[] = {
#embed "certificates/AppleWWDRCAG4.cer"
};
static const uint8_t wwdr_g5[] = {
#embed "certificates/AppleWWDRCAG5.cer"
};
static const uint8_t wwdr_g6[] = {
#embed "certificates/AppleWWDRCAG6.cer"
};

static const der_slice apple_certificates[] = {
    {apple_root, sizeof(apple_root)}, {apple_root_g3, sizeof(apple_root_g3)},
    {wwdr_g2, sizeof(wwdr_g2)},       {wwdr_g3, sizeof(wwdr_g3)},
    {wwdr_g4, sizeof(wwdr_g4)},       {wwdr_g5, sizeof(wwdr_g5)},
    {wwdr_g6, sizeof(wwdr_g6)},
};

bool darwin_certificate_parse(der_slice encoding, darwin_certificate *certificate) {
    der_element outer, body, field;
    if (!der_next(&encoding, &outer) || !der_next(&outer.content, &body)) {
        return false;
    }
    certificate->encoding = outer.encoding;
    der_slice fields = body.content;
    if (!der_next(&fields, &field) || (field.tag == DER_CONTEXT_0 && !der_next(&fields, &field))) {
        return false;
    }
    certificate->serial = field.encoding;
    if (!der_next(&fields, &field) || !der_next(&fields, &field)) {
        return false;
    }
    certificate->issuer = field.encoding;
    if (!der_next(&fields, &field) || !der_next(&fields, &field)) {
        return false;
    }
    certificate->subject = field.encoding;
    return true;
}

char *darwin_certificate_team(const darwin_certificate *certificate) {
    static const uint8_t organizational_unit[] = {0x55, 0x04, 0x0b};
    der_slice subject = certificate->subject;
    der_element names, set, attribute, type, value;
    if (!der_next(&subject, &names)) {
        return nullptr;
    }
    while (der_next(&names.content, &set)) {
        while (der_next(&set.content, &attribute)) {
            if (der_next(&attribute.content, &type) && der_next(&attribute.content, &value) &&
                der_equal(type.content, (der_slice){organizational_unit, sizeof(organizational_unit)})) {
                return strndup((const char *)value.content.bytes, value.content.size);
            }
        }
    }
    return nullptr;
}

bool darwin_certificate_find_apple(der_slice subject, darwin_certificate *certificate) {
    for (size_t i = 0; i < sizeof(apple_certificates) / sizeof(apple_certificates[0]); ++i) {
        if (darwin_certificate_parse(apple_certificates[i], certificate) && der_equal(certificate->subject, subject)) {
            return true;
        }
    }
    return false;
}
