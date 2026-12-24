#pragma once

#include "signer/der.h"

typedef struct {
    der_slice encoding;
    der_slice serial;
    der_slice issuer;
    der_slice subject;
} darwin_certificate;

bool darwin_certificate_parse(der_slice encoding, darwin_certificate *certificate);
// Returns the organizational unit of the subject, which is the team ID in a development certificate.
char *darwin_certificate_team(const darwin_certificate *certificate);
bool darwin_certificate_find_apple(der_slice subject, darwin_certificate *certificate);
