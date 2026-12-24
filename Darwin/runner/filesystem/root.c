#include "runner/filesystem/root.h"

#include "shared/namespace.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static _Atomic(const char *) root;

const char *darwin_root(void) {
    return atomic_load_explicit(&root, memory_order_acquire) ?: "";
}

int darwin_root_set(const char *guest) {
    // Other threads may be reading the previous one.
    const char *copy = strdup(guest);
    if (copy == nullptr) {
        return ENOMEM;
    }
    atomic_store_explicit(&root, copy, memory_order_release);
    return 0;
}

void darwin_root_strip(char guest[DARWIN_PATH_MAX]) {
    const char *prefix = darwin_root();
    size_t length = strlen(prefix);
    if (length == 0 || !path_within(guest, prefix, length)) {
        return;
    }
    const char *rest = guest_display(guest + length);
    memmove(guest, rest, strlen(rest) + 1);
}
