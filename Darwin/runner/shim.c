#include "runner/shim.h"

#include "shared/allocation.h"
#include "shared/lock.h"
#ifdef DARWIN_WORKER
#include "worker/control.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    darwin_shim *items;
    size_t count;
} table;

extern const darwin_shim runner_start[] __asm__("section$start$__DATA_CONST$__darwin_shims");
extern const darwin_shim runner_end[] __asm__("section$end$__DATA_CONST$__darwin_shims");

static table runner;
#ifdef DARWIN_WORKER
extern const darwin_shim worker_start[] __asm__("section$start$__DATA_CONST$__worker_shims");
extern const darwin_shim worker_end[] __asm__("section$end$__DATA_CONST$__worker_shims");

static table worker;
#endif
static darwin_once loaded;

static int compare(const void *left, const void *right) {
    return strcmp(((const darwin_shim *)left)->name, ((const darwin_shim *)right)->name);
}

static table sorted(const darwin_shim *start, const darwin_shim *end) {
    table result = {.count = (size_t)(end - start)};
    result.items = process_malloc(result.count * sizeof(darwin_shim));
    memcpy(result.items, start, result.count * sizeof(darwin_shim));
    qsort(result.items, result.count, sizeof(darwin_shim), compare);
    return result;
}

static void load(void) {
    runner = sorted(runner_start, runner_end);
#ifdef DARWIN_WORKER
    worker = sorted(worker_start, worker_end);
#endif
}

static const darwin_shim *find_in(const table *table, const char *name) {
    return bsearch(&(darwin_shim){.name = name}, table->items, table->count, sizeof(darwin_shim), compare);
}

static bool find(const char *name, darwin_shim *shim) {
    const darwin_shim *found = nullptr;
#ifdef DARWIN_WORKER
    if (!strcmp(name, "__stack_chk_guard")) {
        *shim = (darwin_shim){.name = name, .address = &worker_control->stack_guard};
        return true;
    }
    found = find_in(&worker, name);
#endif
    found = found ?: find_in(&runner, name);
    if (found) {
        *shim = *found;
    }
    return found != nullptr;
}

bool darwin_shim_lookup(const char *name, darwin_shim *shim) {
    darwin_run_once(&loaded, load);
    if (find(name, shim)) {
        return true;
    }
    static const char prefix[] = "__", suffixes[][10] = {"_nocancel", "$NOCANCEL"};
    size_t length = strlen(name), affix = sizeof(suffixes[0]) - 1, start = 0;
    if (length <= affix) {
        return false;
    }
    const char *end = name + length - affix;
    if (strcmp(end, suffixes[0]) == 0) {
        start = sizeof(prefix) - 1;
        // __sigsuspend_nocancel takes the mask itself instead of a pointer to it.
        if (length <= affix + start || strncmp(name, prefix, start) != 0 ||
            strcmp(name, "__sigsuspend_nocancel") == 0) {
            return false;
        }
    } else if (strcmp(end, suffixes[1]) != 0) {
        return false;
    }
    char base[64];
    if (snprintf(base, sizeof(base), "%.*s", (int)(length - affix - start), name + start) >= (int)sizeof(base) ||
        !find(base, shim)) {
        return false;
    }
    shim->address = shim->plain ?: shim->address;
    return true;
}
DARWIN_ENTRY(darwin_shim_lookup)
