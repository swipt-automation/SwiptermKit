#include "runner/system/environment.h"

#include "runner/shim.h"
#include "shared/container.h"

#include <crt_externs.h>
#include <stdlib.h>
#include <string.h>

static const char temporary_name[] = "TMPDIR";

// TMPDIR of the program. _dirhelper of the host replaces it whenever a host library asks for the directory.
static char temporary[DARWIN_PATH_MAX];
static bool has_temporary;

char **darwin_environment_find(const char *name, size_t length) {
    for (char **variable = *_NSGetEnviron(); variable && *variable; ++variable) {
        if (strncmp(*variable, name, length) == 0 && (*variable)[length] == '=') {
            return variable;
        }
    }
    return nullptr;
}

char **darwin_environment(void) {
    char **variable = darwin_environment_find(temporary_name, sizeof(temporary_name) - 1);
    const char *value = variable ? *variable + sizeof(temporary_name) : nullptr;
    if (!value) {
        has_temporary = false;
    } else if (strcmp(value, darwin_host_temporary) != 0) {
        if (!has_temporary || strcmp(value, temporary) != 0) {
            has_temporary = strlcpy(temporary, value, sizeof(temporary)) < sizeof(temporary);
        }
    } else if (has_temporary) {
        setenv(temporary_name, temporary, true);
    } else {
        unsetenv(temporary_name);
    }
    return *_NSGetEnviron();
}

static char ***shim__NSGetEnviron(void) {
    darwin_environment();
    return _NSGetEnviron();
}
DARWIN_SHIM(_NSGetEnviron)

#ifndef DARWIN_WORKER
static char *shim_getenv(const char *name) {
    if (strcmp(name, temporary_name) == 0) {
        darwin_environment();
    }
    return getenv(name);
}
DARWIN_SHIM(getenv)

static int shim_setenv(const char *name, const char *value, int overwrite) {
    int result = setenv(name, value, overwrite);
    darwin_environment();
    return result;
}
DARWIN_SHIM(setenv)

static int shim_unsetenv(const char *name) {
    int result = unsetenv(name);
    darwin_environment();
    return result;
}
DARWIN_SHIM(unsetenv)

static int shim_putenv(char *entry) {
    int result = putenv(entry);
    darwin_environment();
    return result;
}
DARWIN_SHIM(putenv)
#endif
