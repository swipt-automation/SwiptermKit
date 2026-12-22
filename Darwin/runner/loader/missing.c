#include "runner/loader/missing.h"

#include "runner/loader/classes.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/identity.h"
#include "shared/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum : size_t {
    SLOTS = 65536,
    SLOT_SIZE = 4096,
};

typedef struct {
    const char *library;
    const char *name;
    char *message;
    size_t length;
} missing_symbol;

static uintptr_t base;
static missing_symbol *missing;
static _Atomic size_t missing_count;

int darwin_missing_init(void) {
    void *range = mmap(nullptr, SLOTS * SLOT_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (range == MAP_FAILED) {
        return errno;
    }
    base = (uintptr_t)range;
    missing = calloc(SLOTS, sizeof(*missing));
    return missing == nullptr ? ENOMEM : 0;
}

uintptr_t darwin_missing_symbol(const char *library, const char *name, uint32_t minimum_version) {
    if (darwin_is_class_symbol(name)) {
        return darwin_missing_class(library, name);
    }
    pthread_mutex_lock(&darwin_locks.missing);
    size_t index = 0;
    for (; index < missing_count; ++index) {
        if (strcmp(missing[index].name, name) == 0 && strcmp(missing[index].library, library) == 0) {
            break;
        }
    }
    if (index == SLOTS) {
        darwin_log("dyld: too many unresolved imports\n");
        abort();
    }
    if (index == missing_count) {
        missing_symbol *slot = &missing[index];
        slot->library = strdup(library);
        slot->name = strdup(name);
        uint32_t provided = darwin_identity_current()->version;
        int length;
        if (minimum_version > provided) {
            length = asprintf(&slot->message,
                              "dyld: symbol not provided: %s (from %s, imported by an image built for macOS %u.%u, "
                              "newer than the container's macOS %u.%u)\n",
                              name, library, minimum_version >> 16, minimum_version >> 8 & 0xFF, provided >> 16,
                              provided >> 8 & 0xFF);
        } else {
            length = asprintf(&slot->message, "dyld: symbol not provided: %s (from %s)\n", name, library);
        }
        if (length > 0) {
            slot->length = (size_t)length;
        }
        ++missing_count;
    }
    pthread_mutex_unlock(&darwin_locks.missing);
    return base + index * SLOT_SIZE;
}

static void *shim_swipterm_missing_symbol(const char *library, const char *name) {
    return (void *)darwin_missing_symbol(library, name, 0);
}
DARWIN_SHIM(swipterm_missing_symbol)

void darwin_missing_symbol_check(uintptr_t address) {
    size_t index = (address - base) / SLOT_SIZE;
    if (index < missing_count) {
        write(STDERR_FILENO, missing[index].message, missing[index].length);
        _exit(127);
    }
}
