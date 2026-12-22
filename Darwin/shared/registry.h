#pragma once

#include "shared/credentials.h"

#include <stdatomic.h>
#include <time.h>

enum {
    DARWIN_SLOT_COUNT = 2048,
    DARWIN_RESERVED_FDS = 256,
};

typedef struct {
    _Atomic pid_t pid;
    int max_files;
    _Atomic uint64_t unique_id;
    _Atomic uintptr_t dyld_info;
    _Atomic uint32_t sequence;
    _Atomic pid_t responsible;
    _Atomic uint32_t quarantine;
    _Atomic uint32_t credentials[sizeof(darwin_cred) / sizeof(uint32_t)];
} darwin_slot;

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
    darwin_slot slots[DARWIN_SLOT_COUNT];
} darwin_registry;

int darwin_registry_map(darwin_container *container, bool create);
char *darwin_notify_name(darwin_container *container, const char *name);

darwin_slot *darwin_member(darwin_registry *registry, pid_t pid);
bool darwin_member_next(const darwin_registry *registry, const darwin_slot **slot, pid_t *pid);
void darwin_slot_load(const darwin_slot *slot, darwin_cred *cred);
bool darwin_slot_read(const darwin_slot *slot, pid_t pid, darwin_cred *cred);
void darwin_slot_write(darwin_slot *slot, const darwin_cred *cred);
darwin_slot *darwin_slot_claim(darwin_container *container, const darwin_cred *cred);
int darwin_slot_publish(darwin_slot *slot, pid_t pid);
void darwin_slot_release(darwin_slot *slot);
int darwin_slot_index(darwin_container *container, const darwin_slot *slot);
