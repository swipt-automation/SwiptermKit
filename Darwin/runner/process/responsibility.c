#include "runner/process/spawn.h"

#include "runner/shim.h"
#include "shared/allocation.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>

typedef struct disclaimer {
    posix_spawnattr_t attributes;
    struct disclaimer *next;
} disclaimer;

static pthread_mutex_t disclaimers_lock = PTHREAD_MUTEX_INITIALIZER;
static disclaimer *disclaimers;

static disclaimer **find_disclaimer(const posix_spawnattr_t *attributes) {
    disclaimer **entry = &disclaimers;
    while (*entry && (*entry)->attributes != *attributes) {
        entry = &(*entry)->next;
    }
    return entry;
}

static int shim_responsibility_spawnattrs_setdisclaim(posix_spawnattr_t *attributes, int enabled) {
    if (!attributes || !*attributes) {
        return EINVAL;
    }
    int error = 0;
    pthread_mutex_lock(&disclaimers_lock);
    disclaimer **entry = find_disclaimer(attributes);
    if (enabled && !*entry) {
        *entry = runtime_calloc(1, sizeof(**entry));
        if (*entry) {
            (*entry)->attributes = *attributes;
        } else {
            error = ENOMEM;
        }
    } else if (!enabled && *entry) {
        disclaimer *old = *entry;
        *entry = old->next;
        runtime_free(old);
    }
    pthread_mutex_unlock(&disclaimers_lock);
    return error;
}
DARWIN_SHIM(responsibility_spawnattrs_setdisclaim)

static int shim_posix_spawnattr_destroy(posix_spawnattr_t *attributes) {
    shim_responsibility_spawnattrs_setdisclaim(attributes, 0);
    return posix_spawnattr_destroy(attributes);
}
DARWIN_SHIM(posix_spawnattr_destroy)

bool darwin_spawn_disclaims(const posix_spawnattr_t *attributes) {
    pthread_mutex_lock(&disclaimers_lock);
    bool disclaims = *find_disclaimer(attributes) != nullptr;
    pthread_mutex_unlock(&disclaimers_lock);
    return disclaims;
}

static pid_t shim_responsibility_get_responsible_for_pid(pid_t pid) {
    darwin_slot *slot = darwin_member(darwin_runtime.registry, pid);
    if (!slot) {
        errno = ESRCH;
        return -1;
    }
    return darwin_responsible_pid(slot);
}
DARWIN_SHIM(responsibility_get_responsible_for_pid)

static int shim_responsibility_set_caller_responsible_for_self(void) {
    darwin_self->responsible = 0;
    return 0;
}
DARWIN_SHIM(responsibility_set_caller_responsible_for_self)
