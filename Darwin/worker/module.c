#include "runner/loader/macho.h"
#include "runner/loader/symbols.h"
#include "worker/control.h"
#include "worker/layout.h"
#include "worker/shim.h"

#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <objc/runtime.h>
#include <stdlib.h>
#include <string.h>

[[noreturn]] void worker_run(mach_port_t bootstrap, size_t size);
__attribute__((used, section("__DATA_CONST,__darwin_entry"))) static const darwin_worker_entry entry = worker_run;

static darwin_shim *shims;
static size_t shim_count;

static int compare(const void *left, const void *right) {
    return strcmp(((const darwin_shim *)left)->name, ((const darwin_shim *)right)->name);
}

void module_init(void) {
    unsigned long size = 0;
    const void *table = getsectiondata(&_mh_dylib_header, "__DATA_CONST", "__worker_shims", &size);
    shim_count = size / sizeof(*shims);
    shims = malloc(size);
    memcpy(shims, table, size);
    qsort(shims, shim_count, sizeof(*shims), compare);
    // dyld does not know the module, so that libobjc never made its selectors unique.
    SEL *selectors = (void *)getsectiondata(&_mh_dylib_header, "__DATA", "__objc_selrefs", &size);
    for (size_t index = 0; index < size / sizeof(*selectors); ++index) {
        selectors[index] = sel_registerName((const char *)selectors[index]);
    }
}

bool worker_symbol(const char *name, uintptr_t *address) {
    darwin_shim key = {.name = name};
    const darwin_shim *found = bsearch(&key, shims, shim_count, sizeof(*shims), compare);
    if (found) {
        *address = (uintptr_t)found->address;
        return true;
    }
    if (strcmp(name, "__stack_chk_guard") == 0) {
        *address = (uintptr_t)&worker_control->stack_guard;
        return true;
    }
    return false;
}

bool runner_module_header(const struct mach_header *header) {
    return header == (const struct mach_header *)&_mh_dylib_header;
}

bool runner_module_contains(const void *pointer) {
    if (!pointer) {
        return false;
    }
    uintptr_t address = (uintptr_t)pointer;
    uintptr_t base = (uintptr_t)&_mh_dylib_header;
    for (darwin_commands commands = darwin_image_commands(&_mh_dylib_header); darwin_next_command(&commands);) {
        const struct segment_command_64 *segment = (const void *)commands.command;
        if (segment->cmd != LC_SEGMENT_64 || strncmp(segment->segname, SEG_LINKEDIT, sizeof(segment->segname)) == 0) {
            continue;
        }
        uintptr_t start = base + (uintptr_t)segment->vmaddr;
        if (address >= start && address - start < segment->vmsize) {
            return true;
        }
    }
    return false;
}
