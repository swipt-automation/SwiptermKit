#include "runner/system/environment.h"

#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/container.h"

#include <crt_externs.h>
#include <pthread.h>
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

static void environment_lock(void) {
#ifdef DARWIN_WORKER
    libc_lock();
#else
    pthread_mutex_lock(&darwin_locks.environment);
#endif
}

static void environment_unlock(void) {
#ifdef DARWIN_WORKER
    libc_unlock();
#else
    pthread_mutex_unlock(&darwin_locks.environment);
#endif
}

static void restore_temporary(void) {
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
}

void darwin_environment(void) {
    environment_lock();
    restore_temporary();
    environment_unlock();
}

char **darwin_environment_copy(void) {
    environment_lock();
    restore_temporary();
    char **variables = *_NSGetEnviron();
    size_t count = 0, size = 0;
    for (; variables && variables[count]; ++count) {
        size += strlen(variables[count]) + 1;
    }
    char **copy = runtime_malloc((count + 1) * sizeof(*copy) + size);
    if (copy) {
        char *cursor = (char *)&copy[count + 1];
        for (size_t i = 0; i < count; ++i) {
            copy[i] = cursor;
            cursor = stpcpy(cursor, variables[i]) + 1;
        }
        copy[count] = nullptr;
    }
    environment_unlock();
    return copy;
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
    environment_lock();
    int result = setenv(name, value, overwrite);
    restore_temporary();
    environment_unlock();
    return result;
}
DARWIN_SHIM(setenv)

static int shim_unsetenv(const char *name) {
    environment_lock();
    int result = unsetenv(name);
    restore_temporary();
    environment_unlock();
    return result;
}
DARWIN_SHIM(unsetenv)

static int shim_putenv(char *entry) {
    environment_lock();
    int result = putenv(entry);
    restore_temporary();
    environment_unlock();
    return result;
}
DARWIN_SHIM(putenv)
#endif
