#pragma once

#include "shared/common.h"

enum { DARWIN_SYSTEM_DIGEST_SIZE = 65 };

int darwin_system_mount(darwin_container *container, char **error_message);
// Reads what tells the system apart from the others: the SHA-256 of its content in hexadecimal digits.
int darwin_system_digest(const darwin_container *container, char digest[static DARWIN_SYSTEM_DIGEST_SIZE]);
const char *darwin_system_version_plist(const char *digest, bool compat);
