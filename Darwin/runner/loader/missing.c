#include "runner/loader/missing.h"

#include "runner/loader/classes.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/identity.h"
#include "shared/log.h"

#include <pthread.h>
#include <stdatomic.h>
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

static _Atomic uintptr_t base;
static missing_symbol *missing;
static _Atomic size_t missing_count;

int darwin_missing_init(void) {
    atomic_store_explicit(&base, 0, memory_order_relaxed);
    missing = nullptr;
    atomic_store_explicit(&missing_count, 0, memory_order_relaxed);
    return 0;
}

static bool missing_ensure(void) {
    if (missing != nullptr) {
        return true;
    }
    void *range = mmap(nullptr, SLOTS * SLOT_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (range == MAP_FAILED) {
        return false;
    }
    missing_symbol *table = runtime_calloc(SLOTS, sizeof(*table));
    if (table == nullptr) {
        munmap(range, SLOTS * SLOT_SIZE);
        return false;
    }
    missing = table;
    atomic_store_explicit(&base, (uintptr_t)range, memory_order_release);
    return true;
}

uintptr_t darwin_missing_symbol(const char *library, const char *name, uint32_t minimum_version) {
    if (darwin_is_class_symbol(name)) {
        return darwin_missing_class(library, name);
    }
    pthread_mutex_lock(&darwin_locks.missing);
    if (!missing_ensure()) {
        pthread_mutex_unlock(&darwin_locks.missing);
        darwin_log("dyld: cannot allocate unresolved import table\n");
        abort();
    }
    size_t count = atomic_load_explicit(&missing_count, memory_order_relaxed);
    size_t index = 0;
    for (; index < count; ++index) {
        if (strcmp(missing[index].name, name) == 0 && strcmp(missing[index].library, library) == 0) {
            break;
        }
    }
    if (index == SLOTS) {
        pthread_mutex_unlock(&darwin_locks.missing);
        darwin_log("dyld: too many unresolved imports\n");
        abort();
    }
    if (index == count) {
        missing_symbol *slot = &missing[index];
        slot->library = runtime_strdup(library);
        slot->name = runtime_strdup(name);
        uint32_t provided = darwin_identity_current()->version;
        int length;
        if (minimum_version > provided) {
            length =
                runtime_asprintf(&slot->message,
                                 "dyld: symbol not provided: %s (from %s, imported by an image built for macOS %u.%u, "
                                 "newer than the container's macOS %u.%u)\n",
                                 name, library, minimum_version >> 16, minimum_version >> 8 & 0xFF, provided >> 16,
                                 provided >> 8 & 0xFF);
        } else {
            length = runtime_asprintf(&slot->message, "dyld: symbol not provided: %s (from %s)\n", name, library);
        }
        if (length > 0) {
            slot->length = (size_t)length;
        }
        atomic_store_explicit(&missing_count, count + 1, memory_order_release);
    }
    uintptr_t range = atomic_load_explicit(&base, memory_order_relaxed);
    pthread_mutex_unlock(&darwin_locks.missing);
    return range + index * SLOT_SIZE;
}

static void *shim_swipterm_missing_symbol(const char *library, const char *name) {
    return (void *)darwin_missing_symbol(library, name, 0);
}
DARWIN_SHIM(swipterm_missing_symbol)

void darwin_missing_symbol_check(uintptr_t address) {
    size_t count = atomic_load_explicit(&missing_count, memory_order_acquire);
    if (count == 0) {
        return;
    }
    uintptr_t range = atomic_load_explicit(&base, memory_order_relaxed);
    if (address < range) {
        return;
    }
    size_t index = (address - range) / SLOT_SIZE;
    if (index < count) {
        write(STDERR_FILENO, missing[index].message, missing[index].length);
        _exit(127);
    }
}
