#include "shared/usage.h"

#include "shared/gate.h"

#include <string.h>
#include <sys/resource.h>

int proc_pid_rusage(int pid, int flavor, rusage_info_t *buffer);

enum : uint32_t {
    ENTRY_FREE,
    ENTRY_CLAIMED,
    ENTRY_READY,
};

static darwin_usage_entry *entry_of(darwin_registry *registry, const char *name) {
    uint32_t hash = 2166136261;
    for (const char *cursor = name; *cursor; ++cursor) {
        hash = (hash ^ (uint8_t)*cursor) * 16777619;
    }
    for (uint32_t probe = 0; probe < DARWIN_USAGE_COUNT; ++probe) {
        darwin_usage_entry *entry = &registry->usage[(hash + probe) % DARWIN_USAGE_COUNT];
        uint32_t state = entry->state;
        if (state == ENTRY_FREE && atomic_compare_exchange_strong(&entry->state, &state, ENTRY_CLAIMED)) {
            strlcpy(entry->name, name, sizeof(entry->name));
            entry->state = ENTRY_READY;
            return entry;
        }
        if (state == ENTRY_READY && strcmp(entry->name, name) == 0) {
            return entry;
        }
    }
    return nullptr;
}

void darwin_usage_add(darwin_registry *registry, const char *name, uint64_t cpu_ticks, uint64_t energy_nanojoules) {
    darwin_usage_entry *entry = cpu_ticks || energy_nanojoules ? entry_of(registry, name) : nullptr;
    if (entry) {
        entry->cpu_ticks += cpu_ticks;
        entry->energy_nanojoules += energy_nanojoules;
    }
}

static uint64_t advance(_Atomic uint64_t *counted, uint64_t total) {
    uint64_t previous = *counted;
    while (previous < total && !atomic_compare_exchange_weak(counted, &previous, total)) {}
    return previous < total ? total - previous : 0;
}

void darwin_usage_count(darwin_registry *registry, pid_t pid) {
    darwin_slot *slot = darwin_member_or_zombie(registry, pid);
    struct rusage_info_v6 info = {};
    // iOS 15 lacks RUSAGE_INFO_V6.
    if (slot && (proc_pid_rusage(pid, RUSAGE_INFO_V6, (rusage_info_t *)&info) == 0 ||
                 proc_pid_rusage(pid, RUSAGE_INFO_V0, (rusage_info_t *)&info) == 0)) {
        darwin_usage_add(registry, slot->name, advance(&slot->counted_ticks, info.ri_user_time + info.ri_system_time),
                         advance(&slot->counted_energy, info.ri_energy_nj));
    }
}
DARWIN_ENTRY(darwin_usage_count)
