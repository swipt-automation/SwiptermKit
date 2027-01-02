#pragma once

#include "shared/common.h"

#include <mach/mach.h>

// Everything that this process ever mapped for execution, in order. The kernel makes such a mapping permanent once it
// trusts the code: unmapping it only takes its permissions away, and mapping something over it fails after that
// (xnu-10002.81.5, osfmk/vm/vm_map.c, vme_permanent). So an entry stays as long as the process, whatever program it
// runs, and what a program gives back can only serve for the same again.

typedef enum : uint8_t {
    // What code_next finds between the entries.
    CODE_NONE,
    CODE_FILE,
    CODE_JIT,
} code_kind;

typedef struct {
    uint64_t address;
    uint64_t size;
    code_kind kind;
    // Whether the program has it.
    bool used;
    // What the program may do with it. The kernel may allow less for CODE_JIT.
    uint8_t protection;
    // What the program may change that to.
    uint8_t max_protection;

    // Where CODE_FILE comes from: a port of the signed file, and the offset.
    mach_port_t port;
    int64_t offset;
    // Whether the program could write to it, so that the file no longer tells what it contains.
    bool modified;

    // Whether a mapping of the program starts here with CODE_JIT.
    bool start;
    // Whether the process can execute CODE_JIT already. Until then it contains zeros.
    bool prepared;
    // Whether the program got CODE_JIT with MAP_JIT, and so may write to it while it is executable.
    bool map_jit;
} code_range;

// These need arena_lock.

// The first entry that ends after the address.
code_range *code_find(uint64_t address);
code_range *code_end(void);
bool code_overlaps(uint64_t address, uint64_t size);
// Takes over the port. This and everything below moves the entries.
void code_add(code_range range);
// Has entries start and end at the bounds, and returns the first one.
code_range *code_split(uint64_t address, uint64_t size);
// Undoes code_split where nothing differs.
void code_join(uint64_t address, uint64_t size);
// Only for what the kernel does not keep.
void code_remove(uint64_t address, uint64_t size);
// Adds entries for a copy of a range, which the kernel has mapped already.
void code_copy(uint64_t source, uint64_t size, uint64_t target);
// The program gives them back.
void code_release(uint64_t address, uint64_t size);
// Visits the parts of a range in order, with and without an entry.
bool code_part(uintptr_t *cursor, uintptr_t end, code_range *part);

// Whether the program may give an entry this protection, or this highest one.
kern_return_t code_check(const code_range *part, bool set_maximum, vm_prot_t protection);
// code_part for a caller without arena_lock.
bool code_next(uintptr_t *cursor, uintptr_t end, code_range *part);
