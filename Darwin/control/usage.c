#include "control/backend.h"
#include "shared/usage.h"

#include <mach/mach_time.h>

void swipterm_darwin_process_ended(darwin_container *container, pid_t process) {
    darwin_usage_count(container->registry, process);
}

void swipterm_darwin_collect_usage(darwin_container *container, uint64_t minimum_cpu_nanoseconds, void *context,
                                   swipterm_darwin_usage_handler handler) {
    darwin_registry *registry = container->registry;
    if (container->backend) {
        container->backend->count_usage(container);
    } else {
        const darwin_slot *slot = nullptr;
        pid_t pid;
        while (darwin_member_next(registry, &slot, &pid)) {
            darwin_usage_count(registry, pid);
        }
    }
    mach_timebase_info_data_t timebase;
    mach_timebase_info(&timebase);
    uint64_t total = 0;
    for (size_t index = 0; index < DARWIN_USAGE_COUNT; ++index) {
        total += registry->usage[index].cpu_ticks;
    }
    if (total * timebase.numer / timebase.denom < minimum_cpu_nanoseconds) {
        return;
    }
    for (size_t index = 0; index < DARWIN_USAGE_COUNT; ++index) {
        darwin_usage_entry *entry = &registry->usage[index];
        uint64_t ticks = atomic_exchange(&entry->cpu_ticks, 0);
        uint64_t energy = atomic_exchange(&entry->energy_nanojoules, 0);
        if (ticks || energy) {
            handler(context, entry->name, ticks * timebase.numer / timebase.denom, energy);
        }
    }
}
