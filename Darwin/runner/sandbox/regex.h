#pragma once

#include <stdbool.h>

// Extended regular expressions of POSIX, which regcomp(3) needs malloc for. A character is a byte.
typedef struct darwin_regex darwin_regex;

// Returns null for an expression that is not valid.
darwin_regex *darwin_regex_compile(const char *pattern);
void darwin_regex_free(darwin_regex *regex);
bool darwin_regex_matches(const darwin_regex *regex, const char *text);
