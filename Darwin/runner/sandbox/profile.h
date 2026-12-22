#pragma once

#include <stdbool.h>
#include <stddef.h>

typedef struct darwin_profile {
    char *encoded;
    struct darwin_profile_rule *rules;
    size_t count;
    struct darwin_profile *outer;
} darwin_profile;

darwin_profile *darwin_profile_compile(const char *source, const char *const *parameters, char **error);
void darwin_profile_free(darwin_profile *profile);
bool darwin_profile_allows(const darwin_profile *profile, const char *operation, const char *path);
