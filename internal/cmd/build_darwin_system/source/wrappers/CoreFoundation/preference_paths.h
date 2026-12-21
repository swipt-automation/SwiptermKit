#pragma once

#include <limits.h>
#include <stdbool.h>
#include <stdio.h>

// Both frameworks use the same file names for preferences. The empty home selects /Library.
static inline bool preference_path(const char *home, const char *domain, bool by_host, char path[PATH_MAX]) {
    const char *format = by_host ? "%s/Library/Preferences/ByHost/%s.00000000-0000-0000-0000-000000000000.plist"
                                 : "%s/Library/Preferences/%s.plist";
    return snprintf(path, PATH_MAX, format, home, domain) < PATH_MAX;
}
