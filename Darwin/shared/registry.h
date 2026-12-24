#pragma once

#include "shared/credentials.h"

#include <stdatomic.h>
#include <time.h>

#define DARWIN_REGISTRY_VERSION 13

enum {
    DARWIN_SLOT_COUNT = 2048,
    DARWIN_RESERVED_FDS = 256,
    DARWIN_MAX_FILES = 10240,
    DARWIN_MAX_TERMINALS = 1024,
    DARWIN_PROGRAM_INLINE_MAX = 16376,
    DARWIN_USAGE_COUNT = 2048,
    // XNU allows no more terminals.
    DARWIN_PTY_COUNT = 999,
    DARWIN_PTY_EXTENSIONS = 16,
};

typedef struct {
    _Atomic uint32_t sequence;
    uint32_t size;
    uint8_t data[DARWIN_PROGRAM_INLINE_MAX];
} darwin_program_slot;

_Static_assert(sizeof(darwin_program_slot) == 16384);

typedef struct {
    _Atomic pid_t pid;
    int max_files;
    _Atomic uint64_t unique_id;
    _Atomic uintptr_t dyld_info;
    _Atomic uint32_t sequence;
    _Atomic pid_t responsible;
    _Atomic uint32_t quarantine;
    // The nice value of a virtual process. The sandbox of an extension denies setpriority(2).
    _Atomic int32_t priority;
    // Whether launchd started it, or a process that it descends from.
    _Atomic bool service;
    _Atomic uint32_t credentials[sizeof(darwin_cred) / sizeof(uint32_t)];
    // The part of what a process of the runner used that is in `usage` of the registry.
    _Atomic uint64_t counted_ticks;
    _Atomic uint64_t counted_energy;
    char name[DARWIN_PROCESS_NAME_SIZE];
} darwin_slot;

// The TCP and UDP ports of the container. Its sockets are bound to private ports of the device instead, from which the
// host forwards to the port of the same number.
typedef struct {
    // The private port of each port, or 0.
    _Atomic uint16_t device[1 << 16];
    // The port of each private port, or 0.
    _Atomic uint16_t guest[1 << 16];
    _Atomic bool listening[1 << 16];
    _Atomic bool used;
} darwin_ports;

typedef struct {
    _Atomic uint32_t state;
    char name[DARWIN_PROCESS_NAME_SIZE];
    _Atomic uint64_t cpu_ticks;
    _Atomic uint64_t energy_nanojoules;
} darwin_usage_entry;

typedef struct {
    uint32_t magic;
    uint32_t version;
    char hostname[256];
    struct timespec boot_time;
    _Atomic uint64_t mount_generation;
    _Atomic uint64_t command_generation;
    int jetsam_band;
    char socket_dir[80];
    char broker_name[80];
    char system_path[PATH_MAX];
    char data_path[PATH_MAX];
    char runner_path[PATH_MAX];
    int max_files;
    // The value of darwin_registry_virtual where the registry was created.
    bool virtual_processes;
    _Atomic uint32_t sandbox_count;
    // What com.apple.sandbox.pty was issued for, by the number of the terminal: its identity in the upper half and the
    // sandbox in the lower one.
    _Atomic uint64_t pty_extensions[DARWIN_PTY_COUNT][DARWIN_PTY_EXTENSIONS];
    darwin_ports ports;
    // Whether the terminal of a number is a serial port of a USB device.
    _Atomic bool serial_ports[DARWIN_MAX_TERMINALS];
    _Atomic uint32_t serial_port_count;
    darwin_slot slots[DARWIN_SLOT_COUNT];
    darwin_program_slot programs[DARWIN_SLOT_COUNT];
    darwin_usage_entry usage[DARWIN_USAGE_COUNT];
} darwin_registry;

// Set where the broker hands out process identifiers. A slot then belongs to its process until it is released, and
// `unique_id` is the process that the kernel knows.
extern bool darwin_registry_virtual;

int darwin_registry_map(darwin_container *container, bool create, char **error_message);
char *darwin_notify_name(darwin_container *container, const char *name);

darwin_slot *darwin_member(darwin_registry *registry, pid_t pid);
// Finds a process that may have ended, as long as its parent did not wait for it.
darwin_slot *darwin_member_or_zombie(darwin_registry *registry, pid_t pid);
bool darwin_member_next(const darwin_registry *registry, const darwin_slot **slot, pid_t *pid);
void darwin_slot_load(const darwin_slot *slot, darwin_cred *cred);
bool darwin_slot_read(const darwin_slot *slot, pid_t pid, darwin_cred *cred);
void darwin_slot_write(darwin_slot *slot, const darwin_cred *cred);
darwin_slot *darwin_slot_claim(darwin_container *container, const darwin_cred *cred);
int darwin_slot_publish(darwin_slot *slot, pid_t pid);
void darwin_slot_release(darwin_slot *slot);
int darwin_slot_index(darwin_container *container, const darwin_slot *slot);
