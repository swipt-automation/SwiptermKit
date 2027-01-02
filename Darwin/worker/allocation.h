#pragma once

#include "shared/heap.h"

#include <malloc/malloc.h>
#include <os/lock.h>

enum : size_t {
    ZONES_INITIAL = 64,
};

// A zone with a heap of its own. It stays readable after the program destroys it, since others can still be looking
// through the zones, until another one takes its place.
typedef struct heap_zone {
    malloc_zone_t zone;
    heap heap;
    struct heap_zone *next;
    bool used;
} heap_zone;

// Memory of the arena, which belongs to the program.
extern const heap_pages heap_arena_pages;
extern const heap_pages heap_runtime_pages;

typedef _Atomic(malloc_zone_t *) zone_entry;

typedef struct {
    // What the runtime keeps for the program.
    heap_space runtime_space;
    heap runtime;

    // Everything that the program allocates in the zones that it did not implement itself.
    heap_space program_space;
    heap_zone main;
    heap_zone *created;

    // Stands for the zone that is the default one at the time of a call.
    malloc_zone_t current;
    // The first one is the default zone.
    _Atomic(zone_entry *) zones;
    _Atomic unsigned zone_count;
    // Grows with every change, so that a search that finds nothing notices what it missed.
    _Atomic unsigned zone_changes;
    size_t zone_capacity;
    zone_entry initial_zones[ZONES_INITIAL];

    // Taken first. Nothing changes the zones while the program holds it for a fork.
    os_unfair_lock lock;
    // Held for each change alone, during which nothing allocates.
    os_unfair_lock change_lock;
} allocation_state;

void allocation_init(void);
// Forgets everything that belongs to the program.
void allocation_reset(void);

// Keep the zones as they are while the memory is copied.
void allocation_lock(void);
void allocation_unlock(void);
// Forgets the locks that the parent held during a fork.
void allocation_restored(void);

// Around a fork that runs the handlers of the program. Its zones can have locks of their own.
void allocation_fork_prepare(void);
void allocation_fork_parent(void);
void allocation_fork_child(void);
