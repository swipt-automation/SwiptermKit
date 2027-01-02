#pragma once

#include "shared/common.h"
#include "shared/descriptors.h"
#include "shared/fs_protocol.h"
#include "shared/jit_traits.h"
#include "worker/process.h"

#include <mach/vm_prot.h>
#include <signal.h>
#include <sys/qos.h>
#include <sys/resource.h>
#include <sys/types.h>

// The contents of an assignment. The file port of the working directory comes first among its ports, followed by those
// of the descriptors.

typedef struct {
    // The place of the process in the registry of the container.
    uint32_t slot;
    char name[DARWIN_PROCESS_NAME_SIZE];
    uint32_t fd_count;
    sigset_t mask;
    mode_t umask;
    qos_class_t qos_clamp;
    // Whether the resource limits are not those of a new worker.
    bool has_limits;
    bool has_virtual_cwd;
    fs_transfer_ref transfer;
    struct rlimit limits[RLIM_NLIMITS];
} launch_state;

// DARWIN_ASSIGNMENT_SPAWN and DARWIN_ASSIGNMENT_EXEC. The program is in the file that belongs to the slot.
typedef struct {
    launch_state state;
    // All zero when the host starts the program, which does not look at the executable.
    darwin_jit_traits jit;
    sigset_t ignored;
    // Blocked signals that execve(2) keeps for the program.
    sigset_t pending;
    process_attributes attributes;
    // What the process used in the worker that it leaves.
    struct rusage used;
    alignas(launch_state) launch_fd fds[];
} launch_program;

static_assert(offsetof(launch_program, fds) == sizeof(launch_program));

enum : uint32_t {
    LAUNCH_FORK_MAGIC = 0x46524B31,
};

typedef enum : uint32_t {
    FORK_REGION_COPY,
    FORK_REGION_SHARED,
    FORK_REGION_CODE,
    // What the program may execute without a file. FORK_REGION_COPY brings what it contains.
    FORK_REGION_JIT,
    // Changes the protection of memory that another region brought.
    FORK_REGION_PROTECT,
    // Memory that minherit(2) keeps from the child.
    FORK_REGION_ABSENT,
} fork_region_kind;

typedef struct {
    fork_region_kind kind;
    int32_t protection;
    // Whether memory that FORK_REGION_COPY brings without write access may gain it.
    bool upgradable;
    // The same of a code_range with FORK_REGION_JIT.
    bool start;
    bool prepared;
    bool map_jit;
    // The same with FORK_REGION_CODE as well.
    uint8_t max_protection;
    // Whether the regions with this image_id have all of its code.
    bool complete;
    uint64_t address;
    uint64_t size;
    uint64_t offset;
    uint64_t image_id;
    uint64_t slot_base;
    uint64_t slot_size;
} fork_region;

static inline vm_prot_t fork_region_max_protection(const fork_region *region) {
    return region->protection | (region->kind == FORK_REGION_COPY && region->upgradable ? VM_PROT_WRITE : 0);
}

static inline bool fork_region_has_port(const fork_region *region) {
    return region->kind != FORK_REGION_JIT && region->kind != FORK_REGION_PROTECT && region->kind != FORK_REGION_ABSENT;
}

static_assert(sizeof(launch_fd) % alignof(fork_region) == 0);

// DARWIN_ASSIGNMENT_FORK. The descriptors and then the regions follow. Each region for which
// fork_region_has_port holds has a port.
typedef struct {
    uint32_t magic;
    launch_state state;
    uint32_t region_count;
    uint32_t loader_depth;
    bool tainted;
    // Whether jit_inherit has code to make executable.
    bool jit;
    uint64_t context;
    uint64_t thread;
} launch_fork;
