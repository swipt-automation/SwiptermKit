#include "runner/loader/macho.h"
#include "runner/loader/symbols.h"
#include "worker/control.h"
#include "worker/layout.h"
#include "worker/shim.h"

#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <objc/runtime.h>
#include <string.h>

[[noreturn]] void worker_run(mach_port_t bootstrap, uint64_t base, size_t size);
__attribute__((used, section("__DATA_CONST,__darwin_entry"))) static const darwin_worker_entry entry = worker_run;

void module_init(void) {
    unsigned long size = 0;
    // dyld does not know the module, so that libobjc never made its selectors unique.
    SEL *selectors = (void *)getsectiondata(&_mh_dylib_header, "__DATA", "__objc_selrefs", &size);
    for (size_t index = 0; index < size / sizeof(*selectors); ++index) {
        selectors[index] = sel_registerName((const char *)selectors[index]);
    }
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
