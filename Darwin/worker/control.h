#pragma once

#include "shared/fs_client.h"
#include "worker/allocation.h"
#include "worker/arena.h"
#include "worker/calls.h"
#include "worker/libc.h"
#include "worker/signals.h"
#include "worker/stdio.h"
#include "worker/threads.h"

typedef struct {
    uintptr_t base;
    size_t page_count;
    size_t cursor;
    size_t high_water;
    uint64_t *pages;
} arena_page_map;

// Lies at the same address in every worker. A forked child gets a copy.
typedef struct {
    uintptr_t stack_guard;
    uint64_t fork_generation;

    arena_page_map data;
    arena_page_map files;
    uint64_t pages[(ARENA_SIZE_EXTENDED / DARWIN_PAGE_SIZE) / 64];

    arena_active_image active_images[ARENA_ACTIVE_IMAGES];
    size_t active_image_count;
    // Whether anything else was mapped where images go.
    bool custom_image_mappings;

    allocation_state allocation;
    threads_state threads;
    signals_state signals;
    calls_state calls;
    libc_state libc;
    uint64_t file_pages[(ARENA_FILE_SIZE / DARWIN_PAGE_SIZE) / 64];
} worker_state;

#define worker_control ((worker_state *)ARENA_CONTROL)

static_assert(ARENA_CONTROL_OFFSET + sizeof(worker_state) <= ARENA_STREAMS_OFFSET);
static_assert(ARENA_STREAMS_OFFSET + sizeof(stdio_state) <= ARENA_PROGRAM_OFFSET);

// Set once the worker keeps state outside of the arena that belongs to a program. It cannot run another one then.
extern _Atomic bool worker_tainted;

static inline bool worker_reusable(void) {
    return !worker_tainted && !fs_clients_disconnected();
}

static inline void worker_taint(void) {
    worker_tainted = true;
}

// Called for what a program binds, since many host libraries keep such state.
void worker_symbol_used(const char *library, const char *name);
